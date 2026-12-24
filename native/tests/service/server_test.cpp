// Domain: service-connection
#include "server_fixture.hpp"

#include <lapilli/test/check.hpp>

#include <chrono>
#include <deque>
#include <future>
#include <latch>
#include <thread>

using namespace lapilli::service;
using namespace lapilli::service::test;
using namespace std::chrono_literals;
using namespace std::string_literals;
using portus::Json;

namespace {

/** 相手が切るまで待つ。切れなければ試験の時間切れで落ちる。 */
bool cut(RawPeer& peer) {
    while (peer.receive()) continue;
    return true;
}

/** 渡した順に続きを出す source。 */
struct Feed {
    std::mutex mutex;
    std::deque<Push> pushes;
    void add(const Json& body, bool last = false) {
        const std::lock_guard lock(mutex);
        pushes.push_back({.body = cbor(body), .last = last});
    }
    std::optional<Push> next() {
        const std::lock_guard lock(mutex);
        if (pushes.empty()) return std::nullopt;
        auto out = std::move(pushes.front());
        pushes.pop_front();
        return out;
    }
};

/** pending と答えて Reply を外へ渡すハンドラ。 */
std::function<void(Request&&, Reply)> later(const std::shared_ptr<Feed>& feed, std::promise<Reply>& handed) {
    return [feed, &handed](Request&&, const Reply& reply) {
        reply.pending(cbor(Json::object({{"state", "pending"}})), [feed] { return feed->next(); });
        handed.set_value(reply);
    };
}

} // namespace

LAPILLI_TEST("a request reaches its handler with the verified caller and comes back") {
    std::promise<Request> seen;
    Station station;
    station.on(kWork, [&seen](Request&& request, const Reply& reply) {
        LAPILLI_CHECK(reply.finish(cbor(request.params)));
        LAPILLI_CHECK(!reply.finish("\xa0"));
        seen.set_value(std::move(request));
    });
    const auto peer = connect({.identity = &caller_identity()}, station.open());
    const auto params = cbor(Json::object({{"projectId", "demo"}}));
    peer->send(Kind::request, 7, request_body(kWork, params, kServiceSecret, kPersonSecret));
    const auto frame = peer->receive();
    LAPILLI_CHECK_EQ(outcome(frame), "response"s);
    LAPILLI_CHECK_EQ(frame->request_id, 7U);
    LAPILLI_CHECK_EQ(frame->body, params);
    const auto request = seen.get_future().get();
    LAPILLI_CHECK_EQ(request.caller.service, "caller"s);
    LAPILLI_CHECK(request.caller.subject == "person-1");
    LAPILLI_CHECK_EQ(request.operation, kWork);
    LAPILLI_CHECK_EQ(request.contract_version, std::uint16_t{1});
    LAPILLI_CHECK(request.received_at <= std::chrono::steady_clock::now());
}

LAPILLI_TEST("frame violations cut the connection and nothing else") {
    std::latch release(1);
    Station station;
    station.on(kWork, [&release](Request&& request, const Reply& reply) {
        release.wait();
        reply.finish(cbor(request.params));
    });
    const auto port = station.open();
    const auto healthy = connect({.identity = &caller_identity()}, port);
    LAPILLI_CHECK(healthy->alive());
    const std::vector<std::string> violations{
        "\x00\x01\x00\x01"s,  // 上限 65536 を超える
        "\x00\x00\x00\x04"s,
        "\x00\x00\x00\x05\x00"s,
        "\x00\x00\x00\x05\x07"s,
        frame_bytes(Kind::response, 1, "\xa0"),
        frame_bytes(Kind::error, 1, "\xa0"),
        frame_bytes(Kind::push, 1, "\xa0"),
        frame_bytes(Kind::request, 3, request_body(kWork)) + frame_bytes(Kind::request, 3, request_body(kWork)),
    };
    for (const auto& bytes : violations) {
        const auto peer = connect({.identity = &caller_identity()}, port);
        peer->send(bytes);
        LAPILLI_CHECK(!peer->receive());
    }
    release.count_down();
    LAPILLI_CHECK(healthy->alive());
}

