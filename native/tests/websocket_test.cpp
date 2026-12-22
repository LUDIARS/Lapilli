// WebSocket connections of lapilli::http::Server end to end on an ephemeral loopback port, driven
// by a Beast client: the handshake and its subprotocol, messages both ways in order, an upgrade
// request answered over plain HTTP, upgrade refused for a plain request, a message over the limit
// (1009), close with a code and reason after what was queued, abort, the peer closing, the
// outgoing queue limit, and a server destroyed while a connection is open.
#include "lapilli/http/server.hpp"
#include "lapilli/test/check.hpp"

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace websocket = beast::websocket;
using tcp = asio::ip::tcp;
using namespace lapilli::http;

namespace {

/** What one server-side connection saw. */
struct Seen {
    std::atomic<int> opened{0};
    std::atomic<int> closed{0};
    std::mutex mutex;
    std::vector<std::string> messages;
    WebSocket socket;

    void keep(WebSocket handle) {
        std::lock_guard lock(mutex);
        socket = std::move(handle);
    }
    WebSocket handle() {
        std::lock_guard lock(mutex);
        return socket;
    }
    std::vector<std::string> received() {
        std::lock_guard lock(mutex);
        return messages;
    }
};

/** Polls `done` for up to five seconds. */
template <std::predicate Predicate>
bool eventually(Predicate done) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        if (done()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return done();
}

struct Running {
    std::unique_ptr<Server> server;
    std::uint16_t port = 0;
};

Running start(Handler handler) {
    Running running;
    running.server = std::make_unique<Server>(ServerOptions{}, std::move(handler));
    running.port = running.server->listen();
    running.server->start();
    return running;
}

/** Upgrades every upgrade request and echoes each message back with a prefix. */
Handler echo(const std::shared_ptr<Seen>& seen, WebSocketOptions options = {}) {
    return [seen, options](ServerRequest&& request, Responder responder) {
        if (!request.upgrade) {
            responder.send(ServerResponse::json(404, R"({"error":"not_found"})"));
            return;
        }
        WebSocketEvents events;
        events.on_open = [seen] {
            seen->opened.fetch_add(1);
            seen->handle().send("hello");
        };
        events.on_message = [seen](std::string&& message) {
            seen->handle().send("echo:" + message);
            std::lock_guard lock(seen->mutex);
            seen->messages.push_back(std::move(message));
        };
        events.on_close = [seen] { seen->closed.fetch_add(1); };
        // No event runs before the handler returns, so the handle is in place when on_open reads it.
        seen->keep(responder.upgrade(options, std::move(events)));
    };
}

struct Client {
    asio::io_context io;
    websocket::stream<tcp::socket> ws{io};
    websocket::response_type response;

    void connect(std::uint16_t port, const std::string& protocol = std::string()) {
        ws.next_layer().connect(tcp::endpoint(asio::ip::make_address("127.0.0.1"), port));
        if (!protocol.empty()) {
            ws.set_option(websocket::stream_base::decorator(
                [protocol](websocket::request_type& request) { request.set(beast::http::field::sec_websocket_protocol, protocol); }));
        }
        ws.handshake(response, "127.0.0.1", "/ws");
    }

    /** The next message, or the error that ended the connection. */
    std::string read(beast::error_code& error) {
        beast::flat_buffer buffer;
        ws.read(buffer, error);
        return beast::buffers_to_string(buffer.data());
    }
    std::string read() {
        beast::error_code error;
        std::string message = read(error);
        if (error) return "<" + error.message() + ">";
        return message;
    }
};

std::string talk(std::uint16_t port, const std::string& request) {
    asio::io_context io;
    tcp::socket socket(io);
    socket.connect(tcp::endpoint(asio::ip::make_address("127.0.0.1"), port));
    boost::system::error_code error;
    asio::write(socket, asio::buffer(request), error);
    std::string response;
    std::array<char, 4096> chunk{};
    for (;;) {
        const auto n = socket.read_some(asio::buffer(chunk), error);
        response.append(chunk.data(), n);
        if (error) break;
    }
    return response;
}

const char* const kUpgradeRequest = "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                                    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";

} // namespace

LAPILLI_TEST("an upgrade request opens a connection: subprotocol echoed, messages both ways in order") {
    const auto seen = std::make_shared<Seen>();
    WebSocketOptions options;
    options.subprotocol = "bearer";
    auto running = start(echo(seen, options));
    Client client;
    client.connect(running.port, "bearer");
    LAPILLI_CHECK_EQ(std::string(client.response[beast::http::field::sec_websocket_protocol]), std::string("bearer"));
    LAPILLI_CHECK_EQ(client.read(), std::string("hello"));
    client.ws.write(asio::buffer(std::string("one")));
    client.ws.write(asio::buffer(std::string("two")));
    LAPILLI_CHECK_EQ(client.read(), std::string("echo:one"));
    LAPILLI_CHECK_EQ(client.read(), std::string("echo:two"));
    LAPILLI_CHECK_EQ(seen->opened.load(), 1);
    LAPILLI_CHECK_EQ(running.server->open_connections(), std::size_t{1});
    LAPILLI_CHECK(static_cast<bool>(seen->handle()));

    beast::error_code error;
    client.ws.close(websocket::close_code::normal, error);
    LAPILLI_CHECK(eventually([&] { return seen->closed.load() == 1; }));
    LAPILLI_CHECK(eventually([&] { return running.server->open_connections() == 0; }));
    LAPILLI_CHECK(!static_cast<bool>(seen->handle()));
    LAPILLI_CHECK(!seen->handle().send("late"));
    const auto received = seen->received();
    LAPILLI_CHECK_EQ(received.size(), std::size_t{2});
    LAPILLI_CHECK_EQ(seen->closed.load(), 1);
}

