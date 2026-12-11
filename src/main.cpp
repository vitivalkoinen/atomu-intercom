/*
 * AtomU Intercom Notifier v1
 * ---------------------------
 * AtomU の内蔵マイク (SPM1423) で周囲の音を監視し、
 * 一定以上の音量が一定時間続いたら「インターホンが鳴った」とみなして
 * Discord Webhook に通知します。
 *
 * v1 は音量ベースの検知です。実際にインターホンを鳴らして
 * シリアルモニタに出る dBFS 値を見ながら config.h のしきい値を
 * 調整してください。誤検知が多い場合は、後からチャイムの
 * 周波数パターン判定 (Goertzel) を足します。
 *
 * ビルド: PlatformIO (platformio.ini の lib_deps で M5Unified / FastLED を取得)
 * 設定: src/config.example.h を src/config.h にコピーして編集してください。
 */

#include <Arduino.h>
#include <M5Unified.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <FastLED.h>
#include <math.h>

#include "config.h"

// ---- LED (AtomU: SK6812 x1, GPIO27) ----
#define LED_PIN 27
CRGB g_led[1];

static void led(uint8_t r, uint8_t g, uint8_t b) {
  g_led[0] = CRGB(r, g, b);
  FastLED.show();
}

// 待機中の色を Wi-Fi の状態に合わせる (切断: 赤 / 監視中: 緑)
static void updateIdleLed() {
  if (WiFi.status() != WL_CONNECTED) led(32, 0, 0);
  else led(0, 32, 0);
}

// ---- 通知リトライの設定 (古い config.h でもビルドできるようにデフォルト値を用意) ----
#ifndef NOTIFY_MAX_RETRIES
#define NOTIFY_MAX_RETRIES 3            // 送信失敗時のリトライ回数 (初回を除く)
#endif
#ifndef NOTIFY_RETRY_INTERVAL_MS
#define NOTIFY_RETRY_INTERVAL_MS 5000   // リトライの間隔 (ms)
#endif

// HTTPS 1回あたりのタイムアウト。マイク監視を長く止めないように短めにする
static const int32_t  HTTP_CONNECT_TIMEOUT_MS = 5000;
static const uint16_t HTTP_TIMEOUT_MS = 5000;
static const unsigned long TLS_HANDSHAKE_TIMEOUT_SEC = 8;  // デフォルトは 120 秒

// ---- Wi-Fi ----
static const uint32_t WIFI_RECONNECT_INTERVAL_MS = 15000;  // 切断中に再接続を試す間隔
static uint32_t g_wifi_last_reconnect = 0;
static bool g_wifi_was_connected = false;

static const char* wifiStatusStr(wl_status_t st) {
  switch (st) {
    case WL_IDLE_STATUS:     return "IDLE";
    case WL_NO_SSID_AVAIL:   return "NO_SSID_AVAIL";
    case WL_SCAN_COMPLETED:  return "SCAN_COMPLETED";
    case WL_CONNECTED:       return "CONNECTED";
    case WL_CONNECT_FAILED:  return "CONNECT_FAILED";
    case WL_CONNECTION_LOST: return "CONNECTION_LOST";
    case WL_DISCONNECTED:    return "DISCONNECTED";
    case WL_NO_SHIELD:       return "NO_SHIELD";
    default:                 return "UNKNOWN";
  }
}

// 失敗時の切り分け用に Wi-Fi とヒープの状態を出す
static void logNetState(const char* tag) {
  wl_status_t st = WiFi.status();
  Serial.printf("[%s] wifi=%s(%d) rssi=%d dBm ip=%s heap=%u maxblk=%u\n",
                tag, wifiStatusStr(st), (int)st,
                st == WL_CONNECTED ? (int)WiFi.RSSI() : 0,
                WiFi.localIP().toString().c_str(),
                (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
}

// 起動時だけ使う。つながるまでブロックする
static void connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);  // モデムスリープで TLS 接続が失敗しやすくなるのを避ける (USB 常時給電前提)
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("[wifi] connecting");
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  g_wifi_was_connected = true;
  Serial.printf("\n[wifi] connected: %s rssi=%d dBm\n",
                WiFi.localIP().toString().c_str(), (int)WiFi.RSSI());
}

// 再接続を要求する (ブロックしない。結果は loop() の監視で拾う)
static void requestWiFiReconnect(const char* reason) {
  Serial.printf("[wifi] reconnect requested (%s)\n", reason);
  g_wifi_last_reconnect = millis();
  if (!WiFi.reconnect()) {
    Serial.println("[wifi] reconnect() failed, retry WiFi.begin()");
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  }
}

