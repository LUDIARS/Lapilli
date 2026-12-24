// Domain: service-connection
// サービス間の接続の両端が使う、身元と相手の確かめ方 (AIFormat protocol/service-transport.md「経路の保護」)。
//   - TLS 1.3 だけ・相互認証・専用の ALPN・early data と再開なし。この 4 つを変える口は無い
//   - 相手をどの鍵で認めるかは未決定なので、PeerCheck として外から渡す。空の PeerCheck では接続を作れない
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace lapilli::service {

/** 自分の証明書と秘密鍵 (PEM)。秘匿値。値はログにも失敗の理由にも出さない。 */
struct Identity {
    std::string certificate_pem{};
    std::string private_key_pem{};
};

/** 相手が TLS で示した証明書。秘密鍵を持つことは TLS が、有効期間の内であることは接続部が確かめてある。 */
struct PeerCertificate {
    std::string der{};
    std::string public_key_der{};     // SubjectPublicKeyInfo
    std::string public_key_sha256{};  // 上の SHA-256 (小文字の hex)
};

/**
 * 相手を認めるならサービスの code、認めないなら空を返す。例外は「認めない」と扱う。
 * handshake の間と recheck_peers の間に、接続部の I/O の糸で、一つの接続に何度か呼ばれる。待つ処理をしない
 * (照会が要る方式では、結果を手元に持っておいてここでは見るだけにする)。
 */
using PeerCheck = std::function<std::optional<std::string>(const PeerCertificate& certificate)>;

/** 始められなかった理由。 */
enum class SetupError : std::uint8_t {
    none,
    peer_check,    // PeerCheck が空
    certificate,   // 証明書を読めない
    private_key,   // 秘密鍵を読めない
    key_mismatch,  // 証明書と秘密鍵が対でない
    tls,           // OpenSSL が設定を受け付けない
    limits,        // 上限や時間が範囲の外
    operations,    // 操作の番号かハンドラが無い、重なっている
    verifier,      // 資格の検証器が無い
    address,       // 待ち受ける IP か、宛先の形が違う
    listen,        // 待ち受けられない (port の重なりなど)
};
std::string_view to_string(SetupError error);

/** 証明書 (PEM) の公開鍵の SHA-256 (小文字の hex)。読めなければ空。鍵の登録に使う。 */
std::optional<std::string> public_key_sha256(const std::string& certificate_pem);

} // namespace lapilli::service
