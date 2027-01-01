# feature: encrypted-config — JSON 暗号化プリミティブ

`@ludiars/encrypted-config` が公開する低レベルの暗号化 / 復号ユーティリティ。
store 機能の土台だが、単体でも任意の JSON 値の暗号化に使える。

正本ソース: `packages/encrypted-config/src/crypto.ts`

---

## 目的 / ユーザーストーリー

- 任意の JSON シリアライズ可能な値を、master secret 1 つで暗号化 / 復号したい。
- 改竄や鍵不一致を確実に検出したい (黙って壊れた値を返さない)。
- 受け取った未知の値が「暗号化 blob か否か」を型ガードで判定したい。

## 振る舞い (入力 → 処理 → 出力)

- **`encryptJson(value, masterSecret)`**
  - `value` を `JSON.stringify` → ランダム salt(16B)/iv(12B) を生成
  - `scrypt(masterSecret, salt, 32)` で AES-256 鍵を導出
  - AES-256-GCM で暗号化、認証タグを取得
  - → `EncryptedBlob` (`v/salt/iv/tag/data`、各 base64) を返す
- **`decryptJson<T>(blob, masterSecret)`**
  - blob の salt から鍵を再導出 → タグを検証しつつ復号 → `JSON.parse`
  - → 元の値 (型引数 `T`) を返す
  - 鍵不一致 / 改竄 (タグ不一致) → **throw**
- **`isEncryptedBlob(x)`** — `x` が `v===1` かつ `salt`/`data` が string か判定する型ガード。

## 制約 / 既知の制限

- アルゴリズムは AES-256-GCM 固定、scrypt パラメータ (N 等) は Node 既定。
- blob は同じ入力でも salt/iv がランダムなため毎回異なる (決定的暗号化ではない)。
- 失敗は throw で表現する。呼び出し側 (store の `readConfig`) は try/catch で skip する。

## 関連

- blob 構造: [data/encrypted-config-store.md](../data/encrypted-config-store.md)
- 公開 API: [interface/encrypted-config.md](../interface/encrypted-config.md)

## Native の v1 blob 候補

`Lapilli::encrypted_config` は `LAPILLI_NATIVE_CRYPTO=ON` で利用できる。
`encrypt_json` と `decrypt_json` は値または `BlobError` を返す。
salt・IV・タグはそれぞれ 16・12・16 バイト。書き込みは標準 Base64、
読み込みは既存 Tirocinium C++ の Base64 表記を受理する。
旧 Node の直接呼び出しと異なり、未知の v は復号前に拒否する。
旧実装が受理し得た非標準長も拒否する。これは標準出力形式の変更を伴わない。
Lapilli の JSON 予算 (16 MiB、深さ 256、値とキーの個数) と、Base64 各欄の長さ上限を適用する。
JSON の出力サイズはエスケープ後のバイト数を領域確保の前に数える。
salt・IV・タグの Base64 表記は各256バイトまでとし、デコード前に判定する。
復号では認証後に先頭の UTF-8 BOM と生 NUL を拒否する。
エスケープ済み NUL は値として読み、重複キーは最後の値を採用する。
JSON の整数 `-0` は既存 Lapilli JSON の整数ゼロとして読み込む。

エラーは固定文言で、入力、平文、鍵の値を含まない。API 内で捕捉した
`std::bad_alloc` は `AllocationFailed` に変換する。持続的な確保失敗の試験範囲は、
暗号化、復号時の入れ子オブジェクトの拡張、重複キーの置換を行う合成入力での C++ の
通常の `operator new` に限る。OS や OpenSSL 内部の確保失敗、返却後の JSON の
操作・破棄はこの試験の対象外。
導出鍵と作業用の連続した平文バッファは破棄時に消去する。呼び出し元の入力や
返却した JSON、パーサーや一時数値表現の内部コピーの消去は保証しない。


相互運用試験は Tirocinium main
`21723e3d4442e18e9b1122346e7457b639f85880` の
`native/tests/fixtures/encrypted_config_node.json` を使う。
Node 22.18 以上の実行ファイルを CMake の `LAPILLI_NODE_FOR_INTEROP` に指定すると、
この checkout の旧 TypeScript 実装で C++ が作った合成 blob も検証する。
`encrypted_config_invalid_json.json` は Node の scrypt/AES-256-GCM で固定の試験文字列
`synthetic-invalid-json`、salt 16 バイト (すべて 1)、IV 12 バイト (すべて 2) を使い、
不完全な JSON `{` を認証付きで封入した試験専用データ。

独立consumerは `native/tests/consumer` を CMake のソースディレクトリに指定し、
`LAPILLI_NATIVE_NET=OFF` で構成する。暗号機能が ON の場合はビルドと CTest を実行する。
OFF の場合は構成時に暗号ターゲットが存在しないことを確認する。
Node との相互運用も検証する場合は、同じ CMake 構成で `LAPILLI_NODE_FOR_INTEROP` を指定する。
