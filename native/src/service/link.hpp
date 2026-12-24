// Domain: service-connection
// TLS の接続 1 本の上のフレームの読み書き (内部。server と client が共に使う)。
//   - ping / pong はここで済ませ、要求・応答・エラー・push だけを渡す
//   - フレームの違反・切断・pong の無応答・溜まりすぎ・相手の証明書の期限切れでは閉じ、closed を一度だけ呼ぶ
// Thread-safety: io-thread-only (io_context を回す 1 本の糸)。コールバックもその糸で呼ぶ。コールバックの中から send / close を呼んでよい。
#pragma once

#include "lapilli/service/limits.hpp"
#include "tls_context.hpp"

#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/steady_timer.hpp>
#include <portus/service_frame.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace lapilli::service::detail {

class Link : public std::enable_shared_from_this<Link> {
public:
    struct Events {
        std::function<void(portus::ServiceFrame&&)> frame;
        /** 送信待ちが空になった。 */
        std::function<void()> drained;
        std::function<void(const std::string& reason)> closed;
    };

    /** tls は接続が閉じるまで残す。 */
    Link(boost::asio::ip::tcp::socket socket, TlsContext& tls, const ConnectionLimits& limits);

    /** 済んだら done を一度だけ呼ぶ。失敗 (待ち上限を含む) なら reason に理由が入り、接続は閉じている。 */
    void handshake(Side side, std::function<void(const std::string& reason)> done);
    /** handshake の後に一度だけ。 */
    void open(Events events);
    /** フレームを積む。上限を超える body は送らず false。 */
    bool send(portus::ServiceFrameKind kind, std::uint32_t request_id, std::string_view body);
    void close(const std::string& reason);
    /** 相手を今の基準でもう一度見て、認めなければ閉じる。 */
    void recheck();

    [[nodiscard]] bool closed() const { return closed_; }
    [[nodiscard]] std::size_t buffered() const { return buffered_; }
    /** handshake の後の相手。 */
    [[nodiscard]] const Peer& peer() const { return peer_; }

private:
    void read();
    void on_frame(portus::ServiceFrame frame);
    void write();
    void watch();
    void ping();
    void watch_expiry();

    TlsContext& tls_;
    boost::asio::ssl::stream<boost::asio::ip::tcp::socket> stream_;
    boost::asio::steady_timer timer_;   // handshake の待ち、その後は生存の確認
    boost::asio::steady_timer expiry_;  // 相手の証明書の期限
    ConnectionLimits limits_;
    portus::ServiceFrameReader reader_;
    std::array<char, std::size_t{16} * 1024> chunk_{};
    std::deque<std::string> outgoing_;
    std::size_t buffered_ = 0;
    std::shared_ptr<Events> events_;
    Peer peer_;
    std::uint32_t ping_id_ = 0;
    bool shaken_ = false;  // handshake が終わった
    bool awaiting_pong_ = false;
    bool closed_ = false;
};

} // namespace lapilli::service::detail
