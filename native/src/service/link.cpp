// Domain: service-connection
#include "link.hpp"

#include <algorithm>
#include <utility>

namespace lapilli::service {

namespace asio = boost::asio;
using boost::system::error_code;
using Kind = portus::ServiceFrameKind;

namespace {
constexpr std::size_t kMinFrameLength = 1024;
constexpr std::size_t kMaxFrameLength = std::size_t{16} * 1024 * 1024;
constexpr std::size_t kFrameOverhead = portus::kServiceFrameHeaderBytes;
/** timer の時刻が溢れない長さ。これより先の期限は、その時に見直す。 */
constexpr std::chrono::seconds kLongestWait = std::chrono::days(30);
} // namespace

bool valid(const ConnectionLimits& limits) {
    using std::chrono::milliseconds;
    constexpr milliseconds kLongest = std::chrono::hours(24);
    const auto in_range = [&](milliseconds value) { return value > milliseconds(0) && value <= kLongest; };
    return limits.max_frame_length >= kMinFrameLength && limits.max_frame_length <= kMaxFrameLength &&
           limits.max_buffered / 2 >= limits.max_frame_length + kFrameOverhead &&
           in_range(limits.handshake_timeout) && in_range(limits.ping_interval) && in_range(limits.pong_timeout);
}

namespace detail {

Link::Link(asio::ip::tcp::socket socket, TlsContext& tls, const ConnectionLimits& limits)
    : tls_(tls), stream_(std::move(socket), tls.native()), timer_(stream_.get_executor()), expiry_(stream_.get_executor()), limits_(limits),
      reader_(limits.max_frame_length) {
    error_code ignored;
    stream_.next_layer().set_option(asio::ip::tcp::no_delay(true), ignored);
}

void Link::handshake(Side side, std::function<void(const std::string&)> done) {
    timer_.expires_after(limits_.handshake_timeout);
    timer_.async_wait([self = shared_from_this()](const error_code& ec) {
        // 閉じると handshake の側が失敗で終わる
        if (!ec && !self->shaken_) self->close("handshake の待ち上限");
    });
    const auto type = side == Side::server ? asio::ssl::stream_base::server : asio::ssl::stream_base::client;
    stream_.async_handshake(type, [self = shared_from_this(), done = std::move(done)](const error_code& ec) {
        self->shaken_ = true;
        self->timer_.cancel();
        if (self->closed_) return done("handshake の間に閉じた");
        auto peer = ec ? std::nullopt : self->tls_.peer(self->stream_.native_handle());
        if (!peer) {
            self->close("handshake の失敗");
            return done(ec ? "handshake の失敗: " + ec.message() : "相手を認めない");
        }
        self->peer_ = std::move(*peer);
        done({});
    });
}

void Link::open(Events events) {
    events_ = std::make_shared<Events>(std::move(events));
    watch_expiry();
    watch();
    read();
}

void Link::watch_expiry() {
    // handshake の時に認めた証明書の期限を、張ったままの接続にも効かせる
    const auto left = peer_.expires_at - std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
    if (left <= std::chrono::seconds(0)) return close("相手の証明書の期限が切れた");
    expiry_.expires_after(std::min(left, kLongestWait));
    expiry_.async_wait([self = shared_from_this()](const error_code& ec) {
        if (!ec && !self->closed_) self->watch_expiry();
    });
}

void Link::recheck() {
    if (!closed_ && !tls_.still_accepted(peer_)) close("相手を認めなくなった");
}

void Link::read() {
    stream_.async_read_some(asio::buffer(chunk_), [self = shared_from_this()](const error_code& ec, std::size_t size) {
        if (self->closed_) return;
        if (ec) return self->close("接続が切れた: " + ec.message());
        self->reader_.append(std::string_view(self->chunk_.data(), size));
        while (!self->closed_) {
            auto frame = self->reader_.next();
            if (self->reader_.failed()) return self->close("フレームの違反");
            if (!frame) break;
            self->on_frame(std::move(*frame));
        }
        if (!self->closed_) self->read();
    });
}

void Link::on_frame(portus::ServiceFrame frame) {
    if (frame.kind == Kind::pong) {
        if (awaiting_pong_ && frame.request_id == ping_id_) {
            awaiting_pong_ = false;
            watch();
        }
        return;
    }
    if (!awaiting_pong_) watch();
    if (frame.kind == Kind::ping) {
        send(Kind::pong, frame.request_id, {});
        return;
    }
    // 呼び先が close しても、呼んでいる間は残す
    if (const auto events = events_) events->frame(std::move(frame));
}

void Link::watch() {
    timer_.expires_after(limits_.ping_interval);
    timer_.async_wait([self = shared_from_this()](const error_code& ec) {
        if (!ec && !self->closed_ && !self->awaiting_pong_) self->ping();
    });
}

void Link::ping() {
    awaiting_pong_ = true;
    send(Kind::ping, ++ping_id_, {});
    if (closed_) return;
    timer_.expires_after(limits_.pong_timeout);
    timer_.async_wait([self = shared_from_this(), id = ping_id_](const error_code& ec) {
        if (!ec && !self->closed_ && self->awaiting_pong_ && self->ping_id_ == id) self->close("pong が返らない");
    });
}

bool Link::send(Kind kind, std::uint32_t request_id, std::string_view body) {
    if (closed_) return false;
    if (body.size() > limits_.max_frame_length - portus::kServiceFrameMinLength) return false;
    auto bytes = portus::encode_service_frame(kind, request_id, body);
    if (!bytes) return false;
    if (bytes->size() > limits_.max_buffered - buffered_) {
        close("相手が読まない");
        return false;
    }
    buffered_ += bytes->size();
    outgoing_.push_back(std::move(*bytes));
    if (outgoing_.size() == 1) write();
    return true;
}

void Link::write() {
    asio::async_write(stream_, asio::buffer(outgoing_.front()), [self = shared_from_this()](const error_code& ec, std::size_t) {
        if (self->closed_) return;
        if (ec) return self->close("接続が切れた: " + ec.message());
        self->buffered_ -= self->outgoing_.front().size();
        self->outgoing_.pop_front();
        if (!self->outgoing_.empty()) return self->write();
        if (const auto events = self->events_; events && events->drained) events->drained();
    });
}

void Link::close(const std::string& reason) {
    if (std::exchange(closed_, true)) return;
    // 持ち主が closed の中で最後の参照を放しても、ここを抜けるまでは残す
    const auto self = shared_from_this();
    timer_.cancel();
    expiry_.cancel();
    error_code ignored;
    stream_.next_layer().close(ignored);
    // 持ち主と互いに参照したまま残らないように、先に放す
    if (const auto events = std::exchange(events_, nullptr)) events->closed(reason);
}

} // namespace detail

} // namespace lapilli::service
