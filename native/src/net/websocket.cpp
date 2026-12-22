#include "lapilli/http/websocket.hpp"

#include "websocket_channel.hpp"

#include <boost/asio/buffer.hpp>
#include <boost/asio/post.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace lapilli::http {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace bhttp = beast::http;
namespace websocket = beast::websocket;

namespace {

/** A close frame carries at most 123 bytes of reason. */
constexpr std::size_t kMaxReasonBytes = 123;

/** `reason` cut to what a close frame can carry, never inside a UTF-8 sequence. */
std::string frame_reason(std::string reason) {
    if (reason.size() <= kMaxReasonBytes) return reason;
    std::size_t keep = kMaxReasonBytes;
    while (keep > 0 && (static_cast<unsigned char>(reason[keep]) & 0xC0u) == 0x80u) --keep;
    reason.resize(keep);
    return reason;
}

/** Close codes an endpoint may send; anything else becomes a normal close. */
websocket::close_code frame_code(int code) {
    if (code < 1000 || code > 4999) return websocket::close_code::normal;
    return static_cast<websocket::close_code>(static_cast<std::uint16_t>(code));
}

} // namespace

// One connection. The members below `strand only` are touched on the connection's strand alone;
// send / close / abort only read the atomics and post to that strand.
struct WebSocket::Channel : std::enable_shared_from_this<WebSocket::Channel> {
    Channel(asio::any_io_executor strand, std::shared_ptr<asio::io_context> io, WebSocketOptions options, WebSocketEvents events)
        : io_(std::move(io)), strand_(std::move(strand)), options_(std::move(options)), events_(std::move(events)) {}
    Channel(const Channel&) = delete;
    Channel& operator=(const Channel&) = delete;
    ~Channel() {
        if (released_) released_();
    }

    [[nodiscard]] bool ended() const { return ended_.load(); }

    // --- any thread ---

    bool send(std::string text) {
        if (ended_.load() || refusing_.load()) return false;
        if (!reserve(text.size())) {
            // The peer is not reading: drop it rather than keep what it will not take.
            abort();
            return false;
        }
        asio::post(strand_, [self = shared_from_this(), text = std::move(text)]() mutable { self->queue(std::move(text)); });
        return true;
    }

    void close(int code, std::string reason) {
        if (ended_.load() || refusing_.exchange(true)) return;
        asio::post(strand_, [self = shared_from_this(), code, reason = std::move(reason)]() mutable {
            if (self->ended_.load() || self->closing_) return;
            self->closing_ = true;
            self->reason_ = websocket::close_reason(frame_code(code), frame_reason(std::move(reason)));
            self->pump();
        });
    }

    void abort() {
        if (ended_.load()) return;
        refusing_.store(true);
        asio::post(strand_, [self = shared_from_this()] { self->drop_socket(); });
    }

    // --- strand only ---

    void open(beast::tcp_stream&& stream, server_detail::UpgradeRequest&& request, std::function<void()> released) {
        released_ = std::move(released);
        request_ = std::move(request);
        ws_.emplace(std::move(stream));
        if (aborted_) {
            drop_socket();
            finish();
            return;
        }
        const auto& limits = options_.limits;
        beast::get_lowest_layer(*ws_).expires_never();
        websocket::stream_base::timeout timeouts{};
        timeouts.handshake_timeout = limits.handshake_timeout.count() > 0 ? limits.handshake_timeout : websocket::stream_base::none();
        timeouts.idle_timeout = limits.idle_timeout.count() > 0 ? limits.idle_timeout : websocket::stream_base::none();
        timeouts.keep_alive_pings = false;
        ws_->set_option(timeouts);
        if (options_.subprotocol) {
            ws_->set_option(websocket::stream_base::decorator([protocol = *options_.subprotocol](websocket::response_type& response) {
                response.set(bhttp::field::sec_websocket_protocol, protocol);
            }));
        }
        ws_->read_message_max(limits.max_message_bytes);
        ws_->text(true);
        ws_->async_accept(request_, [self = shared_from_this()](beast::error_code error) { self->on_accept(error); });
    }

    /** The connection never arrived, or is to end now without a close frame. */
    void drop() {
        drop_socket();
        if (!ws_) finish(); // nothing is pending that would report the end
    }

private:
    /** Counts `bytes` against max_queued_bytes; false when they do not fit. */
    bool reserve(std::size_t bytes) {
        const std::size_t limit = options_.limits.max_queued_bytes;
        std::size_t current = queued_bytes_.load();
        do {
            if (current > limit || bytes > limit - current) return false;
        } while (!queued_bytes_.compare_exchange_weak(current, current + bytes));
        return true;
    }

    void queue(std::string text) {
        // After the close frame nothing more can be written.
        if (ended_.load() || aborted_ || close_started_) {
            queued_bytes_.fetch_sub(text.size());
            return;
        }
        queue_.push_back(std::move(text));
        pump();
    }

