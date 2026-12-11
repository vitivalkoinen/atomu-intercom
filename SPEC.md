# SPEC.md — AtomU インターホン通知 / WoL 中継 仕様の全体像

## 目的

インターホンのそばに置いた M5Stack AtomU 1台に、家の中の小さな自動化をまとめます。

1. インターホンが鳴ったら Discord に通知する (留守中や、ヘッドホンをしていて聞こえないとき用)
2. 外部からの指示でメイン PC を Wake-on-LAN で起動する (仕様確定・未実装)
3. 本体ボタンで感度を切り替えたら、その感度を Discord に通知する (実装済み)

## 機能一覧

| # | 機能 | 状態 | 仕様 |
|---|------|------|------|
| 1 | インターホン音を検知して Discord Webhook に通知 | **実装済み** (v1、音量ベースの検知) | [docs/specs/01-intercom-discord-notify.md](docs/specs/01-intercom-discord-notify.md) |
| 2 | MQTT 経由の指示で WoL マジックパケットを送り、メイン PC を起動 | **未実装** (仕様確定 2026-12-11、実装待ち。ブローカーは [ADR-004](docs/adr/004-emqx-cloud-serverless-for-wol.md)) | [docs/specs/02-wol-via-mqtt.md](docs/specs/02-wol-via-mqtt.md) |
| 3 | 本体ボタンで感度を切り替えたら、変えたあとの感度を Discord Webhook に通知 | **実装済み** | [docs/specs/03-sensitivity-discord-notify.md](docs/specs/03-sensitivity-discord-notify.md) |

## ハードウェア

| 項目 | 内容 |
|------|------|
| 本体 | M5Stack AtomU (ESP32-PICO-D4、Flash 4MB) |
| マイク | 内蔵 PDM マイク SPM1423 (M5Unified の `M5.Mic` で使う) |
| LED | 内蔵 SK6812 × 1 (GPIO27、FastLED で制御) |
| ボタン | 本体のボタン × 1 (GPIO39、M5Unified の `M5.BtnA` で読む)。感度の切り替えに使う (機能3 で、切り替えを Discord にも通知する。機能3) |
| 電源 | USB-A から常時給電 (充電器、ルーターの USB ポートなど) |
| ネットワーク | 2.4GHz Wi-Fi (STA モード。5GHz は使えない) |

## システム構成

```
                 ┌──────────── AtomU ────────────┐
 チャイム音 ───▶ │ マイク → 音量判定 (機能1)     │ ──HTTPS POST──▶ Discord Webhook ──▶ スマホ等
                 │                               │
 指示元 (柊)     │ MQTT 購読 → WoL 送信 (機能2)  │ ──UDP ブロードキャスト──▶ メイン PC (LAN)
   ──▶ EMQX Cloud ──TLS──▶                        │
                 └───────────────────────────────┘
                     (機能2 は未実装)
```

## ソフトウェア構成

- ビルド: PlatformIO (`env:m5stack-atom`、`platform = espressif32 @ ^8.0.0`、`framework = arduino`)
- ライブラリ: M5Unified (^0.3.0)、FastLED (^3.10.10)
- ソース: `src/main.cpp` (今は1ファイルに全部入っている)
- 設定: `src/config.h` (gitignore 対象)。ひな形は `src/config.example.h`
- パーティション: `huge_app.csv` (アプリ 3MB × 1、**OTA は使えない**)。理由は [CLAUDE.md](CLAUDE.md) を参照

## 共通の仕様

### 起動処理

1. M5Unified を初期化し、シリアル (115200 bps) を開いて `=== AtomU Intercom Notifier v1 ===` を出力する
2. LED を青にする (起動中)
3. Wi-Fi に接続する (つながるまで待ち続ける)
4. マイクを起動する
5. LED を緑にする (監視中) → Discord に起動テスト通知を送る

### Wi-Fi

