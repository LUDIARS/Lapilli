// Domain: service-connection
// TLS の設定と、相手の証明書の確かめ (内部)。
#pragma once

#include "lapilli/service/setup.hpp"

#include <boost/asio/ssl/context.hpp>

#include <chrono>
#include <memory>
#include <optional>
#include <string>

namespace lapilli::service::detail {

enum class Side : std::uint8_t { client, server };

/** 認めた相手。 */
struct Peer {
    std::string service;
    PeerCertificate certificate;
    std::chrono::sys_seconds expires_at{};  // 証明書の期限
};

/** 作った接続がすべて閉じるまで、動かさずに持つ (コールバックが this を指す)。 */
class TlsContext {
public:
    /** 失敗なら空で、error に理由。 */
    static std::unique_ptr<TlsContext> create(Side side, const Identity& identity, PeerCheck check, SetupError& error);
    TlsContext(const TlsContext&) = delete;
    TlsContext& operator=(const TlsContext&) = delete;

    [[nodiscard]] boost::asio::ssl::context& native() { return context_; }
    /** handshake を終えた接続の相手。認めなければ空。 */
    [[nodiscard]] std::optional<Peer> peer(const ssl_st* ssl) const noexcept;
    /** 認めたときの証明書を、今の基準でもう一度見る。 */
    [[nodiscard]] bool still_accepted(const Peer& peer) const noexcept;

private:
    TlsContext(Side side, PeerCheck check);
    [[nodiscard]] std::optional<Peer> judge(const ssl_st* ssl, x509_st* certificate) const;
    static int verify(x509_store_ctx_st* store, void* self) noexcept;

    boost::asio::ssl::context context_;
    PeerCheck check_;
};

} // namespace lapilli::service::detail
