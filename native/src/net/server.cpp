#include "lapilli/http/server.hpp"

#include "websocket_channel.hpp"

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket/rfc6455.hpp>

#include <algorithm>
#include <atomic>
#include <csignal>
#include <mutex>
#include <thread>
#include <vector>

namespace lapilli::http {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace bhttp = beast::http;
using tcp = asio::ip::tcp;

namespace {
constexpr const char* kJsonType = "application/json; charset=utf-8";
} // namespace

ServerResponse ServerResponse::json(int status, std::string body) {
    ServerResponse out;
    out.status = status;
    out.headers.emplace_back("Content-Type", kJsonType);
    out.body = std::move(body);
    return out;
}

ServerResponse ServerResponse::text(int status, std::string body, std::string content_type) {
    ServerResponse out;
    out.status = status;
    out.headers.emplace_back("Content-Type", std::move(content_type));
    out.body = std::move(body);
    return out;
}

Handler synchronous(SyncHandler handler) {
    return [handler = std::move(handler)](ServerRequest&& request, Responder responder) { responder.send(handler(request)); };
}

// Named (not anonymous) because Responder::State and Server::Impl hold these types.
namespace server_detail {
class Session;
struct Shared;
} // namespace server_detail
using server_detail::Session;
using server_detail::Shared;

struct Responder::State {
    std::shared_ptr<Session> session;
    std::atomic<bool> sent{false};
    /** The request was a WebSocket upgrade request. */
    bool upgradable = false;
    State(std::shared_ptr<Session> owner, bool upgrade_request) : session(std::move(owner)), upgradable(upgrade_request) {}
    ~State();
    /** Delivers `response` to the session unless something was already sent. */
    bool deliver(ServerResponse response);
    /** Hands the connection to a new WebSocket channel unless something was already sent. */
    WebSocket upgrade(WebSocketOptions options, WebSocketEvents events);
};

namespace server_detail {
/** What sessions share with the server; outlives the server while a session still exists. */
struct Shared {
    ServerOptions options;
    Handler handler;
    std::atomic<std::size_t> open{0};
    std::atomic<bool> stopping{false};
    /** Guards `sessions` and `channels`. */
    std::mutex sessions_mutex;
    std::vector<std::weak_ptr<Session>> sessions;
    /** WebSocket connections (a session that was upgraded moves here). */
    std::vector<std::weak_ptr<WebSocket::Channel>> channels;
};
} // namespace server_detail

struct Server::Impl {
    std::shared_ptr<Shared> shared;
    std::shared_ptr<asio::io_context> io;
    /** One per address listened on; only listen() and ~Server touch the list (accepting holds the acceptor itself). */
    std::vector<std::unique_ptr<tcp::acceptor>> acceptors;
    std::optional<asio::signal_set> signals;
    std::uint16_t bound = 0;
    std::vector<std::thread> threads;
    std::mutex threads_mutex;

    Impl(ServerOptions options, Handler handler)
        : shared(std::make_shared<Shared>()),
          io(std::make_shared<asio::io_context>(static_cast<int>(std::max(1u, options.threads)))) {
        shared->options = std::move(options);
        shared->handler = std::move(handler);
    }
    /** Binds one more address and starts accepting on it; returns the bound port. */
    std::uint16_t bind(const std::string& host, std::uint16_t port);
    void accept(tcp::acceptor& acceptor);
    void halt();
};

namespace server_detail {

class Session : public std::enable_shared_from_this<Session> {
public:
    Session(tcp::socket socket, std::shared_ptr<Shared> server, std::shared_ptr<asio::io_context> io)
        : io_(std::move(io)), stream_(std::move(socket)), server_(std::move(server)) {
        beast::error_code ignored;
        const auto remote = stream_.socket().remote_endpoint(ignored);
        if (!ignored) {
            remote_address_ = remote.address().to_string();
            remote_port_ = remote.port();
        }
    }
    ~Session() {
        // After an upgrade the channel holds the connection and gives the count back itself.
        if (!handed_over_) server_->open.fetch_sub(1);
    }

    void start() {
        asio::dispatch(stream_.get_executor(), [self = shared_from_this()] { self->read(); });
    }

    /** Closes the connection (server shutdown; no I/O thread is running then). */
    void abort() { close(); }
    [[nodiscard]] bool stopping() const { return server_->stopping.load(); }

