// Domain: service-connection
#include "lapilli/service/client.hpp"
#include "server_fixture.hpp"

#include <lapilli/test/check.hpp>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <future>
#include <latch>
#include <thread>

using namespace lapilli::service;
using namespace lapilli::service::test;
using namespace std::chrono_literals;
using namespace std::string_literals;
using portus::Json;

namespace {

std::unique_ptr<Client> dial_service(std::uint16_t port, const std::function<void(ClientOptions&)>& change = {}) {
    ClientOptions options;
    options.host = "127.0.0.1";
    options.port = port;
    options.identity = caller_identity();
    options.peer_check = registered({{key_of(server_identity()), "provider"}, {key_of(other_identity()), "other"}});
    options.service = "provider";
    options.connection.max_frame_length = 65536;
    if (change) change(options);
    auto created = Client::create(std::move(options));
    if (!created.client) throw std::runtime_error("cannot create: " + std::string(to_string(created.error)));
    return std::move(created.client);
}

Outgoing request(std::uint16_t operation, const Json& params = Json::object(), std::string subject = {}) {
    return {.operation = operation, .contract_version = 1, .service_auth = kServiceSecret, .subject_auth = std::move(subject), .params = cbor(params)};
}

/** Events に来たことを、来た順に 1 行ずつ残す。 */
class Notes {
public:
    Events events(std::function<Next(const Json&)> judge = [](const Json& body) { return body.find("more") ? Next::pending : Next::finished; }) {
        return {.response = [this, judge](const Json& body) { add("response " + body.dump()); return judge(body); },
                .error = [this](const Refused& refused) { add("error " + std::to_string(refused.code)); },
                .push = [this, judge](const Json& body) { add("push " + body.dump()); return judge(body); },
                .lost = [this](Lost lost, const std::string&) { add("lost " + std::string(to_string(lost))); }};
    }
    /** 次の 1 行。来るまで待つ。 */
    std::string next() {
        std::unique_lock lock(mutex_);
        if (!changed_.wait_for(lock, 20s, [this] { return read_ < lines_.size(); })) return "nothing";
        return lines_[read_++];
    }
    bool quiet() {
        const std::lock_guard lock(mutex_);
        return read_ == lines_.size();
    }

private:
    void add(std::string line) {
        const std::lock_guard lock(mutex_);
        lines_.push_back(std::move(line));
        changed_.notify_all();
    }
    std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<std::string> lines_;
    std::size_t read_ = 0;
};

const std::string kMore = "\xa1\x64more\x01"s;  // {"more": 1}

/** 生の受け口に 1 本だけつないで、相手役を別の糸で動かす。 */
struct Scripted {
    RawServer server;
    std::thread thread;
    explicit Scripted(std::function<void(RawServer&)> script, PeerSetup setup = {.identity = &server_identity()}) : server(std::move(setup)), thread([this, script = std::move(script)] { script(server); }) {}
    ~Scripted() { thread.join(); }
};

} // namespace

LAPILLI_TEST("a call reaches the service and returns its answer or its refusal") {
    Station station;
    station.on(kWork, [](Request&&, const Reply& reply) { reply.refuse({.code = 0x0405, .retryable = true, .message = "競合", .diagnostics = cbor(Json::array({1}))}); });
    const auto client = dial_service(station.open());
    const auto body = Json::object({{"projectId", "demo"}});
    const auto answer = client->call(request(kEcho, body, kPersonSecret), 10s);
    LAPILLI_CHECK(answer.body == body);
    const auto refused = client->call(request(kWork), 10s).refused;
    LAPILLI_CHECK(refused && refused->code == 0x0405 && refused->retryable && refused->message == "競合" && refused->diagnostics == Json::array({1}));
    // 接続は張ったまま使う
    LAPILLI_CHECK(client->call(request(kEcho), 10s).body.has_value());
}

