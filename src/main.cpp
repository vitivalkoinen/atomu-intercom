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

// ---- 機能2 (MQTT 経由の WoL) の有効化。古い config.h (項目なし) ではオフ ----
#ifndef ENABLE_WOL_MQTT
#define ENABLE_WOL_MQTT 0
#endif

#if ENABLE_WOL_MQTT
#include <WiFiUdp.h>
#include <mqtt_client.h>
#include <esp_sntp.h>
#include <esp_mac.h>
#include <esp_tls.h>
#include <cJSON.h>
#include <time.h>
#endif

// ---- LED (AtomU: SK6812 x1, GPIO27) ----
#define LED_PIN 27
CRGB g_led[1];

static void led(uint8_t r, uint8_t g, uint8_t b) {
  g_led[0] = CRGB(r, g, b);
  FastLED.show();
}

// 表示の優先順位: 赤 (Wi-Fi 切断) ＞ オレンジ (Discord 送信中) ＞ 紫 (WoL 送信) ＞ 白の点滅 (感度表示) ＞ 緑
// 感度の段階を白の点滅回数で表示している間は true (待機色で上書きしない)
static bool     g_led_ind_active = false;
static uint32_t g_led_ind_start = 0;
static uint8_t  g_led_ind_count = 0;
static int8_t   g_led_ind_lit = -1;      // 今の点灯状態 (-1: まだ何も出していない)
// WoL のマジックパケットを送ったとき、紫を WOL_LED_MS だけ光らせる
static const uint32_t WOL_LED_MS = 500;
static bool     g_led_wol_active = false;
static uint32_t g_led_wol_start = 0;

// 待機中の色を Wi-Fi の状態に合わせる (切断: 赤 / WoL 送信直後: 紫 / 監視中: 緑)
static void updateIdleLed() {
  if (WiFi.status() != WL_CONNECTED) {
    g_led_ind_active = false;  // 赤は白の点滅より優先: 点滅を途中でやめる
    led(32, 0, 0);
    return;
  }
  if (g_led_wol_active) {
    led(128, 0, 255);          // 紫 (オレンジのあとに戻すときも紫)
    return;
  }
  if (g_led_ind_active) {
    g_led_ind_lit = -1;        // 点滅が終わったら serviceLedIndicator() が戻す。次の loop で描き直す
    return;
  }
  led(0, 32, 0);
}

#if ENABLE_WOL_MQTT
// 紫を光らせ始める。白の点滅中ならそれをやめる (紫のほうが優先)
static void startWolLed() {
  g_led_wol_active = true;
  g_led_wol_start = millis();
  g_led_ind_active = false;
  updateIdleLed();
}