    /** Called on any thread: hands the response to the session's strand. */
    void post_response(ServerResponse response) {
        asio::post(stream_.get_executor(), [self = shared_from_this(), response = std::move(response)]() mutable {
            const bool keep_alive = self->keep_alive_ && !response.close;
            self->write(std::move(response), keep_alive);
        });
    }

    /** Called on any thread: a channel that will take this connection over on the session's strand. */
    std::shared_ptr<WebSocket::Channel> post_upgrade(WebSocketOptions options, WebSocketEvents events) {
        auto channel = make_channel(stream_.get_executor(), io_, std::move(options), std::move(events));
        asio::post(stream_.get_executor(), [self = shared_from_this(), channel] { self->hand_over(channel); });
        return channel;
    }

private:
    const ServerLimits& limits() const { return server_->options.limits; }

    void read() {
        if (server_->stopping) return close();
        upgrade_request_.reset();
        parser_.emplace();
        parser_->header_limit(static_cast<std::uint32_t>(std::min<std::size_t>(limits().header_bytes, 0xFFFFFFFFu)));
        parser_->body_limit(static_cast<std::uint64_t>(limits().body_bytes));
        stream_.expires_after(limits().read_timeout);
        bhttp::async_read(stream_, buffer_, *parser_, [self = shared_from_this()](beast::error_code error, std::size_t) { self->on_read(error); });
    }

    void error_response(int status, const char* code) {
        ServerResponse response = ServerResponse::json(status, std::string(R"({"error":")") + code + "\"}");
        head_ = false;
        write(std::move(response), false);
    }

    void on_read(beast::error_code error) {
        if (error == bhttp::error::body_limit) return error_response(413, "payload_too_large");
        if (error == bhttp::error::header_limit) return error_response(431, "header_too_large");
        if (error == bhttp::error::end_of_stream || error == beast::error::timeout || error == asio::error::operation_aborted ||
            error == asio::error::connection_reset || error == asio::error::eof) {
            return close();
        }
        if (error) {
            // A parse error before anything was read is a broken request: 400 (others just close).
            return error_response(400, "bad_request");
        }
        auto message = parser_->release();
        ++served_;
        keep_alive_ = message.keep_alive() && served_ < limits().requests_per_connection && !server_->stopping;
        head_ = message.method() == bhttp::verb::head;
        stream_.expires_never();
        const bool upgrade = beast::websocket::is_upgrade(message);
        // Kept as received: the WebSocket handshake answers from these headers.
        if (upgrade) upgrade_request_.emplace(message);

        ServerRequest request;
        request.method = std::string(message.method_string());
        request.target = std::string(message.target());
        const auto question = request.target.find('?');
        request.path = request.target.substr(0, question);
        if (question != std::string::npos) request.query = request.target.substr(question + 1);
        for (const auto& field : message) request.headers.emplace_back(std::string(field.name_string()), std::string(field.value()));
        request.body = std::move(message.body());
        request.remote_address = remote_address_;
        request.remote_port = remote_port_;
        request.version = static_cast<int>(message.version());
        request.keep_alive = message.keep_alive();
        request.upgrade = upgrade;

        auto state = std::make_shared<Responder::State>(shared_from_this(), upgrade);
        state_ = state;
        if (limits().handler_timeout.count() > 0) {
            timer_.emplace(stream_.get_executor());
            timer_->expires_after(limits().handler_timeout);
            timer_->async_wait([weak = std::weak_ptr<Responder::State>(state)](beast::error_code wait_error) {
                if (wait_error) return;
                if (auto alive = weak.lock()) alive->deliver(ServerResponse::json(503, R"({"error":"handler_timeout"})"));
            });
        }
        try {
            server_->handler(std::move(request), Responder(std::move(state)));
        } catch (...) {
            if (auto alive = state_.lock()) alive->deliver(ServerResponse::json(500, R"({"error":"internal_error"})"));
        }
    }

    void write(ServerResponse response, bool keep_alive) {
        if (timer_) timer_->cancel();
        auto message = std::make_shared<bhttp::response<bhttp::string_body>>(static_cast<bhttp::status>(response.status), 11);
        for (const auto& [name, value] : response.headers) message->insert(name, value);
        message->keep_alive(keep_alive);
        message->body() = std::move(response.body);
        message->prepare_payload();
        if (head_) message->body().clear(); // HEAD: Content-Length stays, no body
        stream_.expires_after(limits().write_timeout);
        // Beast's serializer would send the body for HEAD; skip it by writing the header only.
        auto done = [self = shared_from_this(), message, keep_alive](beast::error_code error, std::size_t) {
            if (error || !keep_alive) return self->close();
            self->read();
        };
        if (head_) {
            auto serializer = std::make_shared<bhttp::response_serializer<bhttp::string_body>>(*message);
            bhttp::async_write_header(stream_, *serializer, [serializer, done = std::move(done)](beast::error_code error, std::size_t n) mutable { done(error, n); });
        } else {
            bhttp::async_write(stream_, *message, std::move(done));
        }
    }