LAPILLI_TEST("malformed requests are answered and the connection stays") {
    Station station;
    const auto peer = connect({.identity = &caller_identity()}, station.open());
    std::uint32_t id = 0;
    for (const auto& body : {"\x7f"s, "\x7f\x01\x00\x01\x00\x09"s + "abc", "\x7f\x01\x00\x01\x00\x01"s + "a\x00\x09"s}) LAPILLI_CHECK_EQ(ask(*peer, ++id, body), "malformed"s);
    LAPILLI_CHECK_EQ(station.verified.load(), 0);
    const std::vector<std::string> params{
        ""s,  // 何も無い
        "\xff"s,
        "\xa2\x61\x61\x01\x61\x61\x02"s,                        // 同じ key が二度
        "\xa1\x61\x61\xfb\x3f\xf0\x00\x00\x00\x00\x00\x00"s,  // 浮動小数
        "\xa1\x61\x61\x41\x00"s,                                 // byte string
        "\xa1\x61\x61\xc1\x00"s,                                 // tag
        "\xa0\x00"s,                                              // 後ろに余り
        "\x80"s,                                                  // map でない
    };
    for (const auto& bytes : params) LAPILLI_CHECK_EQ(ask(*peer, ++id, request_body(kEcho, bytes)), "malformed"s);
    LAPILLI_CHECK_EQ(station.handled.load(), 0);
    LAPILLI_CHECK_EQ(ask(*peer, ++id, request_body(kEcho)), "response"s);
}

LAPILLI_TEST("operation and version are judged before the credential") {
    Station station;
    const auto peer = connect({.identity = &caller_identity()}, station.open());
    LAPILLI_CHECK_EQ(ask(*peer, 1, request_body(0x0101, "\xff", "")), "unknown operation"s);
    LAPILLI_CHECK_EQ(ask(*peer, 2, request_body(kEcho, "\xff", "", "", 2)), "version"s);
    LAPILLI_CHECK_EQ(station.verified.load(), 0);
}

LAPILLI_TEST("every request is verified on its own, before its params are read") {
    Station station;
    const auto port = station.open();
    const auto peer = connect({.identity = &caller_identity()}, port);
    LAPILLI_CHECK_EQ(ask(*peer, 1, request_body(kEcho, "\xff", "wrong")), "unauthenticated"s);
    LAPILLI_CHECK_EQ(ask(*peer, 2, request_body(kEcho)), "response"s);
    LAPILLI_CHECK_EQ(ask(*peer, 3, request_body(kEcho, "\xa0", "")), "unauthenticated"s);
    LAPILLI_CHECK_EQ(ask(*peer, 4, request_body(kEcho, "\xa0", "wrong")), "unauthenticated"s);
    LAPILLI_CHECK_EQ(ask(*peer, 5, request_body(kEcho, "\xa0", "throw")), "unauthenticated"s);
    // 確かめられない本人の証明を、利用者のいない要求として通さない
    LAPILLI_CHECK_EQ(ask(*peer, 6, request_body(kEcho, "\xa0", kServiceSecret, "stale")), "unauthenticated"s);
    LAPILLI_CHECK_EQ(ask(*peer, 7, request_body(kEcho, "\xa0", kServiceSecret, kPersonSecret)), "response"s);
    // 別のサービスの鍵でつないで、caller の資格を出す
    const auto other = connect({.identity = &other_identity()}, port);
    LAPILLI_CHECK_EQ(ask(*other, 1, request_body(kEcho)), "unauthenticated"s);
    LAPILLI_CHECK_EQ(station.handled.load(), 2);
    station.server->stop();
    LAPILLI_CHECK(!station.text().contains("SECRET"));
}

LAPILLI_TEST("answers come back in any order, and a used requestId is free again") {
    std::latch second_done(1);
    Station station;
    station.on(kWork, [&](Request&& request, const Reply& reply) {
        if (request.params.at("n").as_number() == 1) second_done.wait();
        reply.finish(cbor(request.params));
    });
    const auto peer = connect({.identity = &caller_identity()}, station.open());
    peer->send(Kind::request, 1, request_body(kWork, cbor(Json::object({{"n", 1}}))));
    peer->send(Kind::request, 2, request_body(kWork, cbor(Json::object({{"n", 2}}))));
    LAPILLI_CHECK_EQ(peer->receive()->request_id, 2U);
    second_done.count_down();
    LAPILLI_CHECK_EQ(peer->receive()->request_id, 1U);
    LAPILLI_CHECK_EQ(ask(*peer, 2, request_body(kEcho)), "response"s);
}

