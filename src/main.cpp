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
#include <Preferences.h>
#include <math.h>

#include "config.h"

// ---- LED (AtomU: SK6812 x1, GPIO27) ----
#define LED_PIN 27
CRGB g_led[1];

static void led(uint8_t r, uint8_t g, uint8_t b) {
  g_led[0] = CRGB(r, g, b);
  FastLED.show();
}

// 感度の段階を白の点滅回数で表示している間は true (待機色で上書きしない)
static bool     g_led_ind_active = false;
static uint32_t g_led_ind_start = 0;
static uint8_t  g_led_ind_count = 0;
static int8_t   g_led_ind_lit = -1;      // 今の点灯状態 (-1: まだ何も出していない)

// 待機中の色を Wi-Fi の状態に合わせる (切断: 赤 / 監視中: 緑)
static void updateIdleLed() {
  if (g_led_ind_active) return;  // 点滅が終わったら serviceLedIndicator() が戻す
  if (WiFi.status() != WL_CONNECTED) led(32, 0, 0);
  else led(0, 32, 0);
}

// 白で count 回点滅させる (ブロックしない。進めるのは serviceLedIndicator())
static void startLedIndicator(uint8_t count) {
  g_led_ind_active = true;
  g_led_ind_start = millis();
  g_led_ind_count = count;
  g_led_ind_lit = -1;
}

// loop() から毎回呼ぶ。消灯 300ms → (点灯 200ms + 消灯 250ms) × count → 待機色に戻す
static void serviceLedIndicator(uint32_t now) {
  if (!g_led_ind_active) return;
  static const uint32_t LEAD_MS = 300, ON_MS = 200, OFF_MS = 250;
  uint32_t t = now - g_led_ind_start;
  bool lit = false;
  if (t >= LEAD_MS) {
    uint32_t k = (t - LEAD_MS) / (ON_MS + OFF_MS);
    if (k >= g_led_ind_count) {
      g_led_ind_active = false;
      updateIdleLed();
      return;
    }
    lit = ((t - LEAD_MS) % (ON_MS + OFF_MS)) < ON_MS;
  }
  if ((int8_t)lit != g_led_ind_lit) {
    g_led_ind_lit = lit;
    if (lit) led(24, 24, 24);  // 白
    else led(0, 0, 0);
  }
}

// ---- 通知リトライの設定 (古い config.h でもビルドできるようにデフォルト値を用意) ----
#ifndef NOTIFY_MAX_RETRIES
#define NOTIFY_MAX_RETRIES 3            // 送信失敗時のリトライ回数 (初回を除く)
#endif
#ifndef NOTIFY_RETRY_INTERVAL_MS
#define NOTIFY_RETRY_INTERVAL_MS 5000   // リトライの間隔 (ms)
#endif
#ifndef NOTIFY_SENS_CHANGE
#define NOTIFY_SENS_CHANGE 1            // 感度を切り替えたら Discord に通知する (1) / しない (0)
#endif
#ifndef SENS_NOTIFY_DELAY_MS
#define SENS_NOTIFY_DELAY_MS 3000       // 最後にボタンを押してから感度通知を送るまでの待ち時間 (ms)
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

// ---- 通知キュー (3枠。重要度の順に送り、満杯なら重要度の低いものから捨てる) ----
// 種類と重要度 (数が小さいほど重要): WoL ＞ インターホン (検知) ＞ 起動テスト ＞ 感度。
// 同じ種類の通知は最新の 1 件だけ持つ (あれば新しい方で置き換え、リトライ回数も数え直す)。
// 送るのは「送れる状態 (next_at を過ぎた)」ものの中でいちばん重要なもの。
// 満杯のときは新しい通知も含めていちばん重要度が低いものを捨てる。失敗したら間隔をあけてリトライ。
enum NotifyKind : uint8_t { NK_WOL = 0, NK_DETECT, NK_BOOT, NK_SENS, NK_COUNT };
static const uint8_t NOTIFY_SLOTS = 3;
static const char* const NOTIFY_KIND_NAME[NK_COUNT] = {"wol", "detect", "boot", "sens"};

struct NotifySlot {
  bool       pending = false;
  NotifyKind kind = NK_SENS;
  String     msg;
  uint8_t    retry = 0;       // これまでのリトライ回数
  uint32_t   next_at = 0;     // 次に送ってよい時刻 (millis)
  uint8_t    from_level = 0;  // 感度通知のみ: 変更前の段階
};
static NotifySlot g_nq[NOTIFY_SLOTS];
static uint32_t g_last_notify = 0;       // クールダウン用。最後に検知して通知を始めた時刻

static NotifySlot* findNotifySlot(NotifyKind kind) {
  for (auto& s : g_nq) if (s.pending && s.kind == kind) return &s;
  return nullptr;
}

