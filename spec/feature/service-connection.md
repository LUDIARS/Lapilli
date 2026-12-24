# feature: service-connection — サービス間の接続 (Boost 側)

AIFormat の [`protocol/service-transport.md`](https://github.com/LUDIARS/AIFormat/blob/main/protocol/service-transport.md) を、Boost.Asio と OpenSSL の上で運ぶ部品。
正本の仕様は AIFormat にある。ここには、Lapilli が持つ範囲と、仕様が実装に任せている点の決め方だけを書く。

## 範囲

ターゲットは `Lapilli::service` (namespace `lapilli::service`)。`LAPILLI_NATIVE_SERVICE=ON` のときだけビルドする。既定では切ってあるので、今 Lapilli を使っているリポの取得物もビルドも変わらない。

| ヘッダ | 中身 |
|---|---|
| `lapilli/service/server.hpp` | `Server`。要求の受付、判定の順、応答、`pending` の続きの push |
| `lapilli/service/client.hpp` | `Client`。1 つの相手への張ったままの接続と、応答と push の対応付け |
| `lapilli/service/chain_service.hpp` | `ChainService`。呼ばれた側のチェーン。規定時間での `pending`、push、`ReadChain`、`CancelChain`、保存 |
| `lapilli/service/chain_client.hpp` | `ChainClient`。呼ぶ側のチェーン。切断の後の `ReadChain`、出し直し、取消 |
| `lapilli/service/setup.hpp` | 自分の証明書と鍵、相手の確かめ方 (`PeerCheck`)、始められない理由 |
| `lapilli/service/limits.hpp` | 接続 1 本の上限と時間 |

- フレームの分割と組み立て、CBOR、チェーンのメッセージは **Portus の核** (`portus/service_frame.hpp`、`portus/cbor.hpp`) を使う。同じ決まりを二つ持たないため、ここへ写さない。版は `native/cmake/LapilliPortus.cmake` で固定する。
- 既に `portus::portus` を持つ利用側では、それを使う。
- チェーンの木・受付台帳・確かめ直しの決まりは Portus の `ChainHost` と `ChainCall` が持つ。`ChainService` と `ChainClient` は、それに時計・排他・送り出し・保存の順だけを足し、`Reply` と `Events` の上に載せる。
- Portus の接続 (Boost を使わないリポ) は、Portus が持つ。

## 相手と資格の確かめ方は、外から渡す

鍵の種類・登録・配り方と、`serviceAuth` の中身は、AIFormat の「未確定」にある。決まるまで、ここは差し込み口だけを持つ。

| 差し込み口 | いつ呼ぶか | 渡すもの | 断り方 |
|---|---|---|---|
| `PeerCheck` | handshake の間、`recheck_peers` / `recheck_peer` | 証明書の DER、公開鍵の DER とその SHA-256 | 空を返す・例外 → handshake が失敗する、張った接続なら切れる |
| `Verifier` | 要求ごと | 操作、版、接続の相手と鍵の指紋、`serviceAuth`、`subjectAuth` | 空を返す・例外 → 契約の `unauthenticated` |

どちらも空では始められない。次の点は差し込み口に任せず、接続部が必ず確かめる。

- TLS 1.3 だけ、専用の ALPN、両端の証明書、証明書の有効期間、再開と early data を使わないこと
- 張ったままの接続も、認めた証明書の期限が来たら切ること
- `Verifier` が返したサービスが接続の相手と同じこと、`subjectAuth` の有無と利用者の有無が合うこと

試験の鍵は、試験の中でその場で作り、残さない。

## 仕様が任せている点

- **上限の既定**: フレームの `length` は 1 MiB (1 KiB〜16 MiB)、送信待ちは 8 MiB。どちらも超えたら接続を切る。
- **時間の既定**: handshake 5 秒、`ping` は最後に揃ったフレームから 30 秒、`pong` の待ちは 10 秒。
- **接続の数**: 済んだ接続は 64。handshake の途中は、相手が誰か分かる前なので別に 32 まで数える。途中のまま止まった相手が、認めた相手の席を埋めない。
- **1 接続の要求の数**: 未応答は 16、続きを送っているものは 1024。超えたら契約の `busy` (`retryable`) を返す。
- **答えない要求**: 接続部は時間で打ち切らない。`Reply` が使われずに無くなったら `unavailable` を返す。規定時間で `pending` を返すのは、ハンドラの側で決める。
- **push は取り出す形**: 送るものができたら `wake` で知らせ、接続部が送信待ちに余裕のあるときに `PushSource` から取り出す。相手が読むのを待つ間の変化は、取り出すまで溜めずに済むので、古い行を捨てて最新だけを送れる。
- **`requestId`**: client は一つの接続の中で使い回さない。使い切ったら接続を張り直す。
- **失敗の知らせ方**: client は、送っていない (`not_sent`)、送ったが応答が無い (`no_answer`)、`pending` の後に切れた (`interrupted`) を分ける。要求を自分では出し直さない。
- **Windows の待ち受け**: `SO_REUSEADDR` は使用中の port の横取りを許すので使わない。

## 受け入れ条件

- S-1 仕様の「受け入れケース」のうち、TLS・ALPN・early data・フレームの違反・`TRANSPORT_MALFORMED`・判定の順・要求ごとの検証・`requestId` の重なり・push の向きと打ち切り・`ping` のものを満たす (`tests/service/tls_test.cpp`、`server_test.cpp`、`client_test.cpp`)
- S-2 切断、応答の遅れ、待っていない push、契約に合わない応答で、`Events` の終わりがちょうど一度だけ届く
- S-3 任意のバイト列を送る相手がいても、落ちず、壊れたフレームを返さず、ほかの接続を巻き込まない (`fuzz/service/`)
- S-5 チェーンの受け側と呼ぶ側をつないで、規定時間・push・切断の後の読み直し・競合・取消・分割・失効・保存と復元・期限が仕様どおりに進む (`tests/service/chain_test.cpp`)
- S-4 資格情報、`params`、ハンドラの例外の文を記録に出さない

コーパスは CTest の `fuzz_corpus_service_*` が、どの環境でも全件流す。libFuzzer で回すときは clang で `-DLAPILLI_NATIVE_SERVICE=ON -DLAPILLI_NATIVE_FUZZERS=ON "-DCMAKE_CXX_FLAGS=-fsanitize=fuzzer-no-link,address,undefined"` を付け、`lapilli_fuzz_service_server` などを実行する。
