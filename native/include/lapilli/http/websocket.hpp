// WebSocket connections of lapilli::http::Server. A handler opens one by answering an upgrade
// request (ServerRequest::upgrade) with Responder::upgrade.
//
// Limits (all inputs bounded before they are stored):
//   max_message_bytes  one incoming message; a larger one closes the connection with 1009
//   max_queued_bytes   outgoing messages waiting to be written; over -> the connection is dropped
//                      (the peer is not reading)
//   handshake_timeout  to finish the opening handshake
//   idle_timeout       no data from the peer for this long closes the connection (0 = no limit)
//
// Events run on the server's I/O threads, one at a time per connection, in the order things
// happened; keep them short and hand real work to another thread. An event that throws drops the
// connection. on_close runs exactly once, last, whatever ended the connection - also when the
// handshake failed and on_open never ran.
// Thread-safety: thread-safe (a WebSocket handle and its copies may be used from any thread).
#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace lapilli::http {

/** The bounds of one connection (see the list above). */
struct WebSocketLimits {
    std::size_t max_message_bytes = 1024 * 1024;
    std::size_t max_queued_bytes = 16 * 1024 * 1024;
    std::chrono::milliseconds handshake_timeout{30000};
    std::chrono::milliseconds idle_timeout{120000};
};

/** How a connection is opened. */
struct WebSocketOptions {
    WebSocketLimits limits{};
    /** Sent back as Sec-WebSocket-Protocol when set (the caller picked it from the request's offer). */
    std::optional<std::string> subprotocol;
};

/** What the connection reports (see above for where and in what order they run). Unset ones are skipped. */
struct WebSocketEvents {
    /** The handshake finished; messages may follow. */
    std::function<void()> on_open;
    /** One message from the peer, as its bytes (text and binary alike). */
    std::function<void(std::string&& message)> on_message;
    /** The connection ended. Nothing is called after this. */
    std::function<void()> on_close;
};

/** A handle to one connection. Copies share it; it does not keep the connection open. */
class WebSocket {
public:
    struct Channel;

    /** A handle to nothing: every call is refused. */
    WebSocket() = default;
    /** A handle to `channel` (made by Responder::upgrade). */
    explicit WebSocket(std::weak_ptr<Channel> channel) : channel_(std::move(channel)) {}

    /** True while the handle refers to a connection that has not ended. */
    [[nodiscard]] explicit operator bool() const;
    /** Queues one text message; messages are written in the order they were queued. False once the connection ended. */
    bool send(std::string text) const;
    /**
     * Writes what is queued, then closes with `code` (1000..4999; anything else is sent as 1000)
     * and `reason` (cut to 123 bytes). The first call wins; send() is refused from then on.
     */
    void close(int code, std::string reason) const;
    /** Drops the connection at once, without a close frame. */
    void abort() const;

private:
    std::weak_ptr<Channel> channel_;
};

} // namespace lapilli::http
