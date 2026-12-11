# AtomU インターホン通知 (機能1)

AtomU の内蔵マイクでインターホンのチャイムを検知し、Discord に通知するファームウェアです。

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

ほかの項目 (感度通知の `NOTIFY_SENS_CHANGE` / `SENS_NOTIFY_DELAY_MS` など) は省略してもデフォルト値で動く。説明は `config.example.h` を参照。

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
- LED 表示: 青 = 起動中 (Wi-Fi 接続中) / 緑 = 監視中 / オレンジ = 通知を送信中 / 赤 = Wi-Fi 切断 / 白の点滅 = 感度の段階 (点滅の回数が段階)

## トラブルシューティング

- **起動テスト通知が来ない**: Webhook URL と Wi-Fi 設定を確認。シリアルモニタに `[discord] POST -> 204` が出ていれば送信成功
- **`[discord] POST -> -1 (connection refused)` などで通知が届かない**: 送信に失敗すると Wi-Fi を再接続して 5 秒おきに最大 3 回送り直す (`NOTIFY_MAX_RETRIES` / `NOTIFY_RETRY_INTERVAL_MS` で変更可)。失敗時のログの `tls error` 行と `wifi=... rssi=... heap=... maxblk=...` 行を見て切り分ける
  - `wifi=` が `CONNECTED` 以外、または `rssi` が -75 dBm より弱い: 電波の問題。ルーターに近づける
  - `tls error` が出ている / `maxblk` が 40000 を下回る: TLS 接続の失敗かメモリ不足
  - `rssi` も `heap` も問題ないのに失敗する: ルーターの DNS や Discord 側のレート制限 (HTTP 429) を疑う
- **何でも反応する**: ボタンで感度の段階を下げる (例: 3 → 2)。段階1 でも反応するなら `LOUD_DB_THRESHOLD` を上げる (例: -25 → -18)
- **チャイムに反応しない**: AtomU をインターホンに近づける / ボタンで感度の段階を上げる
- **LED が赤のまま**: Wi-Fi が切れている。15 秒ごとに再接続を試すので、つながれば緑に戻る

## 次のステップ (機能2)

同じ AtomU に WoL のマジックパケット送信を追加予定。
Muse からの指示は MQTT ブローカー経由で受け取る設計。