LAPILLI_TEST("a pending answer is followed by its pushes, and its requestId stays in use until the last") {
    const auto feed = std::make_shared<Feed>();
    std::promise<Reply> handed;
    Station station;
    station.on(kWork, later(feed, handed));
    const auto port = station.open();
    const auto peer = connect({.identity = &caller_identity()}, port);
    LAPILLI_CHECK_EQ(ask(*peer, 5, request_body(kWork)), "response"s);
    const auto reply = handed.get_future().get();
    LAPILLI_CHECK(reply.open());
    LAPILLI_CHECK(!reply.finish("\xa0"));
    // 待つ間も、ほかの要求は通る
    LAPILLI_CHECK_EQ(ask(*peer, 6, request_body(kEcho)), "response"s);

    feed->add(Json::object({{"seq", 2}}));
    feed->add(Json::object({{"seq", 3}}));
    reply.wake();
    for (const int seq : {2, 3}) {
        const auto push = peer->receive();
        LAPILLI_CHECK(push->kind == Kind::push && push->request_id == 5);
        LAPILLI_CHECK(json(push->body).at("seq").as_number() == seq);
    }
    feed->add(Json::object({{"seq", 4}}), true);
    feed->add(Json::object({{"seq", 5}}));
    reply.wake();
    LAPILLI_CHECK(json(peer->receive()->body).at("seq").as_number() == 4);
    // 最後の後は送らず、番号が空く
    LAPILLI_CHECK_EQ(ask(*peer, 5, request_body(kEcho)), "response"s);
    LAPILLI_CHECK(!reply.open());

    std::promise<Reply> again;
    handed = std::move(again);
    LAPILLI_CHECK_EQ(ask(*peer, 8, request_body(kWork)), "response"s);
    const auto held = handed.get_future().get();
    peer->send(Kind::request, 8, request_body(kEcho));
    while (const auto frame = peer->receive()) LAPILLI_CHECK(frame->kind == Kind::push);
    // 相手が切断を見るのは、server が要求を閉じるより早いことがある
    for (int wait = 0; held.open() && wait < 5000; ++wait) std::this_thread::sleep_for(1ms);
    LAPILLI_CHECK(!held.open());
}

LAPILLI_TEST("changes made before the pending answer goes out are not lost") {
    const auto feed = std::make_shared<Feed>();
    feed->add(Json::object({{"seq", 1}}), true);
    std::promise<Reply> handed;
    Station station;
    station.on(kWork, later(feed, handed));
    const auto peer = connect({.identity = &caller_identity()}, station.open());
    LAPILLI_CHECK_EQ(ask(*peer, 1, request_body(kWork)), "response"s);
    const auto held = handed.get_future().get();  // 誰も wake を呼んでいない
    LAPILLI_CHECK_EQ(outcome(peer->receive()), "push"s);
}

LAPILLI_TEST("release stops the pushes and frees the requestId") {
    const auto feed = std::make_shared<Feed>();
    std::promise<Reply> handed;
    Station station;
    station.on(kWork, later(feed, handed));
    const auto peer = connect({.identity = &caller_identity()}, station.open());
    LAPILLI_CHECK_EQ(ask(*peer, 1, request_body(kWork)), "response"s);
    const auto reply = handed.get_future().get();
    reply.release();
    // release は I/O の糸で効く。効く前に足した続きは送られうるので、往復で効いたことを確かめてから足す
    LAPILLI_CHECK_EQ(ask(*peer, 2, request_body(kEcho)), "response"s);
    feed->add(Json::object());
    reply.wake();
    LAPILLI_CHECK_EQ(ask(*peer, 1, request_body(kEcho)), "response"s);
    LAPILLI_CHECK(!reply.open());
}