// loop() から毎回呼ぶ。切断中は一定間隔で再接続を試すが、待たない
static void serviceWiFi(uint32_t now) {
  bool connected = (WiFi.status() == WL_CONNECTED);
  if (connected && !g_wifi_was_connected) {
    Serial.printf("[wifi] reconnected: %s rssi=%d dBm\n",
                  WiFi.localIP().toString().c_str(), (int)WiFi.RSSI());
  } else if (!connected && g_wifi_was_connected) {
    Serial.println("[wifi] disconnected");
    logNetState("wifi");
    g_wifi_last_reconnect = now;  // まずは自動再接続に任せる
  } else if (!connected && now - g_wifi_last_reconnect >= WIFI_RECONNECT_INTERVAL_MS) {
    requestWiFiReconnect("still disconnected");
  }
  if (connected != g_wifi_was_connected) {
    updateIdleLed();  // 切断・再接続のたびに LED を赤/緑に切り替える
  }
  g_wifi_was_connected = connected;
}

// ---- Discord Webhook ----
static bool sendDiscord(const String& message) {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[discord] skip: wifi not connected");
    logNetState("discord");
    return false;
  }
  uint32_t t0 = millis();
  WiFiClientSecure client;
  client.setInsecure();  // 個人利用の通知専用。証明書検証は省略
  client.setHandshakeTimeout(TLS_HANDSHAKE_TIMEOUT_SEC);
  HTTPClient https;
  https.setConnectTimeout(HTTP_CONNECT_TIMEOUT_MS);
  https.setTimeout(HTTP_TIMEOUT_MS);
  if (!https.begin(client, DISCORD_WEBHOOK_URL)) {
    Serial.println("[discord] begin() failed (URL を確認)");
    return false;
  }
  https.addHeader("Content-Type", "application/json");
  String body = String("{\"content\":\"") + message + "\"}";
  int code = https.POST(body);
  uint32_t elapsed = millis() - t0;
  bool ok = (code == 204 || code == 200);
  if (ok) {
    Serial.printf("[discord] POST -> %d (%lu ms)\n", code, (unsigned long)elapsed);
  } else {
    // 失敗時は詳細を出す: HTTPClient のエラー文字列、TLS 層のエラー、Wi-Fi 状態
    char tls_err[128] = {0};
    int tls_code = client.lastError(tls_err, sizeof(tls_err));
    Serial.printf("[discord] POST -> %d (%s) after %lu ms\n", code,
                  code < 0 ? HTTPClient::errorToString(code).c_str() : "unexpected HTTP status",
                  (unsigned long)elapsed);
    if (tls_code != 0) {
      Serial.printf("[discord] tls error %d: %s\n", tls_code, tls_err);
    }
    if (code > 0) {
      String resp = https.getString();
      if (resp.length() > 200) resp = resp.substring(0, 200);
      Serial.printf("[discord] response: %s\n", resp.c_str());
    }
    logNetState("discord");
  }
  https.end();
  return ok;
}

// ---- 通知キュー (1件だけ保持し、失敗したら間隔をあけてリトライ) ----
static bool     g_notify_pending = false;
static String   g_notify_msg;
static uint8_t  g_notify_retry = 0;      // これまでのリトライ回数
static uint32_t g_notify_next_at = 0;    // 次に送ってよい時刻 (millis)
static bool     g_notify_is_detect = false;
static uint32_t g_last_notify = 0;       // クールダウン用。最後に検知して通知を始めた時刻

static void queueNotify(const String& msg, bool is_detect) {
  if (g_notify_pending) {
    Serial.println("[discord] pending notification replaced");
  }
  g_notify_pending = true;
  g_notify_msg = msg;
  g_notify_retry = 0;
  g_notify_next_at = millis();
  g_notify_is_detect = is_detect;
}