static void queueNotify(const String& msg, NotifyKind kind, uint8_t from_level = 0) {
  NotifySlot* slot = findNotifySlot(kind);
  if (slot) {
    Serial.printf("[discord] pending %s notification replaced\n", NOTIFY_KIND_NAME[kind]);
  } else {
    for (auto& s : g_nq) if (!s.pending) { slot = &s; break; }
  }
  if (!slot) {
    // 満杯: 新しい通知も含めて、いちばん重要度が低い (kind が大きい) ものを捨てる
    NotifySlot* lowest = &g_nq[0];
    for (auto& s : g_nq) if (s.kind > lowest->kind) lowest = &s;
    if (kind >= lowest->kind) {
      Serial.printf("[discord] queue full, %s notification dropped\n", NOTIFY_KIND_NAME[kind]);
      return;
    }
    Serial.printf("[discord] queue full, %s notification dropped for %s\n",
                  NOTIFY_KIND_NAME[lowest->kind], NOTIFY_KIND_NAME[kind]);
    slot = lowest;
  }
  slot->pending = true;
  slot->kind = kind;
  slot->msg = msg;
  slot->retry = 0;
  slot->next_at = millis();
  slot->from_level = from_level;
}

// loop() から毎回呼ぶ。送れる状態の通知のうち、いちばん重要なものを1件だけ送る
static void serviceNotify(uint32_t now) {
  NotifySlot* n = nullptr;
  for (auto& s : g_nq) {
    if (!s.pending || (int32_t)(now - s.next_at) < 0) continue;
    if (!n || s.kind < n->kind) n = &s;
  }
  if (!n) return;

  Serial.printf("[discord] send attempt %u/%u (%s)\n", (unsigned)(n->retry + 1),
                (unsigned)(NOTIFY_MAX_RETRIES + 1), NOTIFY_KIND_NAME[n->kind]);
  led(32, 20, 0);  // 送信中: オレンジ
  bool ok = sendDiscord(n->msg);
  updateIdleLed();
  if (ok) {
    n->pending = false;
    return;
  }

  if (n->retry < NOTIFY_MAX_RETRIES) {
    ++n->retry;
    requestWiFiReconnect("discord send failed");
    n->next_at = millis() + NOTIFY_RETRY_INTERVAL_MS;
    Serial.printf("[discord] retry %u/%u in %u ms\n", (unsigned)n->retry,
                  (unsigned)NOTIFY_MAX_RETRIES, (unsigned)NOTIFY_RETRY_INTERVAL_MS);
    return;
  }

  Serial.printf("[discord] give up after %u attempts (%s)\n",
                (unsigned)(NOTIFY_MAX_RETRIES + 1), NOTIFY_KIND_NAME[n->kind]);
  n->pending = false;
  if (n->kind == NK_DETECT) {
    // 送れなかったときは 10 秒後に再検知できるようにする (感度通知はクールダウンに触れない)
    g_last_notify = millis() - ((uint32_t)NOTIFY_COOLDOWN_SEC * 1000UL - 10000UL);
  }
}

// ---- 感度 (本体ボタンで切り替え、NVS に保存) ----
#ifndef SENS_STEP_DB
#define SENS_STEP_DB 5.0f   // 1段階ごとにしきい値をずらす量 (dB)
#endif
static const uint8_t  SENS_LEVELS = 5;           // 1: 最も鈍い 〜 5: 最も敏感
static const uint8_t  SENS_DEFAULT_LEVEL = 3;    // 段階3 = config.h の LOUD_DB_THRESHOLD
static const uint32_t SENS_RESET_HOLD_MS = 2000; // 長押しで段階3に戻す
static uint8_t g_sens_level = SENS_DEFAULT_LEVEL;
static float   g_loud_db_threshold = LOUD_DB_THRESHOLD;
static Preferences g_prefs;

static float sensThreshold(uint8_t level) {
  return LOUD_DB_THRESHOLD - ((int)level - (int)SENS_DEFAULT_LEVEL) * SENS_STEP_DB;
}

static void applySensLevel(uint8_t level, bool save) {
  g_sens_level = level;
  g_loud_db_threshold = sensThreshold(level);
  Serial.printf("[sens] level %u/%u threshold %.1f dBFS\n",
                (unsigned)level, (unsigned)SENS_LEVELS, g_loud_db_threshold);
  if (save) g_prefs.putUChar("sens_level", level);
  startLedIndicator(level);  // 白の点滅回数で段階を知らせる
}

static void loadSensLevel() {
  g_prefs.begin("intercom", false);
  uint8_t level = g_prefs.getUChar("sens_level", SENS_DEFAULT_LEVEL);
  if (level < 1 || level > SENS_LEVELS) level = SENS_DEFAULT_LEVEL;
  applySensLevel(level, false);
}

#if NOTIFY_SENS_CHANGE
// ---- 感度通知のまとめ (最後の操作から SENS_NOTIFY_DELAY_MS たったら1件だけ送る) ----
static bool     g_sd_active = false;     // まとめの待ち時間中か
static uint8_t  g_sd_from = 0;           // まとめの最初の操作の直前の段階
static bool     g_sd_hold = false;       // 最後の操作が長押しか
static uint32_t g_sd_last_op = 0;        // 最後の操作の時刻