LAPILLI_TEST("an upgrade request can still be answered over HTTP; a plain request cannot be upgraded") {
    std::atomic<int> refused{0};
    auto running = start([&refused](ServerRequest&& request, Responder responder) {
        if (request.upgrade) {
            responder.send(ServerResponse::json(401, R"({"error":"unauthorized"})"));
            return;
        }
        const WebSocket socket = responder.upgrade(WebSocketOptions{}, WebSocketEvents{});
        if (!socket) refused.fetch_add(1);
        responder.send(ServerResponse::json(200, R"({"upgrade":false})"));
    });
    const auto denied = talk(running.port, kUpgradeRequest);
    LAPILLI_CHECK(denied.rfind("HTTP/1.1 401", 0) == 0);
    LAPILLI_CHECK(denied.find(R"({"error":"unauthorized"})") != std::string::npos);
    const auto plain = talk(running.port, "GET /ws HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
    LAPILLI_CHECK(plain.rfind("HTTP/1.1 200", 0) == 0);
    LAPILLI_CHECK(plain.find(R"({"upgrade":false})") != std::string::npos);
    LAPILLI_CHECK_EQ(refused.load(), 1);
}

LAPILLI_TEST("a message over max_message_bytes closes the connection with 1009") {
    const auto seen = std::make_shared<Seen>();
    WebSocketOptions options;
    options.limits.max_message_bytes = 16;
    auto running = start(echo(seen, options));
    Client client;
    client.connect(running.port);
    LAPILLI_CHECK_EQ(client.read(), std::string("hello"));
    client.ws.write(asio::buffer(std::string(64, 'x')));
    beast::error_code error;
    client.read(error);
    LAPILLI_CHECK(error == websocket::error::closed);
    LAPILLI_CHECK_EQ(static_cast<int>(client.ws.reason().code), 1009);
    LAPILLI_CHECK(eventually([&] { return seen->closed.load() == 1; }));
    LAPILLI_CHECK(seen->received().empty());
}

LAPILLI_TEST("close sends what is queued, then the code and reason; later sends are refused") {
    const auto seen = std::make_shared<Seen>();
    auto running = start(echo(seen));
    Client client;
    client.connect(running.port);
    LAPILLI_CHECK_EQ(client.read(), std::string("hello"));
    const WebSocket socket = seen->handle();
    LAPILLI_CHECK(socket.send("last"));
    socket.close(4001, "session expired");
    socket.close(4002, "ignored");
    LAPILLI_CHECK(!socket.send("after close"));
    LAPILLI_CHECK_EQ(client.read(), std::string("last"));
    beast::error_code error;
    client.read(error);
    LAPILLI_CHECK(error == websocket::error::closed);
    LAPILLI_CHECK_EQ(static_cast<int>(client.ws.reason().code), 4001);
    LAPILLI_CHECK_EQ(std::string(client.ws.reason().reason.c_str()), std::string("session expired"));
    LAPILLI_CHECK(eventually([&] { return seen->closed.load() == 1; }));
    LAPILLI_CHECK(eventually([&] { return running.server->open_connections() == 0; }));
}

LAPILLI_TEST("abort drops the connection without a close frame") {
    const auto seen = std::make_shared<Seen>();
    auto running = start(echo(seen));
    Client client;
    client.connect(running.port);
    LAPILLI_CHECK_EQ(client.read(), std::string("hello"));
    seen->handle().abort();
    beast::error_code error;
    client.read(error);
    LAPILLI_CHECK(static_cast<bool>(error));
    LAPILLI_CHECK(error != websocket::error::closed);
    LAPILLI_CHECK(eventually([&] { return seen->closed.load() == 1; }));
    LAPILLI_CHECK_EQ(seen->opened.load(), 1);
}

LAPILLI_TEST("an event that throws drops the connection; on_close still runs once") {
    std::atomic<int> closed{0};
    auto running = start([&closed](ServerRequest&&, Responder responder) {
        WebSocketEvents events;
        events.on_message = [](std::string&&) { throw std::runtime_error("handler failed"); };
        events.on_close = [&closed] { closed.fetch_add(1); };
        responder.upgrade(WebSocketOptions{}, std::move(events));
    });
    Client client;
    client.connect(running.port);
    client.ws.write(asio::buffer(std::string("boom")));
    beast::error_code error;
    client.read(error);
    LAPILLI_CHECK(static_cast<bool>(error));
    LAPILLI_CHECK(eventually([&] { return closed.load() == 1; }));
}

LAPILLI_TEST("messages over max_queued_bytes are refused and the connection is dropped") {
    const auto seen = std::make_shared<Seen>();
    WebSocketOptions options;
    options.limits.max_queued_bytes = 32;
    auto running = start(echo(seen, options));
    Client client;
    client.connect(running.port);
    LAPILLI_CHECK_EQ(client.read(), std::string("hello"));
    const WebSocket socket = seen->handle();
    LAPILLI_CHECK(!socket.send(std::string(33, 'x')));
    LAPILLI_CHECK(eventually([&] { return seen->closed.load() == 1; }));
    LAPILLI_CHECK(!socket.send("small"));
}

LAPILLI_TEST("destroying the server ends an open connection and delivers on_close") {
    const auto seen = std::make_shared<Seen>();
    Client client;
    {
        auto running = start(echo(seen));
        client.connect(running.port);
        LAPILLI_CHECK_EQ(client.read(), std::string("hello"));
    }
    LAPILLI_CHECK_EQ(seen->closed.load(), 1);
    beast::error_code error;
    client.read(error);
    LAPILLI_CHECK(static_cast<bool>(error));
    LAPILLI_CHECK(!seen->handle().send("gone"));
}