    /** Starts the next write, or the close once everything queued was written. */
    void pump() {
        if (!open_ || writing_ || ended_.load()) return;
        if (!queue_.empty()) {
            writing_ = true;
            ws_->async_write(asio::buffer(queue_.front()), [self = shared_from_this()](beast::error_code error, std::size_t) { self->on_write(error); });
            return;
        }
        if (closing_ && !close_started_) {
            close_started_ = true;
            ws_->async_close(reason_, [self = shared_from_this()](beast::error_code) { self->finish(); });
        }
    }

    void on_write(beast::error_code error) {
        writing_ = false;
        if (error) return finish();
        if (!queue_.empty()) {
            queued_bytes_.fetch_sub(queue_.front().size());
            queue_.pop_front();
        }
        pump();
    }

    void on_accept(beast::error_code error) {
        if (error) return finish();
        open_ = true;
        raise(events_.on_open);
        read();
        pump();
    }

    void read() {
        ws_->async_read(buffer_, [self = shared_from_this()](beast::error_code error, std::size_t) { self->on_read(error); });
    }

    void on_read(beast::error_code error) {
        if (ended_.load()) return;
        if (error) {
            // Over max_message_bytes: say so (1009) instead of just vanishing.
            if (error == websocket::error::message_too_big && !closing_) {
                refusing_.store(true);
                closing_ = true;
                reason_ = websocket::close_reason(websocket::close_code::too_big, "Message too large");
                pump();
                return;
            }
            return finish();
        }
        std::string message = beast::buffers_to_string(buffer_.data());
        buffer_.consume(buffer_.size());
        if (events_.on_message) {
            try {
                events_.on_message(std::move(message));
            } catch (...) {
                drop_socket();
            }
        }
        read();
    }

    /** Runs an event; one that throws drops the connection (the pending read then reports the end). */
    void raise(const std::function<void()>& event) {
        if (!event) return;
        try {
            event();
        } catch (...) {
            drop_socket();
        }
    }

    /** Closes the socket: every pending operation ends with an error and reaches finish(). */
    void drop_socket() {
        aborted_ = true;
        refusing_.store(true);
        if (!ws_) return;
        beast::error_code ignored;
        beast::get_lowest_layer(*ws_).socket().close(ignored);
    }

    /** The end, once: nothing is written or delivered after it. Never called from inside an event. */
    void finish() {
        if (ended_.exchange(true)) return;
        refusing_.store(true);
        for (const auto& text : queue_) queued_bytes_.fetch_sub(text.size());
        queue_.clear();
        if (ws_) {
            beast::error_code ignored;
            beast::get_lowest_layer(*ws_).socket().close(ignored);
        }
        // Released here so what the events captured does not live as long as the last handle.
        const WebSocketEvents events = std::exchange(events_, WebSocketEvents{});
        if (!events.on_close) return;
        try {
            events.on_close();
        } catch (...) {
            // The connection is already gone; there is nothing left to drop.
        }
    }

    // The io_context outlives the socket even when a handle keeps the channel past the server.
    const std::shared_ptr<asio::io_context> io_;
    const asio::any_io_executor strand_;
    const WebSocketOptions options_;
    std::function<void()> released_;
    std::atomic<bool> ended_{false};
    /** close() or abort() was called, or the connection ended: send() is refused. */
    std::atomic<bool> refusing_{false};
    std::atomic<std::size_t> queued_bytes_{0};

    // strand only
    WebSocketEvents events_;
    server_detail::UpgradeRequest request_;
    std::optional<websocket::stream<beast::tcp_stream>> ws_;
    beast::flat_buffer buffer_;
    std::deque<std::string> queue_;
    websocket::close_reason reason_;
    bool open_ = false;
    bool writing_ = false;
    bool closing_ = false;
    bool close_started_ = false;
    bool aborted_ = false;
};

WebSocket::operator bool() const {
    const auto channel = channel_.lock();
    return channel && !channel->ended();
}

bool WebSocket::send(std::string text) const {
    const auto channel = channel_.lock();
    return channel && channel->send(std::move(text));
}

void WebSocket::close(int code, std::string reason) const {
    if (const auto channel = channel_.lock()) channel->close(code, std::move(reason));
}

void WebSocket::abort() const {
    if (const auto channel = channel_.lock()) channel->abort();
}

namespace server_detail {

std::shared_ptr<WebSocket::Channel> make_channel(asio::any_io_executor strand, std::shared_ptr<asio::io_context> io, WebSocketOptions options,
                                                 WebSocketEvents events) {
    return std::make_shared<WebSocket::Channel>(std::move(strand), std::move(io), std::move(options), std::move(events));
}

void open_channel(const std::shared_ptr<WebSocket::Channel>& channel, beast::tcp_stream&& stream, UpgradeRequest&& request,
                  std::function<void()> released) {
    channel->open(std::move(stream), std::move(request), std::move(released));
}

void drop_channel(const std::shared_ptr<WebSocket::Channel>& channel) { channel->drop(); }

void abort_channel(const std::shared_ptr<WebSocket::Channel>& channel) { channel->abort(); }

} // namespace server_detail

} // namespace lapilli::http