LAPILLI_TEST("a slow reader gets the latest state instead of a queue of old ones") {
    std::atomic<int> state = 0;
    std::atomic<int> taken = 0;
    std::promise<Reply> handed;
    Station station;
    station.on(kWork, [&](Request&&, const Reply& reply) {
        reply.pending("\xa0", [&, last = 0]() mutable -> std::optional<Push> {
            const int now = state;
            if (now == last) return std::nullopt;
            last = now;
            taken += 1;
            return Push{.body = cbor(Json::object({{"n", now}, {"pad", std::string(60000, 'x')}})), .last = now == 2000};
        });
        handed.set_value(reply);
    });
    const auto peer = connect({.identity = &caller_identity()}, station.open());
    LAPILLI_CHECK_EQ(ask(*peer, 1, request_body(kWork)), "response"s);
    const auto reply = handed.get_future().get();
    for (int n = 1; n <= 2000; ++n) {
        state = n;
        reply.wake();
        if (n % 100 == 0) std::this_thread::sleep_for(1ms);
    }
    int seen = 0;
    int count = 0;
    while (seen != 2000) {
        const auto push = peer->receive();
        const int n = static_cast<int>(json(push->body).at("n").as_number());
        LAPILLI_CHECK(n > seen);
        seen = n;
        ++count;
    }
    LAPILLI_CHECK_EQ(count, taken.load());
    LAPILLI_CHECK(count < 2000);
    LAPILLI_CHECK(peer->alive());
}

LAPILLI_TEST("a handler that drops its reply or throws is answered for") {
    Station station;
    station.on(kWork, [](Request&& request, const Reply&) {
        if (request.params.find("throw") != nullptr) throw std::runtime_error("SECRET");
    });
    const auto peer = connect({.identity = &caller_identity()}, station.open());
    LAPILLI_CHECK_EQ(ask(*peer, 1, request_body(kWork)), "unavailable"s);
    LAPILLI_CHECK_EQ(ask(*peer, 2, request_body(kWork, cbor(Json::object({{"throw", true}})))), "unavailable"s);
    LAPILLI_CHECK(peer->alive());
    station.server->stop();
    LAPILLI_CHECK(!station.text().contains("SECRET"));
}

LAPILLI_TEST("a refusal carries its code, message and diagnostics") {
    Station station;
    station.on(kWork, [](Request&& request, const Reply& reply) {
        if (request.params.find("zero") != nullptr) return void(reply.refuse({.code = 0}));
        reply.refuse({.code = 0x0405, .retryable = true, .message = "競合", .diagnostics = cbor(Json::array({"why"}))});
    });
    const auto peer = connect({.identity = &caller_identity()}, station.open());
    peer->send(Kind::request, 1, request_body(kWork));
    const auto frame = peer->receive();
    const auto error = portus::decode_service_error(frame->body);
    LAPILLI_CHECK(error && error->code == 0x0405 && error->retryable && error->message == "競合");
    LAPILLI_CHECK(json(error->diagnostics) == Json::array({"why"}));
    LAPILLI_CHECK_EQ(ask(*peer, 2, request_body(kWork, cbor(Json::object({{"zero", true}})))), "unavailable"s);
}

LAPILLI_TEST("an answer over the frame limit becomes an error, not a broken frame") {
    Station station;
    station.on(kWork, [](Request&& request, const Reply& reply) {
        const auto size = static_cast<std::size_t>(request.params.at("size").as_number());
        reply.finish(std::string(size, '\xa0'));
    });
    const auto peer = connect({.identity = &caller_identity()}, station.open());
    const auto sized = [](int size) { return request_body(kWork, cbor(Json::object({{"size", size}}))); };
    LAPILLI_CHECK_EQ(ask(*peer, 1, sized(65531)), "response"s);  // kind と requestId を足してちょうど上限
    LAPILLI_CHECK_EQ(ask(*peer, 2, sized(65532)), "unavailable"s);
    LAPILLI_CHECK(peer->alive());
}

LAPILLI_TEST("requests over the limit of one connection get busy") {
    std::latch release(1);
    Station station;
    station.options.max_unanswered = 2;
    station.on(kWork, [&release](Request&&, const Reply& reply) {
        release.wait();
        reply.finish("\xa0");
    });
    const auto port = station.open();
    const auto peer = connect({.identity = &caller_identity()}, port);
    peer->send(Kind::request, 1, request_body(kWork));
    peer->send(Kind::request, 2, request_body(kWork));
    LAPILLI_CHECK_EQ(ask(*peer, 3, request_body(kWork)), "busy"s);
    const auto other = connect({.identity = &caller_identity()}, port);
    LAPILLI_CHECK_EQ(ask(*other, 1, request_body(kEcho)), "response"s);
    release.count_down();
    LAPILLI_CHECK_EQ(outcome(peer->receive()), "response"s);
    LAPILLI_CHECK_EQ(outcome(peer->receive()), "response"s);
    LAPILLI_CHECK_EQ(ask(*peer, 3, request_body(kWork)), "response"s);
}