LAPILLI_TEST("the client refuses TLS 1.2, unknown keys, other services and other protocols") {
    static const Identity stranger = make_identity("stranger");
    const auto refuses = [](PeerSetup setup) {
        Scripted peer([](RawServer& server) {
            // 拒まれた接続には要求が一つも来ない
            if (const auto accepted = server.accept()) LAPILLI_CHECK(!accepted->receive());
        }, std::move(setup));
        const auto client = dial_service(peer.server.port());
        const auto answer = client->call(request(kEcho, Json::object(), kPersonSecret), 10s);
        return !answer.body && !answer.refused && answer.lost == Lost::not_sent;
    };
    LAPILLI_CHECK(refuses({.identity = &server_identity(), .version = TLS1_2_VERSION}));
    LAPILLI_CHECK(refuses({.identity = &stranger}));
    LAPILLI_CHECK(refuses({.identity = &other_identity()}));  // 知っているが、つなぐつもりの相手でない
    LAPILLI_CHECK(refuses({.identity = &server_identity(), .alpn = "http/1.1"}));
    LAPILLI_CHECK(refuses({.identity = &server_identity(), .alpn = ""}));
}

LAPILLI_TEST("a pending answer is followed by its pushes") {
    std::promise<Reply> handed;
    std::atomic<int> state = 0;
    Station station;
    station.on(kWork, [&](Request&&, const Reply& reply) {
        reply.pending(kMore, [&state, last = 0]() mutable -> std::optional<Push> {
            if (state == last) return std::nullopt;
            last = state;
            return Push{.body = last == 2 ? "\xa0"s : kMore, .last = last == 2};
        });
        handed.set_value(reply);
    });
    const auto client = dial_service(station.open());
    Notes notes;
    client->send(request(kWork), 10s, notes.events());
    LAPILLI_CHECK_EQ(notes.next(), "response {\"more\":1}"s);
    const auto reply = handed.get_future().get();
    state = 1;
    reply.wake();
    LAPILLI_CHECK_EQ(notes.next(), "push {\"more\":1}"s);
    LAPILLI_CHECK(client->call(request(kEcho), 10s).body.has_value());
    state = 2;
    reply.wake();
    LAPILLI_CHECK_EQ(notes.next(), "push {}"s);
    client->stop();
    LAPILLI_CHECK(notes.quiet());
}

LAPILLI_TEST("the wait limit is for the answer, not for the pushes") {
    std::promise<Reply> handed;
    std::atomic<bool> done = false;
    Station station;
    station.on(kWork, [&](Request&&, const Reply& reply) {
        reply.pending(kMore, [&done]() -> std::optional<Push> {
            if (!done) return std::nullopt;
            return Push{.body = "\xa0", .last = true};
        });
        handed.set_value(reply);
    });
    const auto client = dial_service(station.open());
    Notes notes;
    client->send(request(kWork), 500ms, notes.events());
    LAPILLI_CHECK_EQ(notes.next(), "response {\"more\":1}"s);
    std::this_thread::sleep_for(700ms);
    LAPILLI_CHECK(notes.quiet());
    done = true;
    handed.get_future().get().wake();
    LAPILLI_CHECK_EQ(notes.next(), "push {}"s);
}

LAPILLI_TEST("reversed answers are matched to their calls") {
    Scripted peer([](RawServer& server) {
        const auto connection = server.accept();
        std::vector<ServiceFrame> asked{*connection->receive(), *connection->receive(), *connection->receive()};
        std::ranges::reverse(asked);
        for (const auto& frame : asked) connection->send(Kind::response, frame.request_id, portus::decode_service_request(frame.body)->params);
        (void)connection->receive();
    });
    const auto client = dial_service(peer.server.port());
    std::vector<std::future<Client::Answer>> answers;
    for (const int n : {1, 2, 3}) answers.push_back(std::async(std::launch::async, [&client, n] { return client->call(request(kEcho, Json::object({{"n", n}})), 10s); }));
    for (const int n : {1, 2, 3}) LAPILLI_CHECK(answers[static_cast<std::size_t>(n - 1)].get().body->at("n").as_number() == n);
}

