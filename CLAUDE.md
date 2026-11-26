# CLAUDE.md

このリポジトリで作業する Claude Code が毎回守る開発方針です。
仕様は [SPEC.md](SPEC.md)、機能別の詳細は [docs/specs/](docs/specs/) を参照してください。

## プロジェクト概要

M5Stack AtomU (ESP32-PICO-D4 / 4MB Flash) 向けのファームウェアです。PlatformIO + Arduino フレームワークで書いています。

- 機能1 (実装済み): 内蔵マイクでインターホンのチャイムを検知して Discord Webhook に通知する
- 機能2 (未実装・構想段階): MQTT 経由で指示を受けて WoL マジックパケットを送り、メイン PC を起動する

## 構成

```
.
├── CLAUDE.md             # この開発方針
├── SPEC.md               # 仕様の全体像 (機能一覧と docs/specs/ への入口)
├── README.md             # 利用者向けセットアップ手順
├── platformio.ini        # ビルド設定 (env: m5stack-atom)
├── docs/adr/             # アーキテクチャ決定記録 (ADR)
├── docs/specs/           # 機能別の仕様
│   ├── 01-intercom-discord-notify.md
│   └── 02-wol-via-mqtt.md
└── src/
    ├── main.cpp          # ファームウェア本体 (今は全部このファイル)
    ├── config.example.h  # 設定のひな形 (コミットする)
    └── config.h          # 実際の設定 (gitignore 対象。コミットしない)
```

- `platformio.ini` の内容: `platform = espressif32 @ ^8.0.0`、`board = m5stack-atom`、`framework = arduino`、`monitor_speed = 115200`、`board_build.partitions = huge_app.csv`
- 依存ライブラリ (`lib_deps`): `m5stack/M5Unified @ ^0.3.0` (マイク)、`fastled/FastLED @ ^3.10.10` (LED、SK6812 / GPIO27)
- ビルド生成物 `.pio/` と PlatformIO 用の `.venv/` は gitignore 対象です

## ビルドと書き込み

PlatformIO Core はリポジトリ直下の `.venv/` に入っています。PATH 上に `pio` はないので、必ず `.venv/bin/pio` で呼んでください。

```sh
.venv/bin/pio run                 # ビルド
.venv/bin/pio run -t upload       # AtomU を USB 接続して書き込み
.venv/bin/pio device monitor      # シリアルモニタ (115200 bps)
```

- `.venv/` がない環境では README の手順で uv を使って作ります (`uv venv .venv && uv pip install --python .venv/bin/python platformio`)
- `src/config.h` がないとビルドできません。ないときは `cp src/config.example.h src/config.h` で作ります。ダミー値のままでもビルドは通ります
- コードを変えたら、コミットする前に必ず `.venv/bin/pio run` でビルドが通ることを確かめます。書き込みと実機での確認は実機がつながっているときだけ行い、やっていない場合はそのことを報告します
- ビルドの最後に出る RAM / Flash の使用率も確認して、大きく増えたら報告します (2026-11-26 時点で RAM 17.3% / Flash 39.9%、3MB 中 約1.25MB)

## Python 環境 (uv)