LAPILLI_TEST("a peer that sends but never reads is cut") {
    Station station;
    station.options.max_unanswered = 100000;
    station.options.connection.max_buffered = 262144;
    // 小さい要求に大きい応答を返させ続ける
    station.on(kWork, [body = cbor(Json::object({{"pad", std::string(60000, 'x')}}))](Request&&, const Reply& reply) { reply.finish(body); });
    const auto peer = connect({.identity = &caller_identity()}, station.open());
    std::uint32_t id = 0;
    bool sent = true;
    while (sent && id < 20000) sent = peer->send(Kind::request, ++id, request_body(kWork));
    LAPILLI_CHECK(!sent);
    station.server->stop();
    LAPILLI_CHECK(station.text().contains("相手が読まない"));
}

LAPILLI_TEST("a quiet connection is pinged, and cut when no pong comes") {
    Station station;
    station.options.connection.ping_interval = 100ms;
    station.options.connection.pong_timeout = 300ms;
    const auto peer = connect({.identity = &caller_identity()}, station.open());
    for (int round = 0; round < 3; ++round) {
        const auto ping = peer->receive();
        LAPILLI_CHECK(ping && ping->kind == Kind::ping && ping->body.empty());
        peer->send(Kind::pong, ping->request_id);
    }
    const auto last = peer->receive();
    LAPILLI_CHECK(last && last->kind == Kind::ping);
    peer->send(Kind::pong, last->request_id + 1);  // 違う番号は返事に数えない
    LAPILLI_CHECK(!peer->receive());
}

LAPILLI_TEST("the end of a connection does not stop the work, and its reply is closed") {
    std::latch started(1);
    std::latch cut_off(1);
    std::promise<bool> after;
    Station station;
    station.on(kWork, [&](Request&&, const Reply& reply) {
        started.count_down();
        cut_off.wait();
        for (int i = 0; i < 2000 && reply.open(); ++i) std::this_thread::sleep_for(1ms);
        after.set_value(reply.open() || reply.finish("\xa0"));
    });
    auto peer = connect({.identity = &caller_identity()}, station.open());
    peer->send(Kind::request, 1, request_body(kWork));
    started.wait();
    peer.reset();
    cut_off.count_down();
    LAPILLI_CHECK(!after.get_future().get());
}

LAPILLI_TEST("a reply kept past the server is harmless") {
    std::optional<Reply> kept;
    const auto feed = std::make_shared<Feed>();
    {
        std::promise<Reply> handed;
        Station station;
        station.on(kWork, later(feed, handed));
        const auto peer = connect({.identity = &caller_identity()}, station.open());
        LAPILLI_CHECK_EQ(ask(*peer, 1, request_body(kWork)), "response"s);
        kept = handed.get_future().get();
        station.server->stop();
        station.server->stop();
        LAPILLI_CHECK(cut(*peer));
    }
    kept->wake();
    kept->release();
    LAPILLI_CHECK(!kept->open() && !kept->finish("\xa0"));
    kept.reset();
}

LAPILLI_TEST("stopping waits for the running handlers") {
    std::latch started(1);
    std::atomic<bool> finished = false;
    Station station;
    station.on(kWork, [&](Request&&, const Reply& reply) {
        started.count_down();
        std::this_thread::sleep_for(100ms);
        finished = true;
        reply.finish("\xa0");
    });
    const auto peer = connect({.identity = &caller_identity()}, station.open());
    peer->send(Kind::request, 1, request_body(kWork));
    started.wait();
    station.server->stop();
    LAPILLI_CHECK(finished);
}

LAPILLI_TEST("a source that throws cuts the connection so that the peer reads the chain again") {
    std::atomic<bool> broken = false;
    std::promise<Reply> handed;
    Station station;
    station.on(kWork, [&](Request&&, const Reply& reply) {
        reply.pending("\xa0", [&broken]() -> std::optional<Push> {
            if (broken) throw std::runtime_error("SECRET");
            return std::nullopt;
        });
        handed.set_value(reply);
    });
    const auto peer = connect({.identity = &caller_identity()}, station.open());
    LAPILLI_CHECK_EQ(ask(*peer, 1, request_body(kWork)), "response"s);
    broken = true;
    handed.get_future().get().wake();
    LAPILLI_CHECK(cut(*peer));
    station.server->stop();
    LAPILLI_CHECK(!station.text().contains("SECRET"));
}