    void close() {
        if (handed_over_) return; // the channel owns the connection now
        beast::error_code ignored;
        stream_.socket().shutdown(tcp::socket::shutdown_both, ignored);
        stream_.close();
    }

    /** On the strand: the channel takes the connection, or ends unopened when it no longer can. */
    void hand_over(const std::shared_ptr<WebSocket::Channel>& channel) {
        if (timer_) timer_->cancel();
        // Bytes after the request mean the peer sent frames before the handshake was answered:
        // they cannot be given to the channel, so the connection is dropped rather than misread.
        if (server_->stopping || !upgrade_request_ || buffer_.size() != 0 || !stream_.socket().is_open()) {
            close();
            drop_channel(channel);
            return;
        }
        {
            std::lock_guard lock(server_->sessions_mutex);
            auto& list = server_->channels;
            list.erase(std::remove_if(list.begin(), list.end(), [](const std::weak_ptr<WebSocket::Channel>& w) { return w.expired(); }), list.end());
            list.push_back(channel);
        }
        handed_over_ = true;
        UpgradeRequest request = std::move(*upgrade_request_);
        upgrade_request_.reset();
        open_channel(channel, std::move(stream_), std::move(request), [server = server_] { server->open.fetch_sub(1); });
    }

    // The io_context outlives the socket even when a Responder keeps the session past the server.
    std::shared_ptr<asio::io_context> io_;
    beast::tcp_stream stream_;
    beast::flat_buffer buffer_{8 * 1024};
    std::optional<bhttp::request_parser<bhttp::string_body>> parser_;
    std::optional<UpgradeRequest> upgrade_request_;
    std::shared_ptr<Shared> server_;
    std::optional<asio::steady_timer> timer_;
    std::weak_ptr<Responder::State> state_;
    std::string remote_address_;
    std::uint16_t remote_port_ = 0;
    std::size_t served_ = 0;
    bool keep_alive_ = false;
    bool head_ = false;
    bool handed_over_ = false;
};

} // namespace server_detail

Responder::State::~State() {
    // Dropped without an answer: 500 rather than a connection that hangs until it times out.
    if (!sent.exchange(true) && session && !session->stopping()) session->post_response(ServerResponse::json(500, R"({"error":"no_response"})"));
}

bool Responder::State::deliver(ServerResponse response) {
    if (sent.exchange(true)) return false;
    if (session->stopping()) return false; // the server is gone: the connection is closed
    session->post_response(std::move(response));
    return true;
}

WebSocket Responder::State::upgrade(WebSocketOptions options, WebSocketEvents events) {
    if (!upgradable || session->stopping()) return WebSocket();
    if (sent.exchange(true)) return WebSocket();
    return WebSocket(session->post_upgrade(std::move(options), std::move(events)));
}

bool Responder::send(ServerResponse response) const { return state_ && state_->deliver(std::move(response)); }
bool Responder::sent() const { return !state_ || state_->sent.load(); }
WebSocket Responder::upgrade(WebSocketOptions options, WebSocketEvents events) const {
    if (!state_) return WebSocket();
    return state_->upgrade(std::move(options), std::move(events));
}

void Server::Impl::accept(tcp::acceptor& acceptor) {
    acceptor.async_accept(asio::make_strand(*io), [this, &acceptor](beast::error_code error, tcp::socket socket) {
        if (error == asio::error::operation_aborted || shared->stopping) return;
        if (!error) {
            // Over the cap the connection is closed at once, nothing read (reject).
            if (shared->open.load() >= shared->options.limits.max_connections) {
                beast::error_code ignored;
                socket.close(ignored);
            } else {
                shared->open.fetch_add(1);
                auto session = std::make_shared<Session>(std::move(socket), shared, io);
                {
                    std::lock_guard lock(shared->sessions_mutex);
                    auto& list = shared->sessions;
                    list.erase(std::remove_if(list.begin(), list.end(), [](const std::weak_ptr<Session>& w) { return w.expired(); }), list.end());
                    list.push_back(session);
                }
                session->start();
            }
        }
        accept(acceptor);
    });
}

void Server::Impl::halt() {
    shared->stopping = true;
    io->stop();
}

Server::Server(ServerOptions options, Handler handler) {
    if (!handler) throw ServerError("a server needs a handler");
    impl_ = std::make_shared<Impl>(std::move(options), std::move(handler));
}

Server::~Server() {
    stop();
    wait();
    // No I/O thread runs now: close everything and let the aborted operations finish, so no
    // handler is left holding a session (or this server) when the members are destroyed.
    beast::error_code ignored;
    for (auto& acceptor : impl_->acceptors) acceptor->close(ignored);
    if (impl_->signals) impl_->signals->cancel(ignored);
    std::vector<std::shared_ptr<Session>> live;
    {
        std::lock_guard lock(impl_->shared->sessions_mutex);
        for (auto& weak : impl_->shared->sessions)
            if (auto session = weak.lock()) live.push_back(std::move(session));
        impl_->shared->sessions.clear();
    }
    for (auto& session : live) session->abort();
    live.clear();
    std::vector<std::shared_ptr<WebSocket::Channel>> channels;
    {
        std::lock_guard lock(impl_->shared->sessions_mutex);
        for (auto& weak : impl_->shared->channels)
            if (auto channel = weak.lock()) channels.push_back(std::move(channel));
        impl_->shared->channels.clear();
    }
    // Queued on each channel's strand; the run below closes them and delivers their on_close.
    for (auto& channel : channels) server_detail::abort_channel(channel);
    channels.clear();
    impl_->io->restart();
    impl_->io->run();
}

std::uint16_t Server::Impl::bind(const std::string& host, std::uint16_t port) {
    beast::error_code error;
    const auto address = asio::ip::make_address(host, error);
    if (error) throw ServerError("invalid host " + host);
    const tcp::endpoint endpoint(address, port);
    auto acceptor = std::make_unique<tcp::acceptor>(*io);
    acceptor->open(endpoint.protocol(), error);
    if (!error) acceptor->set_option(asio::socket_base::reuse_address(true), error);
    if (!error && address.is_v6() && shared->options.ipv6_only) acceptor->set_option(asio::ip::v6_only(true), error);
    if (!error) acceptor->bind(endpoint, error);
    if (!error) acceptor->listen(asio::socket_base::max_listen_connections, error);
    if (error) {
        beast::error_code ignored;
        acceptor->close(ignored);
        throw ServerError("cannot listen on " + host + ":" + std::to_string(port) + ": " + error.message());
    }
    const std::uint16_t listening = acceptor->local_endpoint().port();
    if (acceptors.empty()) bound = listening;
    acceptors.push_back(std::move(acceptor));
    accept(*acceptors.back());
    return listening;
}

std::uint16_t Server::listen() { return impl_->bind(impl_->shared->options.host, impl_->shared->options.port); }

std::uint16_t Server::listen(const std::string& host, std::uint16_t port) { return impl_->bind(host, port); }

void Server::stop_on_signals() {
    impl_->signals.emplace(*impl_->io, SIGINT, SIGTERM);
    impl_->signals->async_wait([impl = impl_.get()](beast::error_code error, int) {
        if (!error) impl->halt();
    });
}

void Server::run() {
    if (impl_->acceptors.empty()) throw ServerError("listen() first");
    std::vector<std::thread> extra;
    const auto io = impl_->io;
    for (unsigned i = 1; i < std::max(1u, impl_->shared->options.threads); ++i) extra.emplace_back([io] { io->run(); });
    io->run();
    for (auto& thread : extra) thread.join();
}

void Server::start() {
    if (impl_->acceptors.empty()) throw ServerError("listen() first");
    std::lock_guard lock(impl_->threads_mutex);
    const auto io = impl_->io;
    for (unsigned i = 0; i < std::max(1u, impl_->shared->options.threads); ++i) impl_->threads.emplace_back([io] { io->run(); });
}

void Server::stop() { impl_->halt(); }

void Server::wait() {
    std::vector<std::thread> threads;
    {
        std::lock_guard lock(impl_->threads_mutex);
        threads.swap(impl_->threads);
    }
    for (auto& thread : threads) {
        if (thread.get_id() == std::this_thread::get_id()) thread.detach();
        else if (thread.joinable()) thread.join();
    }
}

std::uint16_t Server::port() const noexcept { return impl_->bound; }
std::size_t Server::open_connections() const noexcept { return impl_->shared->open.load(); }

} // namespace lapilli::http