- Python を使うときは必ず [uv](https://docs.astral.sh/uv/) を使います。仮想環境の作成は `uv venv`、パッケージの追加・更新は `uv pip install --python .venv/bin/python <pkg>` で行います
- `python3 -m venv` や `pip install` (`.venv/bin/pip` を含む) を直接使う手順は書かず、実行もしません
- PlatformIO 用の `.venv/` も uv で作って管理します。PlatformIO 自体の呼び出しは今までどおり `.venv/bin/pio` です

## パーティション (huge_app.csv) と OTA の制約

- `board_build.partitions = huge_app.csv` にしています。アプリ領域は 3MB が1つだけで、OTA 用の予備スロットはありません
- 理由: デフォルトの 4MB 用パーティション (OTA 用に 1.25MB × 2) では Flash 使用率が 95.7% になり、Wi-Fi / TLS / M5Unified / FastLED を入れるともう余裕がありませんでした。このファームウェアは OTA もファイルシステム (SPIFFS / LittleFS) も使わないので、huge_app.csv に変えて 39.9% まで下げています
- 制約: **OTA (ArduinoOTA / HTTP Update など) は使えません。** 書き込みはいつも USB 経由です。OTA 前提の機能やライブラリを提案・実装しないでください
- 制約: SPIFFS / LittleFS 用の領域もほぼないので、設定や状態をファイルシステムに保存する設計にはしません (少しの値なら NVS / Preferences を検討します)
- 今後 OTA が必要になったら `min_spiffs.csv` (OTA 用 1.9MB × 2) に変えられます。ただしアプリが 1.9MB に収まるか確かめる必要があり、利用者の了承なしに変えてはいけません

## 設定ファイル (config.h / config.example.h)

- `src/config.h` には Wi-Fi の SSID・パスワードと Discord Webhook URL などの秘密情報が入るので、gitignore 対象です (`.gitignore` の `config.h`)。**絶対にコミットせず、中身をログ・コミットメッセージ・PR・外部サービスに出さないでください**
- `src/config.example.h` がひな形です。設定項目を足したり変えたりしたら、必ず `config.example.h` にダミー値と日本語の説明コメントを足し、README の設定手順と該当する `docs/specs/` も直します
- 利用者の手元の `config.h` には新しい項目が入っていないので、項目を増やしたときはそのことと移行手順を報告で伝えます。デフォルト値で済む項目なら `#ifndef` でデフォルト値を用意して、古い `config.h` でもビルドが通るようにするのが望ましいです
- `git add -A` や `git add .` を使う前に `git status` で `config.h` が対象に入っていないことを確かめます。基本はファイルを指定して add します

## コーディング方針

- 既存のスタイルに合わせます: 2スペースインデント、ファイル内だけで使う関数は `static`、グローバル変数は `g_` プレフィックス、設定値は `config.h` の `#define`
- シリアルログには `[wifi]` `[mic]` `[discord]` `[detect]` のようにタグを付けます。新しい機能にも同じ形のタグを付けます (例: `[mqtt]` `[wol]`)
- コメントと利用者向けの文字列は日本語で書きます
- マイクの監視ループを長く止めないようにします。ネットワーク処理を足すときは、ブロックする時間に気をつけます
- 検知パラメータ・LED の色・通知の文言などの仕様を変えたら、`docs/specs/` の該当ファイルと README も同じコミットで直します。仕様とコードがずれないようにします

## ドキュメント

- `SPEC.md`: 機能一覧と全体の構成。機能を足したら表と参照リンクを更新します
- `docs/specs/NN-<name>.md`: 機能ごとの仕様。番号は機能番号に合わせます。未実装のものはファイルの頭に状態 (未実装 / 構想段階) を書きます
- `README.md`: 利用者向けのセットアップ・調整・トラブルシューティング

## アーキテクチャ決定（ADR）

- ビルド方式・パーティション・通信方式など、重要な設計判断をしたときは `docs/adr/` に ADR を作成し、一覧 [docs/adr/README.md](docs/adr/README.md) に追記します
- 書き方は [docs/adr/adr-authoring.md](docs/adr/adr-authoring.md)、雛形は [docs/adr/000-format.md](docs/adr/000-format.md) に従います

## コミットと push

- 利用者に頼まれたときだけコミット・push します。勝手に push しません
- これまでは `main` に直接コミットして `origin` (GitHub: vitivalkoinen/atomu-intercom) に push してきました。指示がなければこのやり方を続けます。force push と履歴の書き換えはしません
- コミットメッセージは英語で書きます。1行目は命令形の短い要約 (例: `Use huge_app partition table to enlarge app area`)、空行を挟んで、本文に変更の理由と内容を書きます
- コミットメッセージの最後に次の行を付けます:
  ```
  Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>
  ```
- 1コミットには1つの意図だけを入れます。コードの変更とそれに伴う仕様書・README の更新は同じコミットに入れます
- コミットの前に: ビルドが通ること、`config.h` や `.pio/`・`.venv/` が入っていないこと、秘密情報が差分にないことを確かめます