static void noteSensOperation(uint8_t prev_level, bool is_hold) {
  if (!g_sd_active) {
    g_sd_active = true;
    g_sd_from = prev_level;
  }
  g_sd_hold = is_hold;
  g_sd_last_op = millis();
  Serial.printf("[sens] notify scheduled: level %u/%u (from %u/%u) in %u ms\n",
                (unsigned)g_sens_level, (unsigned)SENS_LEVELS,
                (unsigned)g_sd_from, (unsigned)SENS_LEVELS, (unsigned)SENS_NOTIFY_DELAY_MS);
}

// loop() から毎回呼ぶ。待ち時間が終わり、白の点滅も終わっていたら感度通知を保留する
static void serviceSensNotify(uint32_t now) {
  if (!g_sd_active || g_led_ind_active) return;
  if (now - g_sd_last_op < (uint32_t)SENS_NOTIFY_DELAY_MS) return;
  g_sd_active = false;

  // 届いていない感度通知があれば、その「変更前」を引き継いで1件にまとめる
  NotifySlot* pend = findNotifySlot(NK_SENS);
  uint8_t from = pend ? pend->from_level : g_sd_from;
  float th = sensThreshold(g_sens_level);
  char buf[160];
  if (g_sd_hold) {
    snprintf(buf, sizeof(buf), "🎚️ 感度を標準の %u/%u に戻しました（しきい値 %.1f dBFS、変更前 %u/%u）",
             (unsigned)g_sens_level, (unsigned)SENS_LEVELS, th, (unsigned)from, (unsigned)SENS_LEVELS);
  } else {
    snprintf(buf, sizeof(buf), "🎚️ 感度を %u/%u にしました（しきい値 %.1f dBFS、変更前 %u/%u）",
             (unsigned)g_sens_level, (unsigned)SENS_LEVELS, th, (unsigned)from, (unsigned)SENS_LEVELS);
  }
  Serial.printf("[sens] notify queued: level %u/%u (from %u/%u)\n",
                (unsigned)g_sens_level, (unsigned)SENS_LEVELS, (unsigned)from, (unsigned)SENS_LEVELS);
  queueNotify(buf, NK_SENS, from);
}
#endif

// loop() から毎回呼ぶ。短く押す: 次の段階 (5 の次は 1) / 2秒長押し: 段階3に戻す
static void serviceButton() {
  bool hold = M5.BtnA.wasHold();
  if (!hold && !M5.BtnA.wasClicked()) return;
#if NOTIFY_SENS_CHANGE
  uint8_t prev = g_sens_level;
#endif
  if (hold) {
    Serial.println("[sens] reset to default");
    applySensLevel(SENS_DEFAULT_LEVEL, true);
  } else {
    applySensLevel(g_sens_level % SENS_LEVELS + 1, true);
  }
#if NOTIFY_SENS_CHANGE
  noteSensOperation(prev, hold);
#endif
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

  M5.BtnA.setHoldThresh(SENS_RESET_HOLD_MS);
  loadSensLevel();  // 保存されている感度を読み、白の点滅で知らせてから待機色にする

  updateIdleLed();  // 準備完了: 緑 (起動中に切れていたら赤)
#if NOTIFY_SENS_CHANGE
  char boot_msg[160];
  snprintf(boot_msg, sizeof(boot_msg),
           "🔔 AtomU インターホン監視を開始しました（起動テスト通知、感度 %u/%u しきい値 %.1f dBFS）",
           (unsigned)g_sens_level, (unsigned)SENS_LEVELS, sensThreshold(g_sens_level));
  queueNotify(boot_msg, NK_BOOT);
#else
  queueNotify("🔔 AtomU インターホン監視を開始しました（起動テスト通知）", NK_BOOT);
#endif
}

void loop() {
  M5.update();

  // ネットワーク処理はどちらもブロックしない (送信1回分の HTTPS だけはタイムアウトまで待つ)
  uint32_t loop_now = millis();
  serviceWiFi(loop_now);
  serviceButton();
  // serviceButton() が millis() で時刻を記録するので、それ以降は loop_now ではなく
  // 取り直した時刻を使う (古い時刻だと「今 - 記録時刻」が負になり uint32_t で巨大な値になる)
  uint32_t after_btn = millis();
  serviceLedIndicator(after_btn);
#if NOTIFY_SENS_CHANGE
  serviceSensNotify(after_btn);
#endif
  serviceNotify(after_btn);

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

  if (db >= g_loud_db_threshold) {
    loud_accum_ms += 32;  // 1フレーム = 32ms
  }

  bool in_cooldown = (now - g_last_notify) < (uint32_t)NOTIFY_COOLDOWN_SEC * 1000UL;
  if (!in_cooldown && loud_accum_ms >= MIN_LOUD_MS) {
    Serial.printf("[detect] loud %lu ms, peak %.1f dBFS -> notify\n",
                  (unsigned long)loud_accum_ms, db);
    // 送信は serviceNotify() に任せる (失敗したらリトライ)。リトライ中はクールダウン扱い
    g_last_notify = now;
    queueNotify("🔔 インターホンが鳴ったかもしれません", NK_DETECT);
    loud_accum_ms = 0;
    window_start = now;
  }
}
