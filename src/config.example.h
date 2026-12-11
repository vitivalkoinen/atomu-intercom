#pragma once
// ============================================================
// AtomU Intercom Notifier - 設定ファイル
// このファイルを編集してから書き込んでください。
// Wi-Fi パスワードと Webhook URL は他人に見せないこと。
// ============================================================

// ---- Wi-Fi (2.4GHz の SSID を使うこと。AtomU は 5GHz 非対応) ----
#define WIFI_SSID     "YOUR_WIFI_SSID"
#define WIFI_PASSWORD "YOUR_WIFI_PASSWORD"

// ---- Discord Webhook URL ----
// Discord のチャンネル設定 > 連携サービス > ウェブフック で作成した URL
#define DISCORD_WEBHOOK_URL "https://discord.com/api/webhooks/XXXX/YYYY"

// ---- 検知パラメータ (実際に鳴らして調整する) ----
// 「大きい音」とみなす音量しきい値 (dBFS, 0 が最大音量。-25 前後から試す)
// 静かな部屋: だいたい -50 以下 / 普通の会話: -30 前後 / チャイム至近: -15 前後
#define LOUD_DB_THRESHOLD (-25.0f)

// ---- 感度の切り替え (本体ボタン。省略してもよい。省略時は下の値になる) ----
// 本体のボタンを押すたびに感度が 1→2→3→4→5→1 と切り替わる (2秒長押しで 3 に戻る)
// 段階3 のしきい値が上の LOUD_DB_THRESHOLD で、1段階ごとにこの値 (dB) だけずれる
// 例: LOUD_DB_THRESHOLD が -25、この値が 5 なら
//     段階1: -15 (鈍い) / 2: -20 / 3: -25 / 4: -30 / 5: -35 (敏感)
// 選んだ段階は本体 (NVS) に保存され、電源を切っても残る
#define SENS_STEP_DB 5.0f

// 感度をボタンで切り替えたとき、変えたあとの感度を Discord に通知するか (省略時は 1)
// 1: 通知する / 0: 通知しない (0 のときは起動テスト通知にも感度を入れない)
// ボタンを続けて押したときは、最後に押してから SENS_NOTIFY_DELAY_MS 後に1件だけ送る
#define NOTIFY_SENS_CHANGE 1

// 最後にボタンを押してから感度通知を送るまでの待ち時間 (ms。省略時は 3000)
// 白の点滅 (最長 2550ms) より長くすること
#define SENS_NOTIFY_DELAY_MS 3000

// 大きい音が累計でこの時間 (ms) 以上続いたら通知する
// チャイムは長めに鳴るので 300ms 程度から。テレビの音などで誤検知したら増やす
#define MIN_LOUD_MS 300

// 通知後、この秒数は再通知しない (連続で鳴っても通知は1回)
#define NOTIFY_COOLDOWN_SEC 60

// ---- 通知の再送 (省略してもよい。省略時は下の値になる) ----
// Discord への送信に失敗したときのリトライ回数 (初回の送信は含まない)
// 失敗するたびに Wi-Fi の再接続を試してから、間隔をあけて送り直す
#define NOTIFY_MAX_RETRIES 3

// リトライの間隔 (ms)。Wi-Fi の再接続が終わるのを待つため数秒あける
#define NOTIFY_RETRY_INTERVAL_MS 5000

// ============================================================
// 機能2: MQTT 経由の WoL (メイン PC の起動)。省略すると機能2 は動かない
// 詳細は docs/specs/02-wol-via-mqtt.md。MQTT のパスワードと MAC アドレスは
// 秘密情報として扱い、config.h にだけ書くこと (コミットしない)
// ============================================================

// 機能2 を有効にする (1) / しない (0)。省略時は 0。
// 1 にするときは、下の MQTT_* と WOL_TARGET_MAC を必ず記入すること (ないとビルドが通らない)
#define ENABLE_WOL_MQTT 0

// ---- MQTT ブローカー (EMQX Cloud Serverless。TLS でつなぎ、証明書を検証する) ----
#define MQTT_HOST "broker.example.com"
// ポート (mqtts)。省略時は 8883
#define MQTT_PORT 8883
// AtomU 用のユーザー名とパスワード (ブローカー側の ACL で cmd の購読と ack/status の Publish だけ許可)
#define MQTT_USER     "atomu-device"
#define MQTT_PASSWORD "YOUR_MQTT_PASSWORD"
// トピックの名前空間。トピックは viti/<名前空間>/atomu/... になる
#define MQTT_TOPIC_NAMESPACE "YOUR_TOPIC_NAMESPACE"
// クライアント ID (省略可。省略時は atomu-<Wi-Fi MAC アドレスの末尾 6 桁 hex>)
// #define MQTT_CLIENT_ID "atomu-xxxxxx"

// ---- WoL (マジックパケットの送り先) ----
// 起動する PC の MAC アドレス (指示の中身では変えられない。この 1 台だけ)
#define WOL_TARGET_MAC "AA:BB:CC:DD:EE:FF"
// サブネットのブロードキャストアドレス (省略可)。省略すると AtomU の IP とサブネットマスクから計算する。
// 255.255.255.255 へはいつも送る
// #define WOL_BROADCAST_IP "192.168.1.255"
// 送り先の UDP ポート (省略時は 9)
#define WOL_PORT 9