LAPILLI_TEST("a cut connection tells apart what was sent, and the next request connects again") {
    Scripted peer([](RawServer& server) {
        auto first = server.accept();
        const auto chain = first->receive();
        first->send(Kind::response, chain->request_id, kMore);
        (void)first->receive();
        first.reset();
        const auto second = server.accept();
        const auto again = second->receive();
        second->send(Kind::response, again->request_id, "\xa0");
        (void)second->receive();
    });
    const auto client = dial_service(peer.server.port());
    Notes chain;
    Notes single;
    client->send(request(kWork), 10s, chain.events());
    LAPILLI_CHECK_EQ(chain.next(), "response {\"more\":1}"s);
    client->send(request(kEcho), 10s, single.events());
    LAPILLI_CHECK_EQ(chain.next(), "lost interrupted"s);
    LAPILLI_CHECK_EQ(single.next(), "lost no_answer"s);
    LAPILLI_CHECK(client->call(request(kEcho), 10s).body.has_value());
    LAPILLI_CHECK(chain.quiet() && single.quiet());
}

LAPILLI_TEST("a late answer and unexpected pushes are dropped, and the connection stays") {
    Scripted peer([](RawServer& server) {
        const auto connection = server.accept();
        const auto slow = connection->receive();
        const auto next = connection->receive();  // 待ち上限の後に来る要求
        connection->send(Kind::response, slow->request_id, kMore);
        connection->send(Kind::push, slow->request_id, "\xa0");
        connection->send(Kind::push, 999, "\xff");
        connection->send(Kind::push, next->request_id, "\xa0");  // 応答より前
        connection->send(Kind::response, next->request_id, "\xa0");
        connection->send(Kind::push, next->request_id, "\xa0");  // 終わった後
        const auto last = connection->receive();
        connection->send(Kind::response, last->request_id, "\xa0");
        (void)connection->receive();
    });
    const auto client = dial_service(peer.server.port());
    Notes slow;
    client->send(request(kEcho), 300ms, slow.events());
    LAPILLI_CHECK_EQ(slow.next(), "lost no_answer"s);
    Notes next;
    client->send(request(kEcho), 10s, next.events());
    LAPILLI_CHECK_EQ(next.next(), "response {}"s);
    LAPILLI_CHECK(client->call(request(kEcho), 10s).body.has_value());
    LAPILLI_CHECK(slow.quiet() && next.quiet());
}

LAPILLI_TEST("what does not fit the protocol or the contract cuts the connection") {
    const auto lost_after = [](Kind kind, std::string body, std::uint32_t shift = 0) {
        Scripted peer([&](RawServer& server) {
            const auto connection = server.accept();
            const auto asked = connection->receive();
            connection->send(kind, asked->request_id + shift, body);
            LAPILLI_CHECK(!connection->receive());
        });
        const auto client = dial_service(peer.server.port());
        const auto answer = client->call(request(kEcho), 10s, [](const Json& reply) { return reply.find("broken") == nullptr; });
        return !answer.body && !answer.refused && answer.lost == Lost::no_answer;
    };
    LAPILLI_CHECK(lost_after(Kind::response, "\xff"));
    LAPILLI_CHECK(lost_after(Kind::response, "\x80"));
    LAPILLI_CHECK(lost_after(Kind::response, "\xa0\x00"s));
    LAPILLI_CHECK(lost_after(Kind::response, cbor(Json::object({{"broken", true}}))));
    LAPILLI_CHECK(lost_after(Kind::response, "\xa0", 1));  // 待っていない番号
    LAPILLI_CHECK(lost_after(Kind::error, "\x01"));
    LAPILLI_CHECK(lost_after(Kind::error, "\x03\x01\x00\x00\x00\xa0"s));  // diagnostics が配列でない
    LAPILLI_CHECK(lost_after(Kind::request, "\xa0"));
}

