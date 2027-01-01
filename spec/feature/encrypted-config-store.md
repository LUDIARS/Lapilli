# feature: encrypted-config — ローカル暗号化 config ストア

`@ludiars/encrypted-config` パッケージの中核機能。サービスの設定値を、非シークレットは
平文・シークレットは AES-256-GCM で暗号化して、リポジトリ直下の 1 つの JSON ファイルに
保存・読み出しする。

正本ソース: `packages/encrypted-config/src/store.ts`

---

## 目的 / ユーザーストーリー

- LUDIARS の各サービス (Canalis / Tirocinium 等) が、API キーや Bot トークンといった
  シークレットを **専用の secret manager 無しで** ローカルに安全に保持したい。
- 非シークレット (port / host / backend) は平文で見えてよく、シークレットだけ暗号化したい。
- 鍵を別途配らずとも、env で master key を渡す or マシン束縛のフォールバックで運用したい。

## 振る舞い (入力 → 処理 → 出力)

consumer は `StoreOptions` (どのキーがシークletか、env 変数名、ファイル名等) を用意して
各関数に渡す。

- **書き込み** `setConfig(key, value, opts, env?)`
  - `key` が `opts.secretKeys` に含まれる → `encryptJson` して `secrets[key]` に保存、
    `plain[key]` を削除。
  - 含まれない → `plain[key]` に平文保存、`secrets[key]` を削除。
- **読み出し (全件)** `readConfig(opts, env?)`
  - ファイル未存在 → `null`。
  - 存在 → `plain` をそのまま、`secrets` を復号して 1 つの平文 map に統合して返す。
  - 復号失敗キー (master 鍵変更 / 改竄) は skip され結果に含まれない。
- **必須設定の読み出し** `readConfigStrict(opts, env?)`
  - ファイル未存在、JSON/構造/値型の不正、暗号 blob 不正、復号失敗を
    `ConfigStoreError` として throw する。
  - 同じキーが `plain` / `secrets` の両方にある場合も不正として throw する。
  - 起動を成立させる設定にはこちらを使用し、部分的な値だけでの起動を防ぐ。
- **削除** `deleteConfig(key, opts, env?)` — `plain` / `secrets` 双方から該当キーを除去。
- **低レベル** `readConfigFile` / `writeConfigFile` は復号せず生の `ConfigFile` 構造を扱う。

## 制約 / 既知の制限

- 値は文字列前提 (`ResolvedConfig = Record<string, string>`)。複雑な構造は consumer が
  serialize する。
- master secret を失う / 変えると既存シークレットは復元不能 (silently skip)。
- `readConfig` の silently skip は既存 consumer との後方互換である。必須設定を扱う
  consumer は `readConfigStrict` を選び、原因を明示して停止する。
- ファイルロックは無い。並行プロセスからの同時書き込みは consumer 側で避ける。
- マシン束縛フォールバック (`prefix:hostname:user`) はマシン移行で鍵が変わる点に注意。

## 関連

- データスキーマ: [data/encrypted-config-store.md](../data/encrypted-config-store.md)
- 暗号プリミティブ: [feature/encrypted-config-crypto.md](./encrypted-config-crypto.md)
- 公開 API: [interface/encrypted-config.md](../interface/encrypted-config.md)

## Native 読み取り統合

`Lapilli::encrypted_config` の `read_config_strict(path, master_secret)` と
`parse_config_strict(document, master_secret)` は、全設定の文字列マップか固定エラーを
返す。前者は呼び出し元が指定した信頼済みのローカル通常ファイルを読む。パスと鍵の
解決は呼び出し元が担当する。起動時の取得には strict 契約を用い、欠損、破損、型不正、
区分間の同名キー、未対応形式、復号不能をエラーにする。エラーには設定キー、値、
ファイルパス、鍵、下位例外を含めない。戻り値のキー順は C++ のマップ順。
新しいAPIは読み取り専用。従来の TypeScript API と永続形式は引き続き利用できる。

受理する暗号形式は標準 v1。デコード後の salt/IV/tag は 16/12/16 バイトで、
未知版と非標準長を拒否する。Base64 表記の読み取りは既存 native blob API と同一。
JSON 文書全体には 32 MiB の入力上限と共通 JSON の深さ・要素数上限を適用する。
各 blob の上限は変更しない。Node 互換の正常系は旧 `encryptJson` 由来の合成 fixture
`native/tests/fixtures/encrypted_config_read_node.json` で再現する。
