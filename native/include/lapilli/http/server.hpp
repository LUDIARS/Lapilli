// An HTTP/1.1 server (Boost.Beast) for the services' APIs and health probes. Loopback by default.
//
// Limits (all inputs bounded before they are stored):
//   header_bytes            request line + headers; over -> 431 and the connection closes
//   body_bytes              request body (Content-Length or chunked); over -> 413, closes
//   max_connections         open connections; one more is closed at once without reading (reject)
//   read_timeout            to receive one whole request (idle keep-alive included); then closes
//   write_timeout           to send one response
//   handler_timeout         a handler that has not answered by then gets 503 (0 = no limit)
//   requests_per_connection then `Connection: close`
// Broken requests get 400. A handler that throws, or drops its Responder without answering, gets 500.
//
// Handlers may answer later and from any thread: they receive the Request and a Responder whose
// send() can be called once (copies share it). HEAD responses keep Content-Length and send no body.
//
// WebSocket: a request with ServerRequest::upgrade set may be answered with Responder::upgrade
// instead of send() (lapilli/http/websocket.hpp). The connection then counts against
// max_connections until it ends; the other limits above no longer apply to it.
#pragma once

#include "lapilli/http/common.hpp"
#include "lapilli/http/websocket.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace lapilli::http {

struct ServerRequest {
    std::string method;
    /** As on the request line ("/a/b?x=1"). */
    std::string target;
    /** target up to '?'. */
    std::string path;
    /** After '?' (no '?'), or empty. */
    std::string query;
    Headers headers;
    std::string body;
    std::string remote_address;
    std::uint16_t remote_port = 0;
    /** 11 for HTTP/1.1, 10 for HTTP/1.0. */
    int version = 11;
    bool keep_alive = true;
    /** A WebSocket upgrade request (GET, HTTP/1.1, the handshake headers): Responder::upgrade can answer it. */
    bool upgrade = false;

    [[nodiscard]] std::optional<std::string> header(std::string_view name) const { return header_value(headers, name); }
};

struct ServerResponse {
    int status = 200;
    Headers headers;
    std::string body;
    /** Close the connection after this response (`Connection: close`) even when the request allowed keep-alive. */
    bool close = false;

    /** status + `Content-Type: application/json; charset=utf-8` + body. */
    static ServerResponse json(int status, std::string body);
    static ServerResponse text(int status, std::string body, std::string content_type = "text/plain; charset=utf-8");
};

class Responder {
public:
    struct State;
    explicit Responder(std::shared_ptr<State> state) : state_(std::move(state)) {}
    /** Sends the response (first call wins; later calls return false). Thread safe. */
    bool send(ServerResponse response) const;
    /** True once a response was sent (by send, a timeout or an error). */
    [[nodiscard]] bool sent() const;
    /**
     * Answers an upgrade request by opening a WebSocket (instead of send; thread safe).
     * Refused - an empty handle, and no event ever runs - when the request was not an upgrade
     * request (send() still works then), when something was already sent, or when the server is
     * stopping. Otherwise the handle is usable at once: what is sent before the handshake
     * finishes is written after it. Called from inside the handler, no event runs before the
     * handler returns; called later from another thread, events may already run when it returns.
     */
    WebSocket upgrade(WebSocketOptions options, WebSocketEvents events) const;

private:
    std::shared_ptr<State> state_;
};

using Handler = std::function<void(ServerRequest&& request, Responder responder)>;
using SyncHandler = std::function<ServerResponse(const ServerRequest& request)>;
/** Adapts a synchronous handler (runs on the I/O thread: keep it short). */
Handler synchronous(SyncHandler handler);

struct ServerLimits {
    std::size_t header_bytes = 8 * 1024;
    std::size_t body_bytes = 1024 * 1024;
    std::size_t max_connections = 64;
    std::chrono::milliseconds read_timeout{10000};
    std::chrono::milliseconds write_timeout{10000};
    std::chrono::milliseconds handler_timeout{0};
    std::size_t requests_per_connection = 100;
};

struct ServerOptions {
    /** Loopback unless the caller decides otherwise. */
    std::string host = "127.0.0.1";
    /** 0 = an ephemeral port (listen() returns it). */
    std::uint16_t port = 0;
    ServerLimits limits{};
    /** I/O threads (run() uses the caller's thread as one of them). */
    unsigned threads = 1;
    /** An IPv6 address accepts IPv6 only (so "0.0.0.0" and "::" can share a port on every platform). */
    bool ipv6_only = false;
};

class ServerError : public std::runtime_error {
public:
    explicit ServerError(const std::string& what) : std::runtime_error(what) {}
};

class Server {
public:
    Server(ServerOptions options, Handler handler);
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    /** Binds and listens on the options' host and port; returns the bound port. Throws ServerError (bad host, port in use). */
    std::uint16_t listen();
    /**
     * One more address served by the same handler, limits (max_connections counts all of them
     * together) and threads; returns the bound port. Also works while the server runs, but
     * never call listen from two threads at once.
     */
    std::uint16_t listen(const std::string& host, std::uint16_t port);
    /** SIGINT / SIGTERM stop the server (call before run() / start()). */
    void stop_on_signals();
    /** Serves on the calling thread (plus threads - 1 more) until stop(). listen() first. */
    void run();
    /** Serves on background threads; returns at once. listen() first. */
    void start();
    /** Stops accepting and serving (thread safe, also from a handler). */
    void stop();
    /** Waits for start()ed threads to end (after stop()). */
    void wait();
    /** The port of the first address listened on (0 before that). */
    [[nodiscard]] std::uint16_t port() const noexcept;
    /** Connections open now, HTTP and WebSocket together. */
    [[nodiscard]] std::size_t open_connections() const noexcept;

    struct Impl;

private:
    std::shared_ptr<Impl> impl_;
};

/**
 * The port from an environment value: unset or blank -> default_port; otherwise digits only, 1..65535.
 * Throws std::invalid_argument("<var_name> must be an integer between 1 and 65535 (got '<value>')").
 */
int resolve_port(const std::optional<std::string>& value, int default_port, std::string_view var_name);

} // namespace lapilli::http