LAPILLI_TEST("callbacks that throw are taken as a broken answer") {
    Scripted peer([](RawServer& server) {
        const auto connection = server.accept();
        const auto asked = connection->receive();
        connection->send(Kind::response, asked->request_id, "\xa0");
        LAPILLI_CHECK(!connection->receive());
    });
    const auto client = dial_service(peer.server.port());
    Notes notes;
    client->send(request(kEcho), 10s, notes.events([](const Json&) -> Next { throw std::runtime_error("no"); }));
    LAPILLI_CHECK_EQ(notes.next(), "response {}"s);
    LAPILLI_CHECK_EQ(notes.next(), "lost no_answer"s);
}

LAPILLI_TEST("a request can be sent from a callback") {
    Station station;
    const auto client = dial_service(station.open());
    Notes notes;
    client->send(request(kEcho), 10s, {.response = [&](const Json&) {
                                           client->send(request(kEcho, Json::object({{"n", 2}})), 10s, notes.events());
                                           return Next::finished;
                                       },
                                       .error = {}, .push = {}, .lost = {}});
    LAPILLI_CHECK_EQ(notes.next(), "response {\"n\":2}"s);
}

LAPILLI_TEST("a forgotten request says nothing more and keeps the connection") {
    Scripted peer([](RawServer& server) {
        const auto connection = server.accept();
        const auto unanswered = connection->receive();
        const auto chain = connection->receive();
        connection->send(Kind::response, chain->request_id, kMore);
        const auto last = connection->receive();
        connection->send(Kind::response, unanswered->request_id, "\xa0");
        connection->send(Kind::push, chain->request_id, "\xa0");
        connection->send(Kind::response, last->request_id, "\xa0");
        (void)connection->receive();
    });
    const auto client = dial_service(peer.server.port());
    Notes unanswered;
    Notes chain;
    const auto first = client->send(request(kEcho), 10s, unanswered.events());
    const auto second = client->send(request(kWork), 10s, chain.events());
    LAPILLI_CHECK_EQ(chain.next(), "response {\"more\":1}"s);
    client->forget(first);
    client->forget(second);
    client->forget(12345);
    LAPILLI_CHECK(client->call(request(kEcho), 10s).body.has_value());
    client->stop();
    LAPILLI_CHECK(unanswered.quiet() && chain.quiet());
}

LAPILLI_TEST("what cannot be sent is told as not_sent") {
    std::uint16_t closed_port = 0;
    {
        const RawServer gone({.identity = &server_identity()});
        closed_port = gone.port();
    }
    const auto nowhere = dial_service(closed_port);
    LAPILLI_CHECK(nowhere->call(request(kEcho), 10s).lost == Lost::not_sent);

    Station station;
    const auto client = dial_service(station.open(), [](ClientOptions& options) { options.max_unanswered = 1; });
    auto large = request(kEcho);
    large.params = cbor(Json::object({{"pad", std::string(65536, 'x')}}));
    LAPILLI_CHECK(client->call(large, 10s).lost == Lost::not_sent);
    auto credential = request(kEcho);
    credential.service_auth = std::string(65536, 'x');
    LAPILLI_CHECK(client->call(credential, 10s).lost == Lost::not_sent);
    LAPILLI_CHECK(client->call(request(kEcho), 10s).body.has_value());
    client->stop();
    client->stop();
    LAPILLI_CHECK(client->call(request(kEcho), 10s).lost == Lost::not_sent);
}

LAPILLI_TEST("requests over the limit are not sent") {
    std::latch release(1);
    Station station;
    station.on(kWork, [&release](Request&&, const Reply& reply) {
        release.wait();
        reply.finish("\xa0");
    });
    const auto client = dial_service(station.open(), [](ClientOptions& options) { options.max_unanswered = 1; });
    Notes first;
    client->send(request(kWork), 10s, first.events());
    LAPILLI_CHECK(client->call(request(kEcho), 10s).lost == Lost::not_sent);
    release.count_down();
    LAPILLI_CHECK_EQ(first.next(), "response {}"s);
    LAPILLI_CHECK(client->call(request(kEcho), 10s).body.has_value());
}

