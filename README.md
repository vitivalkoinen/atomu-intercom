# AtomU インターホン通知 (機能1) と MQTT 経由の WoL (機能2)

AtomU の内蔵マイクでインターホンのチャイムを検知し、Discord に通知するファームウェアです。オプションで、MQTT 経由の指示を受けてメイン PC を Wake-on-LAN で起動する機能2 も入っています (デフォルトはオフ。[機能2](#機能2-mqtt-経由の-wol-メイン-pc-の起動))。

## 仕組み

- AtomU が Wi-Fi に常時接続し、マイクで周囲の音を監視
- 一定以上の音量が一定時間続いたら Discord Webhook へ POST
- v1 は音量ベースの検知。誤検知が多い場合はチャイム音の周波数パターン判定を追加予定

## 用意するもの

- M5Stack AtomU 本体
- 常時給電できる USB-A ポート (充電器、ルーターの USB ポートなど)
- 2.4GHz Wi-Fi
- PlatformIO が使える PC (書き込み用)

## セットアップ手順

### 1. Discord Webhook を作る

1. Discord で通知を受けたいチャンネルを開く
2. チャンネル設定 > 連携サービス > ウェブフック > 新しいウェブフック
3. 名前を付けて「ウェブフック URL をコピー」

※ この URL は秘密情報です。公開しないでください。

### 2. PlatformIO の準備

PlatformIO Core (CLI) か VS Code の PlatformIO 拡張を用意する。CLI はリポジトリ直下の `.venv/` に [uv](https://docs.astral.sh/uv/) で入れる (Python 環境は uv で管理する方針。`python3 -m venv` や `pip` は直接使わない):

```sh
uv venv .venv
uv pip install --python .venv/bin/python platformio
```

以降は `.venv/bin/pio` で PlatformIO を呼ぶ。

ボード (`m5stack-atom`) と依存ライブラリ (M5Unified / FastLED) は `platformio.ini` に定義済みで、初回ビルド時に自動で取得される。

### 3. 設定を記入

`src/config.example.h` を `src/config.h` にコピーし、以下を自分の環境に書き換える
(`config.h` は `.gitignore` 済み。コミットしないこと):

- `WIFI_SSID` / `WIFI_PASSWORD`
- `DISCORD_WEBHOOK_URL` (手順1でコピーした URL)

ほかの項目 (感度通知の `NOTIFY_SENS_CHANGE` / `SENS_NOTIFY_DELAY_MS` など) は省略してもデフォルト値で動く。説明は `config.example.h` を参照。機能2 (WoL) を使うときの設定は [機能2](#機能2-mqtt-経由の-wol-メイン-pc-の起動) の節を参照。

### 4. ビルドと書き込み

1. AtomU を PC に USB 接続
2. `.venv/bin/pio run` でビルド、`.venv/bin/pio run -t upload` で書き込み
3. 起動すると Discord に「監視を開始しました（起動テスト通知）」が届けば疎通 OK

### 5. 感度の調整 (大事)

#### 本体のボタンで切り替える (書き込み直し不要)

本体のボタンを押すたびに感度が 1→2→3→4→5→1 と切り替わる。LED が白で段階の数だけ点滅して、今の段階を知らせる。

| 段階 | しきい値 (デフォルト設定のとき) | 目安 |
|------|------|------|
| 1 | -15 dBFS | 最も鈍い。チャイムのすぐ近くに置くとき |
| 2 | -20 dBFS | |
| 3 | -25 dBFS | 標準 (`LOUD_DB_THRESHOLD` の値) |
| 4 | -30 dBFS | |
| 5 | -35 dBFS | 最も敏感。インターホンから離れて置くとき |

- 2 秒長押しで段階3 に戻る
- 選んだ段階は本体に保存され、電源を抜いても残る
- 起動したときも、今の段階を白の点滅で知らせる
- 切り替えると、変えたあとの段階としきい値を Discord にも通知する (例: `🎚️ 感度を 4/5 にしました（しきい値 -30.0 dBFS、変更前 3/5）`)
  - 続けて押したときは、最後に押してから 3 秒後 (`SENS_NOTIFY_DELAY_MS`) に最後の段階を1件だけ送る
  - 起動テスト通知にも今の感度が入る
  - 通知が要らないときは `config.h` に `#define NOTIFY_SENS_CHANGE 0` を書く

#### 実際の音量を見て決める

1. `.venv/bin/pio device monitor` でシリアルモニタを開く (115200 bps)
2. AtomU をインターホンの近くに置いて、実際にチャイムを鳴らす
3. シリアルモニタに出る dBFS 値を確認
   - チャイム時: 例 -12 dBFS
   - 普段の生活音: 例 -35 dBFS
4. 両者の中間くらいのしきい値になる段階をボタンで選ぶ (今のしきい値はボタンを押したときの `[sens] level 3/5 threshold -25.0 dBFS` で分かる)
5. 段階1〜5 で合わないときは、`LOUD_DB_THRESHOLD` (段階3 の値) や `SENS_STEP_DB` (1段階の幅) を変えて書き込み直す
6. テレビの音やドアの開閉音で誤通知が来たら `MIN_LOUD_MS` を増やす (500〜800)

## 設置のコツ

- AtomU のマイクは本体の小さい穴。インターホンのスピーカーに近いほど検知が安定する
- まずはインターホン親機の近く (1m 以内) に置いて様子を見る
- LED 表示: 青 = 起動中 (Wi-Fi 接続中) / 緑 = 監視中 / オレンジ = 通知を送信中 / 赤 = Wi-Fi 切断 / 紫 = WoL のマジックパケットを送信 (0.5 秒) / 白の点滅 = 感度の段階 (点滅の回数が段階)。重なったときは 赤 ＞ オレンジ ＞ 紫 ＞ 白の点滅 の順で表示する

## トラブルシューティング

- **起動テスト通知が来ない**: Webhook URL と Wi-Fi 設定を確認。シリアルモニタに `[discord] POST -> 204` が出ていれば送信成功
- **`[discord] POST -> -1 (connection refused)` などで通知が届かない**: 送信に失敗すると 5 秒おきに最大 3 回送り直す (通信そのものの失敗では Wi-Fi の再接続も要求する。HTTP 429 などステータスが返った失敗では、Wi-Fi はつながっているので再接続しない) (`NOTIFY_MAX_RETRIES` / `NOTIFY_RETRY_INTERVAL_MS` で変更可)。失敗時のログの `tls error` 行と `wifi=... rssi=... heap=... maxblk=...` 行を見て切り分ける
  - `wifi=` が `CONNECTED` 以外、または `rssi` が -75 dBm より弱い: 電波の問題。ルーターに近づける
  - `tls error` が出ている / `maxblk` が 40000 を下回る: TLS 接続の失敗かメモリ不足
  - `rssi` も `heap` も問題ないのに失敗する: ルーターの DNS や Discord 側のレート制限 (HTTP 429) を疑う
- **何でも反応する**: ボタンで感度の段階を下げる (例: 3 → 2)。段階1 でも反応するなら `LOUD_DB_THRESHOLD` を上げる (例: -25 → -18)
- **チャイムに反応しない**: AtomU をインターホンに近づける / ボタンで感度の段階を上げる
- **LED が赤のまま**: Wi-Fi が切れている。15 秒ごとに再接続を試すので、つながれば緑に戻る

## 機能2: MQTT 経由の WoL (メイン PC の起動)

外から MQTT ブローカー (EMQX Cloud Serverless) 経由で指示を受け、AtomU が同じ LAN のメイン PC (desktop-vv) に Wake-on-LAN のマジックパケットを送る。**デフォルトはオフ**で、`ENABLE_WOL_MQTT` を 1 にしたときだけ動く。仕様は [docs/specs/02-wol-via-mqtt.md](docs/specs/02-wol-via-mqtt.md)、ブローカーを選んだ理由は [ADR-004](docs/adr/004-emqx-cloud-serverless-for-wol.md)。

### 設定手順

1. `src/config.example.h` の「機能2」の節を `src/config.h` に足して、次を記入する (古い `config.h` のままでも、機能2 はオフとしてビルドできる)
   - `ENABLE_WOL_MQTT` を `1` にする
   - `MQTT_HOST` / `MQTT_USER` / `MQTT_PASSWORD` (AtomU 用のユーザー `atomu-device` のパスワード) / `MQTT_TOPIC_NAMESPACE`
   - `WOL_TARGET_MAC` (起動する PC の MAC アドレス)
   - `WOL_BROADCAST_IP` / `MQTT_CLIENT_ID` / `MQTT_PORT` / `WOL_PORT` は省略できる
2. パスワードと MAC アドレスは秘密情報として扱い、`config.h` にだけ書く (コミットしない)
3. ビルドして書き込む。シリアルモニタに `[ntp] synced: ...` → `[mqtt] connected` → `[mqtt] subscribed` と出れば、ブローカーにつながっている

時刻が合うまで (`[ntp] synced` が出るまで) は MQTT につながらない。AtomU はルート CA (DigiCert Global Root G2、2038-01-15 まで) でサーバ証明書を検証する。CA の入れ替えもファームウェアの書き込み直し (USB) になる。

### メイン PC 側の準備

- BIOS / UEFI で Wake-on-LAN を有効にする
- OS の NIC 設定でマジックパケットによるウェイクを有効にする (Windows ならデバイスマネージャー。高速スタートアップの影響にも注意)
- 有線 LAN でつなぐ (Wi-Fi の WoL は対応していないことが多い)
- MAC アドレスを調べて `WOL_TARGET_MAC` に書く

### 動作の目安

- 指示 (cmd) を受けて検証を通ると、マジックパケットを 255.255.255.255 とサブネットのブロードキャストアドレスへ 3 回ずつ (計 6 パケット、100ms 間隔) 送る。送ったあと、LED が紫で 0.5 秒光り、Discord に `WoLマジックパケットを送信しました（desktop-vv）` が届き、ブローカーに ack `sent` を返す
- 送れないときの ack: `invalid` (形が違う) / `expired` (120 秒より古い) / `duplicate` (同じ `id`) / `rate_limited` (前回の送信から 60 秒たっていない)
- シリアルのログタグ: `[ntp]` (時刻合わせ) / `[mqtt]` (接続・受信・ack) / `[wol]` (検証結果・送信)
- MQTT だけが切れても LED は変わらない (自動で再接続する。その間もインターホンの検知は続く)

### トラブルシューティング (機能2)

- **`[mqtt] connection refused`**: ユーザー名・パスワードが違う。`MQTT_USER` / `MQTT_PASSWORD` を確認する
- **`[mqtt] transport error: tls_err=...` が続く**: 時刻が合っていない、ルート CA が合っていない、ホストが違う、ネットワークが 8883 を通さない、のどれか。`[ntp] synced` が出ているかを先に見る
- **`[ntp] sync start` が繰り返し出る**: UDP 123 番が通っていない。間隔 (10 秒 → 最大 5 分) を延ばしながら再試行している
- **ack は `sent` なのに PC が起きない**: AtomU は PC が起動したかを確かめない。PC 側の WoL 設定と MAC アドレス、有線 LAN を確認する
