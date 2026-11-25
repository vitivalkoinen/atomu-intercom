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

// ---- Discord Webhook ----
static bool sendDiscord(const String& message) {
  if (WiFi.status() != WL_CONNECTED) return false;
  WiFiClientSecure client;
  client.setInsecure();  // 個人利用の通知専用。証明書検証は省略
  HTTPClient https;
  if (!https.begin(client, DISCORD_WEBHOOK_URL)) return false;
  https.addHeader("Content-Type", "application/json");
  String body = String("{\"content\":\"") + message + "\"}";
  int code = https.POST(body);
  https.end();
  Serial.printf("[discord] POST -> %d\n", code);
  return (code == 204 || code == 200);
}

// ---- Wi-Fi ----
static void connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("[wifi] connecting");
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.printf("\n[wifi] connected: %s\n", WiFi.localIP().toString().c_str());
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

  led(0, 32, 0);  // 準備完了: 緑
  sendDiscord("🔔 AtomU インターホン監視を開始しました（起動テスト通知）");
}

void loop() {
  M5.update();

  if (WiFi.status() != WL_CONNECTED) {
    led(32, 0, 0);  // 切断: 赤
    connectWiFi();
    led(0, 32, 0);
  }

  static uint32_t loud_accum_ms = 0;      // 直近ウィンドウ内の「大きい音」の累積
  static uint32_t window_start = 0;
  static uint32_t last_notify = 0;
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

  bool in_cooldown = (now - last_notify) < (uint32_t)NOTIFY_COOLDOWN_SEC * 1000UL;
  if (!in_cooldown && loud_accum_ms >= MIN_LOUD_MS) {
    Serial.printf("[detect] loud %lu ms, peak %.1f dBFS -> notify\n",
                  (unsigned long)loud_accum_ms, db);
    led(32, 20, 0);  // 検知: オレンジ
    if (sendDiscord("🔔 インターホンが鳴ったかもしれません")) {
      last_notify = now;
    } else {
      last_notify = now - ((uint32_t)NOTIFY_COOLDOWN_SEC * 1000UL - 10000UL);  // 失敗時は10秒後に再試行可
    }
    loud_accum_ms = 0;
    window_start = now;
    delay(300);
    led(0, 32, 0);
  }
}