// loop() から毎回呼ぶ。送る時刻になっていなければすぐ戻る
static void serviceNotify(uint32_t now) {
  if (!g_notify_pending || (int32_t)(now - g_notify_next_at) < 0) return;

  Serial.printf("[discord] send attempt %u/%u\n",
                (unsigned)(g_notify_retry + 1), (unsigned)(NOTIFY_MAX_RETRIES + 1));
  led(32, 20, 0);  // 送信中: オレンジ
  bool ok = sendDiscord(g_notify_msg);
  updateIdleLed();
  if (ok) {
    g_notify_pending = false;
    return;
  }

  if (g_notify_retry < NOTIFY_MAX_RETRIES) {
    ++g_notify_retry;
    requestWiFiReconnect("discord send failed");
    g_notify_next_at = millis() + NOTIFY_RETRY_INTERVAL_MS;
    Serial.printf("[discord] retry %u/%u in %u ms\n", (unsigned)g_notify_retry,
                  (unsigned)NOTIFY_MAX_RETRIES, (unsigned)NOTIFY_RETRY_INTERVAL_MS);
    return;
  }

  Serial.printf("[discord] give up after %u attempts\n", (unsigned)(NOTIFY_MAX_RETRIES + 1));
  g_notify_pending = false;
  if (g_notify_is_detect) {
    // 送れなかったときは 10 秒後に再検知できるようにする
    g_last_notify = millis() - ((uint32_t)NOTIFY_COOLDOWN_SEC * 1000UL - 10000UL);
  }
}

// ---- マイク ----
static const uint32_t SAMPLE_RATE = 16000;
static const size_t   FRAME_SAMPLES = 512;          // 32ms / frame
static int16_t g_frame[FRAME_SAMPLES];

static float frameDbfs(const int16_t* buf, size_t n) {
  double sum = 0;
  for (size_t i = 0; i < n; ++i) sum += (double)buf[i] * (double)buf[i];
  double rms = sqrt(sum / n);
  if (rms < 1.0) rms = 1.0;
  return (float)(20.0 * log10(rms / 32768.0));
}

void setup() {
  auto cfg = M5.config();
  M5.begin(cfg);
  Serial.begin(115200);
  delay(500);
  Serial.println("\n=== AtomU Intercom Notifier v1 ===");

  FastLED.addLeds<SK6812, LED_PIN, GRB>(g_led, 1);
  FastLED.setBrightness(40);
  led(0, 0, 32);  // 起動中: 青

  connectWiFi();

  auto mic_cfg = M5.Mic.config();
  mic_cfg.sample_rate = SAMPLE_RATE;
  mic_cfg.stereo = false;
  mic_cfg.over_sampling = 2;
  M5.Mic.config(mic_cfg);
  M5.Mic.begin();
  Serial.println("[mic] started");

  updateIdleLed();  // 準備完了: 緑 (起動中に切れていたら赤)
  queueNotify("🔔 AtomU インターホン監視を開始しました（起動テスト通知）", false);
}

void loop() {
  M5.update();

  // ネットワーク処理はどちらもブロックしない (送信1回分の HTTPS だけはタイムアウトまで待つ)
  uint32_t loop_now = millis();
  serviceWiFi(loop_now);
  serviceNotify(loop_now);

  static uint32_t loud_accum_ms = 0;      // 直近ウィンドウ内の「大きい音」の累積
  static uint32_t window_start = 0;
  static uint32_t last_log = 0;

  if (!M5.Mic.record(g_frame, FRAME_SAMPLES, SAMPLE_RATE)) {
    return;  // まだフレームが揃っていない
  }

  float db = frameDbfs(g_frame, FRAME_SAMPLES);
  uint32_t now = millis();

  // 調整用ログ: ある程度大きい音のときだけ出す
  if (db > -55.0f && now - last_log > 200) {
    Serial.printf("[mic] %6.1f dBFS\n", db);
    last_log = now;
  }

  // ウィンドウ (1.5秒) を超えたら累積をリセット
  if (now - window_start > 1500) {
    window_start = now;
    loud_accum_ms = 0;
  }

  if (db >= LOUD_DB_THRESHOLD) {
    loud_accum_ms += 32;  // 1フレーム = 32ms
  }

  bool in_cooldown = (now - g_last_notify) < (uint32_t)NOTIFY_COOLDOWN_SEC * 1000UL;
  if (!in_cooldown && loud_accum_ms >= MIN_LOUD_MS) {
    Serial.printf("[detect] loud %lu ms, peak %.1f dBFS -> notify\n",
                  (unsigned long)loud_accum_ms, db);
    // 送信は serviceNotify() に任せる (失敗したらリトライ)。リトライ中はクールダウン扱い
    g_last_notify = now;
    queueNotify("🔔 インターホンが鳴ったかもしれません", true);
    loud_accum_ms = 0;
    window_start = now;
  }
}
