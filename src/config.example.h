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