- 起動時: `WIFI_SSID` / `WIFI_PASSWORD` で STA 接続する。つながるまで 500ms ごとに状態を確認し、タイムアウトはない (つながるまでブロックするのは起動時だけ)。自動再接続 (`WiFi.setAutoReconnect(true)`) を有効にし、モデムスリープは無効にする (`WiFi.setSleep(false)`)
- 起動後: 再接続はブロックしない。メインループで毎回接続状態を確認し、切断に気づいたらまず自動再接続に任せる。15 秒たってもつながらなければ `WiFi.reconnect()` を呼び、以後もつながるまで 15 秒ごとに呼ぶ (待たずにすぐ戻る)
- 切断中もマイクの監視と検知は続ける。通知は再接続するまで送れない (送信の失敗として数え、リトライする。詳細は [docs/specs/01-intercom-discord-notify.md](docs/specs/01-intercom-discord-notify.md))
- Discord への送信に失敗したときも再接続を要求する
- 切断・再接続に気づいたら、その時点で LED を赤・緑に切り替える (通知を送っていなくても状態と色がずれない)
- 方針の背景は [ADR-003](docs/adr/003-non-blocking-discord-retry.md) を参照

### LED 表示 (明るさ 40/255)

| 色 | RGB | 意味 |
|----|-----|------|
| 青 | (0, 0, 32) | 起動中 (Wi-Fi 接続とマイク初期化) |
| 緑 | (0, 32, 0) | 監視中 (通常の状態) |
| 白 (点滅) | (24, 24, 24) | 感度の段階を表示中 (段階の数だけ点滅する。起動時とボタンで切り替えたとき) |
| オレンジ | (32, 20, 0) | Discord に通知を送っている (POST 1回の間。起動テスト通知・感度通知・リトライでも点く。送信が終わったらすぐ緑、切断中なら赤に戻る) |
| 赤 | (32, 0, 0) | Wi-Fi が切れて再接続中 (切断に気づいた時点で赤、再接続したら緑に戻る) |

機能2 で LED 表示を足す場合も、この表と色がかぶらないように決めて、ここに書き足す。

### 設定項目 (config.h)

| 名前 | 用途 | 機能 |
|------|------|------|
| `WIFI_SSID` / `WIFI_PASSWORD` | Wi-Fi 接続 | 共通 |
| `DISCORD_WEBHOOK_URL` | 通知先 | 1 |
| `LOUD_DB_THRESHOLD` | 大きい音とみなす音量 (dBFS)。感度が段階3 のときの値 | 1 |
| `SENS_STEP_DB` | 本体ボタンで感度を1段階変えたときのしきい値の変化量 (省略可) | 1 |
| `MIN_LOUD_MS` | 通知するまでに必要な大きい音の累計時間 | 1 |
| `NOTIFY_COOLDOWN_SEC` | 通知したあと再通知しない時間 | 1 |
| `NOTIFY_MAX_RETRIES` | 送信に失敗したときのリトライ回数 (初回を含まない)。省略可、デフォルト 3 | 1 |
| `NOTIFY_RETRY_INTERVAL_MS` | リトライの間隔 (ms)。省略可、デフォルト 5000 | 1 |
| `NOTIFY_SENS_CHANGE` | 感度を切り替えたら Discord に通知する (1) / しない (0)。省略可、デフォルト 1 | 3 |
| `SENS_NOTIFY_DELAY_MS` | 最後にボタンを押してから感度通知を送るまでの待ち時間 (ms)。省略可、デフォルト 3000 | 3 |

機能2 で増える予定の項目は [docs/specs/02-wol-via-mqtt.md](docs/specs/02-wol-via-mqtt.md)、機能3 の項目の詳細は [docs/specs/03-sensitivity-discord-notify.md](docs/specs/03-sensitivity-discord-notify.md) に書いてある。

### セキュリティの方針

- Wi-Fi のパスワード・Webhook URL・(今後の) MQTT 認証情報は `config.h` にだけ書き、リポジトリには入れない
- Discord への HTTPS は `setInsecure()` で証明書を検証しない (個人で使う通知専用なので割り切っている)

## 今後の拡張候補

- 機能1: チャイムの周波数パターン判定 (Goertzel) を足して誤検知を減らす
- 機能2: MQTT 経由の WoL 中継 (仕様確定・未実装。[docs/specs/02-wol-via-mqtt.md](docs/specs/02-wol-via-mqtt.md))
- 機能3: 感度の切り替えの Discord 通知 (実装済み。[docs/specs/03-sensitivity-discord-notify.md](docs/specs/03-sensitivity-discord-notify.md))
