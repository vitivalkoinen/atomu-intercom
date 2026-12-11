# ADR (Architecture Decision Record) 一覧

このリポジトリの重要な設計判断の記録です。書き方は [adr-authoring.md](adr-authoring.md)、雛形は [000-format.md](000-format.md) を参照してください。

| ID | タイトル | Status | 日付 |
|----|---------|--------|------|
| [ADR-001](001-use-platformio.md) | ビルド方式に PlatformIO を採用する | Accepted | 2026-11-26 |
| [ADR-002](002-huge-app-partition-no-ota.md) | パーティションに huge_app.csv を採用し OTA を対象外とする | Accepted | 2026-11-26 |
| [ADR-003](003-non-blocking-discord-retry.md) | Discord 送信を再接続とリトライによる非ブロッキング方式とし、Wi-Fi 省電力モードを無効化する | Superseded by ADR-005 | 2026-11-26 |
| [ADR-004](004-emqx-cloud-serverless-for-wol.md) | 機能2 (MQTT 経由の WoL) の中継に EMQX Cloud Serverless を採用し、TLS 検証と最小権限の認証で守る | Accepted | 2026-12-11 |
| [ADR-005](005-no-wifi-reconnect-on-http-status-failure.md) | Discord 送信の失敗のうち HTTP ステータスが返ったものでは Wi-Fi の再接続を促さない (ADR-003 の再接続の方針を置き換える) | Accepted | 2026-12-11 |