LAPILLI_TEST("stopping tells everything that is still waiting") {
    std::latch release(1);
    Station station;
    station.on(kWork, [&release](Request&&, const Reply& reply) {
        release.wait();
        reply.finish("\xa0");
    });
    const auto client = dial_service(station.open());
    LAPILLI_CHECK(client->call(request(kEcho), 10s).body.has_value());
    Notes notes;
    client->send(request(kWork), 10s, notes.events());
    client->stop();
    LAPILLI_CHECK_EQ(notes.next(), "lost no_answer"s);
    release.count_down();
}

LAPILLI_TEST("a service that stops answering pings is cut") {
    Scripted peer([](RawServer& server) {
        const auto connection = server.accept();
        const auto asked = connection->receive();
        LAPILLI_CHECK(asked->kind == Kind::request);
        const auto ping = connection->receive();
        LAPILLI_CHECK(ping && ping->kind == Kind::ping);
        LAPILLI_CHECK(!connection->receive());
    });
    const auto client = dial_service(peer.server.port(), [](ClientOptions& options) {
        options.connection.ping_interval = 100ms;
        options.connection.pong_timeout = 300ms;
    });
    LAPILLI_CHECK(client->call(request(kEcho), 10s).lost == Lost::no_answer);
}

LAPILLI_TEST("a service whose key is revoked is cut on recheck") {
    std::atomic<bool> revoked = false;
    std::latch release(1);
    Station station;
    station.on(kWork, [&release](Request&&, const Reply& reply) {
        release.wait();
        reply.finish("\xa0");
    });
    const auto client = dial_service(station.open(), [&revoked](ClientOptions& options) {
        options.peer_check = [&revoked, known = options.peer_check](const PeerCertificate& certificate) { return revoked ? std::nullopt : known(certificate); };
    });
    client->recheck_peer();  // まだ張っていない
    LAPILLI_CHECK(client->call(request(kEcho), 10s).body.has_value());
    Notes notes;
    client->send(request(kWork), 10s, notes.events());
    client->recheck_peer();
    LAPILLI_CHECK(client->call(request(kEcho), 10s).body.has_value());
    revoked = true;
    client->recheck_peer();
    LAPILLI_CHECK_EQ(notes.next(), "lost no_answer"s);
    LAPILLI_CHECK(client->call(request(kEcho), 10s).lost == Lost::not_sent);
    release.count_down();
}

LAPILLI_TEST("a client is not created without what it needs") {
    const auto error_with = [](const std::function<void(ClientOptions&)>& change) {
        ClientOptions options{.host = "127.0.0.1", .port = 1, .identity = caller_identity(), .peer_check = registered({}), .service = "provider"};
        change(options);
        return Client::create(options).error;
    };
    LAPILLI_CHECK(error_with([](ClientOptions&) {}) == SetupError::none);
    LAPILLI_CHECK(error_with([](ClientOptions& o) { o.host.clear(); }) == SetupError::address);
    LAPILLI_CHECK(error_with([](ClientOptions& o) { o.port = 0; }) == SetupError::address);
    LAPILLI_CHECK(error_with([](ClientOptions& o) { o.service.clear(); }) == SetupError::address);
    LAPILLI_CHECK(error_with([](ClientOptions& o) { o.peer_check = {}; }) == SetupError::peer_check);
    LAPILLI_CHECK(error_with([](ClientOptions& o) { o.max_unanswered = 0; }) == SetupError::limits);
    LAPILLI_CHECK(error_with([](ClientOptions& o) { o.identity.private_key_pem.clear(); }) == SetupError::private_key);
}