// loop() から毎回呼ぶ。紫を WOL_LED_MS 光らせたら待機色に戻す
static void serviceWolLed(uint32_t now) {
  if (!g_led_wol_active || now - g_led_wol_start < WOL_LED_MS) return;
  g_led_wol_active = false;
  updateIdleLed();
}
#endif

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
  if (WiFi.status() != WL_CONNECTED) {  // Wi-Fi 切断 (赤) が優先: 点滅を中断する
    updateIdleLed();
    return;
  }
  if (g_led_wol_active) return;         // 紫が優先。紫が終わってから点滅の続きを描く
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
// http_status_failure: HTTP ステータスが返った失敗 (429 を含む 4xx/5xx) のとき true になる。
// このとき Wi-Fi はつながっているので、呼び出し側は再接続を要求しない (ADR-005)
static bool sendDiscord(const String& message, bool* http_status_failure) {
  *http_status_failure = false;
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
      *http_status_failure = true;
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
  bool http_status_failure = false;
  bool ok = sendDiscord(n->msg, &http_status_failure);
  updateIdleLed();
  if (ok) {
    n->pending = false;
    return;
  }

  if (n->retry < NOTIFY_MAX_RETRIES) {
    ++n->retry;
    if (http_status_failure) {
      Serial.println("[wifi] reconnect skipped (HTTP status returned, wifi is up)");
    } else {
      requestWiFiReconnect("discord send failed");
    }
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

#if ENABLE_WOL_MQTT
// ============================================================
// 機能2: MQTT 経由の WoL (docs/specs/02-wol-via-mqtt.md)
// esp-mqtt のイベントハンドラは esp-mqtt 自身のタスクで動く。ハンドラの中では
// 受信データをキューに積むだけにし、検証・マジックパケット・Discord 通知は loop() 側 (serviceWol) で行う。
// ============================================================
#ifndef MQTT_PORT
#define MQTT_PORT 8883
#endif
#ifndef WOL_PORT
#define WOL_PORT 9
#endif
#if !defined(MQTT_HOST) || !defined(MQTT_USER) || !defined(MQTT_PASSWORD) || \
    !defined(MQTT_TOPIC_NAMESPACE) || !defined(WOL_TARGET_MAC)
#error "ENABLE_WOL_MQTT=1 には MQTT_HOST / MQTT_USER / MQTT_PASSWORD / MQTT_TOPIC_NAMESPACE / WOL_TARGET_MAC が必要です (config.example.h 参照)"
#endif

static const int64_t  WOL_EXPIRE_SEC = 120;          // issued_at からこの秒数を超えたら expired
static const int64_t  WOL_FUTURE_SKEW_SEC = 30;      // 未来側の時計ずれの許容
static const uint32_t WOL_MIN_INTERVAL_MS = 60000;   // マジックパケット送信の最小間隔
static const uint8_t  WOL_DEDUP_N = 16;              // 重複排除で覚える id の数
static const uint8_t  WOL_REPEAT = 3;                // 宛先ごとの送信回数
static const uint32_t WOL_PACKET_INTERVAL_MS = 100;  // パケットの送信間隔
static const size_t   WOL_ID_MAX = 64;
static const size_t   CMD_MAX = 320;                 // 指示ペイロードの上限 (超えたら invalid)
static const uint32_t NTP_SYNC_INTERVAL_MS = 6UL * 3600UL * 1000UL;
static const time_t   TIME_VALID_AFTER = 1700000000; // これより後なら時刻合わせ済みとみなす

// ルート CA: DigiCert Global Root G2 (有効期限 2038-01-15。公開情報)
static const char MQTT_ROOT_CA[] =
"-----BEGIN CERTIFICATE-----\n"
"MIIDjjCCAnagAwIBAgIQAzrx5qcRqaC7KGSxHQn65TANBgkqhkiG9w0BAQsFADBh\n"
"MQswCQYDVQQGEwJVUzEVMBMGA1UEChMMRGlnaUNlcnQgSW5jMRkwFwYDVQQLExB3\n"
"d3cuZGlnaWNlcnQuY29tMSAwHgYDVQQDExdEaWdpQ2VydCBHbG9iYWwgUm9vdCBH\n"
"MjAeFw0xMzA4MDExMjAwMDBaFw0zODAxMTUxMjAwMDBaMGExCzAJBgNVBAYTAlVT\n"
"MRUwEwYDVQQKEwxEaWdpQ2VydCBJbmMxGTAXBgNVBAsTEHd3dy5kaWdpY2VydC5j\n"
"b20xIDAeBgNVBAMTF0RpZ2lDZXJ0IEdsb2JhbCBSb290IEcyMIIBIjANBgkqhkiG\n"
"9w0BAQEFAAOCAQ8AMIIBCgKCAQEAuzfNNNx7a8myaJCtSnX/RrohCgiN9RlUyfuI\n"
"2/Ou8jqJkTx65qsGGmvPrC3oXgkkRLpimn7Wo6h+4FR1IAWsULecYxpsMNzaHxmx\n"
"1x7e/dfgy5SDN67sH0NO3Xss0r0upS/kqbitOtSZpLYl6ZtrAGCSYP9PIUkY92eQ\n"
"q2EGnI/yuum06ZIya7XzV+hdG82MHauVBJVJ8zUtluNJbd134/tJS7SsVQepj5Wz\n"
"tCO7TG1F8PapspUwtP1MVYwnSlcUfIKdzXOS0xZKBgyMUNGPHgm+F6HmIcr9g+UQ\n"
"vIOlCsRnKPZzFBQ9RnbDhxSJITRNrw9FDKZJobq7nMWxM4MphQIDAQABo0IwQDAP\n"
"BgNVHRMBAf8EBTADAQH/MA4GA1UdDwEB/wQEAwIBhjAdBgNVHQ4EFgQUTiJUIBiV\n"
"5uNu5g/6+rkS7QYXjzkwDQYJKoZIhvcNAQELBQADggEBAGBnKJRvDkhj6zHd6mcY\n"
"1Yl9PMWLSn/pvtsrF9+wX3N3KjITOYFnQoQj8kVnNeyIv/iPsGEMNKSuIEyExtv4\n"
"NeF22d+mQrvHRAiGfzZ0JFrabA0UWTW98kndth/Jsw1HKj2ZL7tcu7XUIOGZX1NG\n"
"Fdtom/DzMNU+MeKNhJ7jitralj41E6Vf8PlwUHBHQRFXGU7Aj64GxJUTFy8bJZ91\n"
"8rGOmaFvE7FBcf6IKshPECBV1/MUReXgRPTqh5Uykw7+U0b6LJ3/iyK5S9kJRaTe\n"
"pLiaWN0bfVKfjllDiIGknibVb63dDcY3fe0Dkhvld1927jyNxF1WW6LZZm6zNTfl\n"
"MrY=\n"
"-----END CERTIFICATE-----\n";

// ---- esp-mqtt タスクと loop() の受け渡し ----
struct CmdMsg {
  uint16_t len;
  bool     overflow;       // CMD_MAX を超えた (中身は捨てて invalid にする)
  char     data[CMD_MAX];
};
static QueueHandle_t g_cmd_q = nullptr;
static esp_mqtt_client_handle_t g_mqtt = nullptr;
static volatile bool g_mqtt_up = false;
static String g_topic_cmd, g_topic_ack, g_topic_status, g_client_id;

static bool    g_wol_ready = false;
static uint8_t g_wol_mac[6];
static bool    g_time_ok = false;

// 重複排除: 送った (sent) 指示の id を直近 WOL_DEDUP_N 件
static String   g_dedup[WOL_DEDUP_N];
static uint8_t  g_dedup_head = 0;
static uint32_t g_wol_last_sent = 0;
static bool     g_wol_has_sent = false;

// マジックパケットの送信 (ブロックしない。serviceWolBurst() が 1 パケットずつ進める)
static WiFiUDP  g_udp;
static uint8_t  g_magic[102];
static IPAddress g_dst[2];
static uint8_t  g_dst_n = 0;
static bool     g_burst_active = false;
static uint8_t  g_burst_idx = 0, g_burst_total = 0, g_burst_ok = 0;
static uint32_t g_burst_next = 0;
static String   g_burst_id;

static void mqttEventHandler(void*, esp_event_base_t, int32_t event_id, void* event_data) {
  auto* ev = (esp_mqtt_event_handle_t)event_data;
  static CmdMsg acc;  // このタスクだけが触る。分割されて届いたペイロードを組み立てる
  switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
      g_mqtt_up = true;
      Serial.printf("[mqtt] connected (heap=%u maxblk=%u)\n",
                    (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
      esp_mqtt_client_subscribe_single(ev->client, g_topic_cmd.c_str(), 1);
      esp_mqtt_client_enqueue(ev->client, g_topic_status.c_str(), "online", 6, 1, 1, true);
      break;
    case MQTT_EVENT_DISCONNECTED:
      g_mqtt_up = false;
      Serial.println("[mqtt] disconnected (自動で再接続します)");
      break;
    case MQTT_EVENT_SUBSCRIBED:
      Serial.printf("[mqtt] subscribed msg_id=%d\n", ev->msg_id);
      break;
    case MQTT_EVENT_DATA: {
      if (ev->current_data_offset == 0) {
        acc.len = 0;
        acc.overflow = (ev->total_data_len > (int)CMD_MAX);
      }
      if (!acc.overflow) {
        if (ev->current_data_offset + ev->data_len <= (int)CMD_MAX) {
          memcpy(acc.data + ev->current_data_offset, ev->data, ev->data_len);
          acc.len = ev->current_data_offset + ev->data_len;
        } else {
          acc.overflow = true;
        }
      }
      if (ev->current_data_offset + ev->data_len >= ev->total_data_len) {
        if (acc.overflow) acc.len = 0;
        if (xQueueSend(g_cmd_q, &acc, 0) != pdTRUE) {
          Serial.println("[mqtt] cmd queue full, dropped");
        }
      }
      break;
    }
    case MQTT_EVENT_ERROR: {
      auto* eh = ev->error_handle;
      if (eh->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
        Serial.printf("[mqtt] connection refused (code %d: 認証情報を確認)\n",
                      (int)eh->connect_return_code);
      } else if (eh->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
        Serial.printf("[mqtt] transport error: tls_err=0x%x tls_stack=0x%x errno=%d\n",
                      (unsigned)eh->esp_tls_last_esp_err, (unsigned)eh->esp_tls_stack_err,
                      (int)eh->esp_transport_sock_errno);
      } else {
        Serial.printf("[mqtt] error type %d\n", (int)eh->error_type);
      }
      break;
    }
    default:
      break;
  }
}

static bool parseMac(const char* s, uint8_t out[6]) {
  unsigned v[6];
  char c;
  if (sscanf(s, "%x%c%x%c%x%c%x%c%x%c%x", &v[0], &c, &v[1], &c, &v[2], &c, &v[3], &c, &v[4], &c, &v[5]) != 11) {
    return false;
  }
  for (int i = 0; i < 6; ++i) {
    if (v[i] > 0xFF) return false;
    out[i] = (uint8_t)v[i];
  }
  return true;
}

// 結果を ack で返す。id が読めなければ null
static void wolPublishAck(const char* id, const char* result) {
  cJSON* o = cJSON_CreateObject();
  if (!o) return;
  cJSON_AddNumberToObject(o, "v", 1);
  if (id) cJSON_AddStringToObject(o, "id", id);
  else cJSON_AddNullToObject(o, "id");
  cJSON_AddStringToObject(o, "result", result);
  char* js = cJSON_PrintUnformatted(o);
  if (js) {
    int r = esp_mqtt_client_enqueue(g_mqtt, g_topic_ack.c_str(), js, 0, 1, 0, true);
    Serial.printf("[mqtt] ack %s (id=%s) %s\n", result, id ? id : "null", r < 0 ? "enqueue failed" : "queued");
    cJSON_free(js);
  }
  cJSON_Delete(o);
}

static void wolStartBurst(const String& id) {
  g_dst_n = 0;
  g_dst[g_dst_n++] = IPAddress(255, 255, 255, 255);
  IPAddress sub;
#ifdef WOL_BROADCAST_IP
  if (!sub.fromString(WOL_BROADCAST_IP)) sub = IPAddress((uint32_t)0);
#else
  sub = IPAddress((uint32_t)(WiFi.localIP() | ~WiFi.subnetMask()));
#endif
  if ((uint32_t)sub != 0 && (uint32_t)sub != 0xFFFFFFFFUL) g_dst[g_dst_n++] = sub;
  g_burst_total = g_dst_n * WOL_REPEAT;
  g_burst_idx = 0;
  g_burst_ok = 0;
  g_burst_next = millis();
  g_burst_id = id;
  g_burst_active = true;
  startWolLed();
}

// loop() から毎回呼ぶ。送る時刻になっていれば 1 パケットだけ送る (宛先を交互に)
static void serviceWolBurst(uint32_t now) {
  if (!g_burst_active || (int32_t)(now - g_burst_next) < 0) return;
  IPAddress dst = g_dst[g_burst_idx % g_dst_n];
  bool ok = g_udp.beginPacket(dst, WOL_PORT) && g_udp.write(g_magic, sizeof(g_magic)) == sizeof(g_magic) &&
            g_udp.endPacket();
  if (ok) ++g_burst_ok;
  Serial.printf("[wol] packet %u/%u -> %s:%u %s\n", (unsigned)(g_burst_idx + 1), (unsigned)g_burst_total,
                dst.toString().c_str(), (unsigned)WOL_PORT, ok ? "ok" : "FAILED");
  ++g_burst_idx;
  g_burst_next = now + WOL_PACKET_INTERVAL_MS;
  if (g_burst_idx < g_burst_total) return;

  g_burst_active = false;
  if (g_burst_ok == 0) {
    // 1 つも送れなかった: sent は返さない。同じ id・直後の再指示で送り直せるように記録を戻す
    Serial.println("[wol] all packets failed (Wi-Fi を確認)");
    g_wol_has_sent = false;
    g_dedup_head = (g_dedup_head + WOL_DEDUP_N - 1) % WOL_DEDUP_N;
    g_dedup[g_dedup_head] = "";
    return;
  }
  Serial.printf("[wol] sent (%u/%u packets ok)\n", (unsigned)g_burst_ok, (unsigned)g_burst_total);
  wolPublishAck(g_burst_id.c_str(), "sent");
  queueNotify("WoLマジックパケットを送信しました（desktop-vv）", NK_WOL);
}

// 指示の検証。最初にあてはまった result を ack で返して終わる
static void handleWolCmd(const CmdMsg& m) {
  cJSON* root = (m.overflow || m.len == 0) ? nullptr : cJSON_ParseWithLength(m.data, m.len);
  String id;
  bool has_id = false;
  const char* result = nullptr;

  if (!root || !cJSON_IsObject(root)) {
    result = "invalid";
  } else {
    cJSON* jid = cJSON_GetObjectItemCaseSensitive(root, "id");
    cJSON* jv = cJSON_GetObjectItemCaseSensitive(root, "v");
    cJSON* jact = cJSON_GetObjectItemCaseSensitive(root, "action");
    cJSON* jiss = cJSON_GetObjectItemCaseSensitive(root, "issued_at");
    if (cJSON_IsString(jid) && jid->valuestring && jid->valuestring[0] && strlen(jid->valuestring) <= WOL_ID_MAX) {
      id = jid->valuestring;
      has_id = true;
    }
    if (!has_id || !cJSON_IsNumber(jv) || jv->valuedouble != 1 ||
        !cJSON_IsString(jact) || !jact->valuestring || strcmp(jact->valuestring, "wake") != 0 ||
        !cJSON_IsNumber(jiss) || jiss->valuedouble < 0 || jiss->valuedouble > 4e12) {
      result = "invalid";
    } else {
      int64_t issued = (int64_t)jiss->valuedouble;
      int64_t now_s = (int64_t)time(nullptr);
      if (issued > now_s + WOL_FUTURE_SKEW_SEC) {
        result = "invalid";
      } else if (now_s - issued > WOL_EXPIRE_SEC) {
        result = "expired";
      } else {
        for (auto& d : g_dedup) if (d.length() && d == id) result = "duplicate";
        if (!result && g_wol_has_sent && millis() - g_wol_last_sent < WOL_MIN_INTERVAL_MS) {
          result = "rate_limited";
        }
      }
    }
  }
  if (root) cJSON_Delete(root);

  const char* ack_id = has_id ? id.c_str() : nullptr;
  Serial.printf("[wol] cmd id=%s -> %s\n", ack_id ? ack_id : "null", result ? result : "send");
  if (result) {
    wolPublishAck(ack_id, result);
    return;
  }
  // 送る。記録するのは sent の id だけ。ack と Discord 通知は 6 パケット送り終わってから
  g_dedup[g_dedup_head] = id;
  g_dedup_head = (g_dedup_head + 1) % WOL_DEDUP_N;
  g_wol_last_sent = millis();
  g_wol_has_sent = true;
  wolStartBurst(id);
}

static void wolStartMqtt() {
  esp_mqtt_client_config_t cfg = {};
  cfg.broker.address.hostname = MQTT_HOST;
  cfg.broker.address.port = MQTT_PORT;
  cfg.broker.address.transport = MQTT_TRANSPORT_OVER_SSL;
  cfg.broker.verification.certificate = MQTT_ROOT_CA;  // サーバ証明書を検証する (SNI は hostname から)
  cfg.credentials.username = MQTT_USER;
  cfg.credentials.client_id = g_client_id.c_str();
  cfg.credentials.authentication.password = MQTT_PASSWORD;
  cfg.session.keepalive = 60;
  cfg.session.disable_clean_session = false;
  cfg.session.last_will.topic = g_topic_status.c_str();
  cfg.session.last_will.msg = "offline";
  cfg.session.last_will.msg_len = 7;
  cfg.session.last_will.qos = 1;
  cfg.session.last_will.retain = true;
  g_mqtt = esp_mqtt_client_init(&cfg);
  if (!g_mqtt) {
    Serial.println("[mqtt] init failed");
    return;
  }
  esp_mqtt_client_register_event(g_mqtt, MQTT_EVENT_ANY, mqttEventHandler, nullptr);
  esp_err_t err = esp_mqtt_client_start(g_mqtt);
  Serial.printf("[mqtt] start %s:%d as %s (%s)\n", MQTT_HOST, (int)MQTT_PORT, g_client_id.c_str(),
                err == ESP_OK ? "ok" : "FAILED");
}

// 時刻合わせ。合うまで間隔を延ばしながら (10 秒 → 最大 5 分) SNTP を張り直す。ブロックしない
static void serviceNtp(uint32_t now) {
  static uint32_t next = 0, backoff = 10000;
  if (g_time_ok) return;
  if (time(nullptr) > TIME_VALID_AFTER) {
    g_time_ok = true;
    time_t t = time(nullptr);
    struct tm tmv;
    gmtime_r(&t, &tmv);
    Serial.printf("[ntp] synced: %04d-%02d-%02d %02d:%02d:%02d UTC\n", tmv.tm_year + 1900, tmv.tm_mon + 1,
                  tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    return;
  }
  if (WiFi.status() != WL_CONNECTED || (int32_t)(now - next) < 0) return;
  Serial.printf("[ntp] sync start (ntp.nict.jp / pool.ntp.org), 次の確認は %u ms 後\n", (unsigned)backoff);
  sntp_set_sync_interval(NTP_SYNC_INTERVAL_MS);  // 合ったあとは 6 時間ごとに自動で再同期
  configTime(0, 0, "ntp.nict.jp", "pool.ntp.org");
  next = now + backoff;
  backoff = backoff * 2 > 300000 ? 300000 : backoff * 2;
}

static void wolInit() {
  if (strlen(MQTT_PASSWORD) == 0) Serial.println("[mqtt] MQTT_PASSWORD が空です (config.h に記入)");
  if (!parseMac(WOL_TARGET_MAC, g_wol_mac)) {
    Serial.println("[wol] WOL_TARGET_MAC の形式が不正です (例 AA:BB:CC:DD:EE:FF)。機能2 は動きません");
    return;
  }
  memset(g_magic, 0xFF, 6);
  for (int i = 0; i < 16; ++i) memcpy(g_magic + 6 + i * 6, g_wol_mac, 6);

  String base = String("viti/") + MQTT_TOPIC_NAMESPACE + "/atomu/";
  g_topic_cmd = base + "cmd/wol";
  g_topic_ack = base + "ack/wol";
  g_topic_status = base + "status";
#ifdef MQTT_CLIENT_ID
  g_client_id = MQTT_CLIENT_ID;
#else
  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  char buf[24];
  snprintf(buf, sizeof(buf), "atomu-%02x%02x%02x", mac[3], mac[4], mac[5]);
  g_client_id = buf;
#endif
  g_cmd_q = xQueueCreate(4, sizeof(CmdMsg));
  if (!g_cmd_q) {
    Serial.println("[wol] queue create failed");
    return;
  }
  g_wol_ready = true;
  Serial.println("[wol] enabled (時刻合わせのあと MQTT に接続します)");
}

// loop() から毎回呼ぶ。どれもブロックしない
static void serviceWol(uint32_t now) {
  serviceWolLed(now);
  if (!g_wol_ready) return;
  serviceNtp(now);
  if (g_time_ok && !g_mqtt) wolStartMqtt();  // 時刻が合うまでは接続しない (証明書の期限確認と指示の期限判定のため)
  static CmdMsg m;
  while (xQueueReceive(g_cmd_q, &m, 0) == pdTRUE) handleWolCmd(m);
  serviceWolBurst(now);
}
#endif  // ENABLE_WOL_MQTT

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
  Serial.println("\n=== AtomU Intercom Notifier v2 ===");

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
#if ENABLE_WOL_MQTT
  wolInit();
#endif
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
#if ENABLE_WOL_MQTT
  serviceWol(after_btn);  // 指示の検証・マジックパケット送信。WoL 通知はこの直後の serviceNotify() で送る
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
