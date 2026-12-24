// Domain: service-connection
// 受付台帳を載せた Server と、確かめ直しをする ChainClient を、実際の接続でつなぐ。
#include "lapilli/service/chain_client.hpp"
#include "lapilli/service/chain_service.hpp"
#include "server_fixture.hpp"

#include <lapilli/test/check.hpp>

#include <chrono>
#include <condition_variable>
#include <deque>
#include <span>

using namespace lapilli::service;
using namespace lapilli::service::test;
using namespace std::chrono_literals;
using namespace std::string_literals;
using portus::ChainChange;
using portus::ChainKey;
using portus::ChainTree;
using portus::Json;

namespace {

constexpr std::uint16_t kScene = 0x7f10;
const ChainKey kKey{.service = "caller", .chain = "c-81", .call = "1"};

/** 来た順に 1 行ずつ残し、来るまで待つ。 */
class Notes {
public:
    void add(std::string line) {
        const std::lock_guard lock(mutex_);
        lines_.push_back(std::move(line));
        changed_.notify_all();
    }
    std::string next() {
        std::unique_lock lock(mutex_);
        if (!changed_.wait_for(lock, 20s, [this] { return !lines_.empty(); })) return "nothing";
        auto out = std::move(lines_.front());
        lines_.pop_front();
        return out;
    }
    /** 頭がその文字列の行まで読み進める。 */
    std::string until(const std::string& start) {
        for (;;) {
            auto line = next();
            if (line == "nothing" || line.starts_with(start)) return line;
        }
    }
    bool quiet() {
        const std::lock_guard lock(mutex_);
        return lines_.empty();
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<std::string> lines_;
};

portus::ChainOperation declared() {
    portus::ChainOperation out;
    out.operation = kScene;
    out.root_name = "scene-structure";
    out.wait_ms = 100;
    out.timeout_ms = 60000;
    out.cancellable = true;
    out.read_only = true;
    return out;
}

portus::UnitSpec running(std::string name) {
    portus::UnitSpec out;
    out.name = std::move(name);
    out.start = true;
    return out;
}

/** 受け側ひとそろい。begin は根を始めて、単位 1.1 を動かすだけ。残りは試験が advance で進める。 */
struct Provider {
    Notes notes;
    std::atomic<bool> accepts_caller = true;
    std::atomic<bool> subject_valid = true;
    ChainServiceOptions options;
    portus::ChainOperation declaration = declared();
    std::function<std::optional<Refusal>(const Request&)> check;
    std::function<void(const ChainKey&, const Request&)> begin;
    std::unique_ptr<ChainService> chains;
    Station station;
    std::uint16_t port = 0;

    Provider() {
        options.max_frame_length = 65536;
        options.stop = [this](const ChainKey& key, std::span<const std::string> units) {
            for (const auto& unit : units) notes.add("stop " + key.chain + " " + unit);
        };
        begin = [this](const ChainKey& key, const Request&) {
            chains->advance(key, [&key](ChainTree& tree, std::int64_t now) {
                LAPILLI_CHECK(tree.start(key.call, now) == ChainChange::ok);
                LAPILLI_CHECK(tree.add(key.call, running("work"), now).change == ChainChange::ok);
            });
            notes.add("begin " + key.chain);
        };
    }
    std::uint16_t open() {
        chains = std::make_unique<ChainService>(options);
        for (auto& operation : chains->operations({{.declaration = declaration, .errors = kErrors, .not_compared = {}, .check = check, .begin = begin}})) station.options.operations.push_back(std::move(operation));
        station.options.peer_check = [this, known = station.options.peer_check](const PeerCertificate& certificate) { return accepts_caller ? known(certificate) : std::nullopt; };
        port = station.open();
        return port;
    }
    /** 張ってある接続を切り、また受け付ける。 */
    void cut() {
        accepts_caller = false;
        station.server->recheck_peers();
        station.server->recheck_peers();
        std::this_thread::sleep_for(50ms);
        accepts_caller = true;
    }
    void add(const std::string& name, const ChainKey& key = kKey) {
        LAPILLI_CHECK(chains->advance(key, [&](ChainTree& tree, std::int64_t now) { LAPILLI_CHECK(tree.add(key.call, running(name), now).change == ChainChange::ok); }));
    }
    void done(const std::string& unit, const ChainKey& key = kKey) {
        LAPILLI_CHECK(chains->advance(key, [&](ChainTree& tree, std::int64_t now) {
            LAPILLI_CHECK(tree.set_result(unit, Json::object({{"by", unit}})) == ChainChange::ok);
            LAPILLI_CHECK(tree.finish(unit, now) == ChainChange::ok);
        }));
    }
    void finish(const ChainKey& key = kKey, const Json& data = Json::object({{"scenes", 5}})) {
        LAPILLI_CHECK(chains->advance(key, [&](ChainTree& tree, std::int64_t now) {
            LAPILLI_CHECK(tree.set_data(data, now) == ChainChange::ok);
            LAPILLI_CHECK(tree.finish(key.call, now) == ChainChange::ok);
        }));
    }
    ~Provider() {
        if (station.server) station.server->stop();
    }
};

std::unique_ptr<Client> dial_provider(std::uint16_t port) {
    ClientOptions options;
    options.host = "127.0.0.1";
    options.port = port;
    options.identity = caller_identity();
    options.peer_check = registered({{key_of(server_identity()), "provider"}});
    options.service = "provider";
    options.connection.max_frame_length = 65536;
    return std::move(Client::create(std::move(options)).client);
}

ChainRequest scene_request(std::string subject = {}) {
    ChainRequest out;
    out.operation = kScene;
    out.params = Json::object({{"scene", "s1"}});
    out.context.chain = kKey.chain;
    out.timing = {.wait_ms = 100, .timeout_ms = 60000, .margin_ms = 5000};
    out.credentials = [subject](std::uint16_t) { return ChainCredentials{.service_auth = kServiceSecret, .subject_auth = subject}; };
    return out;
}

std::string line_of(const portus::ChainCall& call) {
    std::string out;
    for (const auto& [unit, row] : call.units()) out += " " + unit + "=" + portus::to_string(row.status);
    return out;
}
ChainEvents told(Notes& notes) {
    return {.advanced = [&notes](const portus::ChainCall& call) { notes.add("advanced" + line_of(call)); },
            .ended = [&notes](const portus::ChainCall& call, ChainEnd end, const std::optional<Refused>& refused) {
                notes.add("ended " + std::string(to_string(end)) + " " + portus::to_string(call.state()) + (refused ? " " + std::to_string(refused->code) : "") + (call.data() ? " " + call.data()->dump() : ""));
            },
            .cancel_answered = [&notes](const std::optional<portus::CancelChainReply>& reply, const std::optional<Refused>& refused) {
                notes.add("cancel " + (reply ? std::string(portus::to_string(reply->disposition)) : "refused " + std::to_string(refused->code)));
            }};
}
ChainClientOptions quick() { return {.first_retry_ms = 20, .longest_retry_ms = 200, .give_up_ms = 60000, .now_ms = {}}; }

} // namespace

LAPILLI_TEST("a chain that ends in time is answered once") {
    Provider provider;
    provider.declaration.wait_ms = 10000;
    provider.begin = [&provider](const ChainKey& key, const Request& request) {
        provider.chains->advance(key, [&](ChainTree& tree, std::int64_t now) {
            (void)tree.start(key.call, now);
            (void)tree.set_data(Json::object({{"scene", request.params.at("scene")}}), now);
            (void)tree.finish(key.call, now);
        });
    };
    Notes notes;
    const auto client = dial_provider(provider.open());
    ChainClient chains(*client, quick());
    chains.start(scene_request(), told(notes));
    LAPILLI_CHECK_EQ(notes.next(), "advanced 1=succeeded"s);
    LAPILLI_CHECK_EQ(notes.next(), "ended finished succeeded {\"scene\":\"s1\"}"s);
    client->stop();
    LAPILLI_CHECK(notes.quiet());
}

LAPILLI_TEST("a chain over its wait time answers pending, and the rest is pushed") {
    Provider provider;
    Notes notes;
    const auto client = dial_provider(provider.open());
    ChainClient chains(*client, quick());
    chains.start(scene_request(), told(notes));
    LAPILLI_CHECK_EQ(notes.next(), "advanced 1=running 1.1=running"s);
    provider.done("1.1");
    LAPILLI_CHECK_EQ(notes.next(), "advanced 1=running 1.1=succeeded"s);
    provider.add("details");  // 開始だけの変化も、少し遅れて届く
    LAPILLI_CHECK_EQ(notes.next(), "advanced 1=running 1.1=succeeded 1.2=running"s);
    provider.done("1.2");
    provider.finish();
    LAPILLI_CHECK(notes.until("ended") == "ended finished succeeded {\"scenes\":5}");
    LAPILLI_CHECK(!provider.chains->advance({.service = "caller", .chain = "c-0", .call = "1"}, [](ChainTree&, std::int64_t) {}));
}

LAPILLI_TEST("after a cut the client reads the rest of the chain, and nothing runs twice") {
    Provider provider;
    Notes notes;
    const auto client = dial_provider(provider.open());
    ChainClient chains(*client, quick());
    chains.start(scene_request(), told(notes));
    LAPILLI_CHECK_EQ(notes.next(), "advanced 1=running 1.1=running"s);
    LAPILLI_CHECK_EQ(provider.notes.next(), "begin c-81"s);
    for (int round = 2; round < 5; ++round) {
        provider.cut();
        provider.done("1." + std::to_string(round - 1));
        provider.add("more");
        const auto running_now = "1." + std::to_string(round) + "=running";
        for (auto line = notes.next(); !line.ends_with(running_now); line = notes.next()) LAPILLI_CHECK(line.starts_with("advanced"));
    }
    provider.done("1.4");
    provider.finish();
    LAPILLI_CHECK(notes.until("ended") == "ended finished succeeded {\"scenes\":5}");
    LAPILLI_CHECK(provider.notes.quiet());
}

LAPILLI_TEST("the same request joins the running chain, and other content is a conflict") {
    Provider provider;
    Notes first;
    Notes second;
    Notes other;
    const auto port = provider.open();
    const auto client = dial_provider(port);
    ChainClient chains(*client, quick());
    chains.start(scene_request(), told(first));
    LAPILLI_CHECK_EQ(first.next(), "advanced 1=running 1.1=running"s);
    chains.start(scene_request(), told(second));
    LAPILLI_CHECK_EQ(second.next(), "advanced 1=running 1.1=running"s);
    auto changed = scene_request();
    changed.params = Json::object({{"scene", "s2"}});
    chains.start(std::move(changed), told(other));
    LAPILLI_CHECK_EQ(other.next(), "ended refused pending 1029"s);  // CHAIN_CONFLICT
    provider.done("1.1");
    provider.finish();
    LAPILLI_CHECK(second.until("ended") == "ended finished succeeded {\"scenes\":5}");
    LAPILLI_CHECK_EQ(provider.notes.next(), "begin c-81"s);
    LAPILLI_CHECK(provider.notes.quiet());
}

LAPILLI_TEST("what the service does not allow is refused before anything starts") {
    Provider provider;
    provider.check = [](const Request& request) -> std::optional<Refusal> {
        if (request.params.at("scene").as_string() == "secret") return Refusal{.code = 0x7f09, .message = "no"};
        return std::nullopt;
    };
    Notes notes;
    const auto client = dial_provider(provider.open());
    ChainClient chains(*client, quick());
    auto refused = scene_request();
    refused.params = Json::object({{"scene", "secret"}});
    chains.start(std::move(refused), told(notes));
    LAPILLI_CHECK_EQ(notes.next(), "ended refused pending 32521"s);
    const auto raw = client->call({.operation = kScene, .contract_version = 1, .service_auth = kServiceSecret, .subject_auth = {}, .params = cbor(Json::object({{"scene", "s1"}}))}, 10s);
    LAPILLI_CHECK(raw.refused && raw.refused->code == 0x0403);  // ctx が無い
    LAPILLI_CHECK(provider.notes.quiet());
}

LAPILLI_TEST("ReadChain and CancelChain do not tell others that a chain exists") {
    Provider provider;
    Notes notes;
    const auto client = dial_provider(provider.open());
    ChainClient chains(*client, quick());
    chains.start(scene_request(kPersonSecret), told(notes));
    LAPILLI_CHECK_EQ(notes.next(), "advanced 1=running 1.1=running"s);
    const auto ask_code = [&](std::uint16_t operation, const Json& params) {
        const auto answer = client->call({.operation = operation, .contract_version = 1, .service_auth = kServiceSecret, .subject_auth = {}, .params = cbor(params)}, 10s);
        return answer.refused ? answer.refused->code : 0;
    };
    // 同じサービスでも、利用者が違う
    LAPILLI_CHECK_EQ(ask_code(0x0401, Json::object({{"chain", "c-81"}, {"call", "1"}, {"afterSeq", 0}})), 0x0407);
    LAPILLI_CHECK_EQ(ask_code(0x0402, Json::object({{"chain", "c-81"}, {"call", "1"}, {"cancelId", "x"}, {"reason", "stop"}})), 0x0407);
    LAPILLI_CHECK_EQ(ask_code(0x0401, Json::object({{"chain", "c-81"}})), 0x0403);
    LAPILLI_CHECK_EQ(ask_code(0x0402, Json::object()), 0x0403);
    provider.done("1.1");
    provider.finish();
    LAPILLI_CHECK(notes.until("ended") == "ended finished succeeded {\"scenes\":5}");
}

LAPILLI_TEST("a cancel reaches the work, and the chain ends when it has stopped") {
    Provider provider;
    Notes notes;
    const auto client = dial_provider(provider.open());
    ChainClient chains(*client, quick());
    ChainClient::Id id = 0;
    std::atomic<bool> asked = false;
    std::mutex ready;
    auto events = told(notes);
    // ChainEvents の中から頼んでもよい
    events.advanced = [&](const portus::ChainCall&) {
        if (asked.exchange(true)) return;
        const std::lock_guard lock(ready);  // start が番号を返す前に呼ばれることがある
        chains.cancel(id, "user-request");
    };
    {
        const std::lock_guard lock(ready);
        id = chains.start(scene_request(), std::move(events));
    }
    LAPILLI_CHECK_EQ(notes.next(), "cancel requested"s);
    LAPILLI_CHECK_EQ(provider.notes.next(), "begin c-81"s);
    LAPILLI_CHECK_EQ(provider.notes.next(), "stop c-81 1.1"s);
    LAPILLI_CHECK_EQ(provider.notes.next(), "stop c-81 1"s);
    provider.chains->advance(kKey, [](ChainTree& tree, std::int64_t now) {
        LAPILLI_CHECK(tree.confirm_cancelled("1.1", portus::UnitEffect::none, now) == ChainChange::ok);
        LAPILLI_CHECK(tree.confirm_cancelled("1", portus::UnitEffect::none, now) == ChainChange::ok);
    });
    LAPILLI_CHECK_EQ(notes.next(), "ended finished cancelled"s);
}

LAPILLI_TEST("an envelope over one frame is sent in pieces") {
    Provider provider;
    Notes notes;
    const auto client = dial_provider(provider.open());
    ChainClient chains(*client, quick());
    chains.start(scene_request(), told(notes));
    LAPILLI_CHECK_EQ(notes.next(), "advanced 1=running 1.1=running"s);
    provider.chains->advance(kKey, [](ChainTree& tree, std::int64_t now) {
        for (int n = 0; n < 20; ++n) {
            const auto added = tree.add("1", running("part"), now);
            LAPILLI_CHECK(tree.set_result(added.unit, Json::object({{"pad", std::string(15000, 'x')}})) == ChainChange::ok);
            LAPILLI_CHECK(tree.finish(added.unit, now) == ChainChange::ok);
        }
    });
    provider.done("1.1");
    provider.finish();
    const auto last = [&] {
        std::string previous;
        for (auto line = notes.next();; line = notes.next()) {
            if (line.starts_with("ended") || line == "nothing") return previous + " / " + line;
            previous = line;
        }
    }();
    LAPILLI_CHECK(last.contains("1.21=succeeded") && last.ends_with("ended finished succeeded {\"scenes\":5}"));

    // 終わった後に全部を読み直しても、分けて届く
    Notes again;
    const auto other = dial_provider(provider.port);
    ChainClient late(*other, quick());
    late.start(scene_request(), told(again));
    LAPILLI_CHECK(again.until("ended") == "ended finished succeeded {\"scenes\":5}");
}

LAPILLI_TEST("a revoked user gets the end of the chain and nothing else") {
    Provider provider;
    provider.options.host.subject_valid = [&provider](const std::string&) { return provider.subject_valid.load(); };
    Notes notes;
    const auto client = dial_provider(provider.open());
    ChainClient chains(*client, quick());
    chains.start(scene_request(kPersonSecret), told(notes));
    LAPILLI_CHECK_EQ(notes.next(), "advanced 1=running 1.1=running"s);
    provider.subject_valid = false;
    provider.chains->revoke_subject("person-1");
    LAPILLI_CHECK_EQ(provider.notes.next(), "begin c-81"s);
    LAPILLI_CHECK_EQ(provider.notes.next(), "stop c-81 1.1"s);
    provider.chains->advance(kKey, [](ChainTree& tree, std::int64_t now) {
        LAPILLI_CHECK(tree.set_result("1.1", Json::object({{"private", true}})) == ChainChange::ok);
        (void)tree.confirm_cancelled("1.1", portus::UnitEffect::none, now);
        (void)tree.confirm_cancelled("1", portus::UnitEffect::none, now);
    });
    LAPILLI_CHECK_EQ(notes.next(), "advanced 1=failed 1.1=running"s);
    LAPILLI_CHECK_EQ(notes.next(), "ended finished failed"s);
}

LAPILLI_TEST("a durable chain is saved before it is told, and a failed save is tried again") {
    std::mutex mutex;
    std::vector<portus::ChainRecord> saved;
    std::atomic<bool> works = false;
    std::atomic<int> tries = 0;
    Notes notes;
    portus::ChainRecord last;
    {
        Provider provider;
        provider.declaration.durable = true;
        provider.options.save = [&](const portus::ChainRecord& record) {
            tries += 1;
            if (!works) return false;
            const std::lock_guard lock(mutex);
            saved.push_back(record);
            return true;
        };
        const auto client = dial_provider(provider.open());
        ChainClient chains(*client, quick());
        auto request = scene_request();
        request.durable = true;
        const auto id = chains.start(std::move(request), told(notes));
        while (tries == 0) std::this_thread::sleep_for(1ms);
        std::this_thread::sleep_for(200ms);  // 規定時間は過ぎたが、まだ何も書けていない
        LAPILLI_CHECK(notes.quiet());
        works = true;
        LAPILLI_CHECK_EQ(notes.next(), "advanced 1=running 1.1=running"s);
        chains.cancel(id, "user-request");
        LAPILLI_CHECK(notes.until("cancel") == "cancel requested");
        const std::lock_guard lock(mutex);
        last = saved.back();
        LAPILLI_CHECK(!last.cancel_id.empty());
    }
    // 再起動の後は、途中だったチェーンを interrupted で終えて、読み直しに答える
    Provider restarted;
    restarted.declaration.durable = true;
    restarted.options.save = [](const portus::ChainRecord&) { return true; };
    const auto port = restarted.open();
    LAPILLI_CHECK(restarted.chains->restore(last, restarted.declaration));
    LAPILLI_CHECK(!restarted.chains->restore(last, restarted.declaration));
    Notes after;
    const auto client = dial_provider(port);
    ChainClient chains(*client, quick());
    chains.start(scene_request(), told(after));
    LAPILLI_CHECK(after.until("ended").starts_with("ended finished failed"));
    LAPILLI_CHECK(restarted.notes.quiet());
}

LAPILLI_TEST("a chain lost in a restart is unknown, and is not run again on its own") {
    Notes notes;
    auto first = std::make_unique<Provider>();
    const auto port = first->open();
    const auto client = dial_provider(port);
    ChainClient chains(*client, quick());
    chains.start(scene_request(), told(notes));
    LAPILLI_CHECK_EQ(notes.next(), "advanced 1=running 1.1=running"s);
    first.reset();
    Provider second;
    second.station.options.port = port;
    second.open();
    LAPILLI_CHECK_EQ(notes.next(), "ended unknown pending 1031"s);  // CHAIN_NOT_FOUND
    LAPILLI_CHECK(second.notes.quiet());
}

LAPILLI_TEST("a request that never left is sent once the service is up") {
    std::uint16_t port = 0;
    {
        const RawServer gone({.identity = &server_identity()});
        port = gone.port();
    }
    Notes notes;
    const auto client = dial_provider(port);
    ChainClient chains(*client, quick());
    chains.start(scene_request(), told(notes));
    std::this_thread::sleep_for(100ms);
    LAPILLI_CHECK(notes.quiet());
    Provider provider;
    provider.station.options.port = port;
    provider.open();
    LAPILLI_CHECK_EQ(notes.next(), "advanced 1=running 1.1=running"s);

    // 期限までに届かなければ、副作用は無いと分かる
    Notes never;
    const auto nowhere = dial_provider(port == 1 ? 2 : 1);
    ChainClient lost(*nowhere, {.first_retry_ms = 20, .longest_retry_ms = 50, .give_up_ms = 200, .now_ms = {}});
    auto request = scene_request();
    request.timing = {.wait_ms = 50, .timeout_ms = 100, .margin_ms = 50};
    lost.start(std::move(request), told(never));
    LAPILLI_CHECK_EQ(never.next(), "ended not_sent pending"s);
}

LAPILLI_TEST("a chain past its deadline is told as timed out") {
    Provider provider;
    provider.declaration.timeout_ms = 400;
    Notes notes;
    const auto client = dial_provider(provider.open());
    ChainClient chains(*client, quick());
    chains.start(scene_request(), told(notes));
    LAPILLI_CHECK_EQ(notes.next(), "advanced 1=running 1.1=running"s);
    LAPILLI_CHECK(notes.until("ended") == "ended finished timed_out");
}

LAPILLI_TEST("a begin that throws ends the chain instead of leaving it to time out") {
    Provider provider;
    provider.begin = [](const ChainKey&, const Request&) { throw std::runtime_error("SECRET"); };
    Notes notes;
    const auto client = dial_provider(provider.open());
    ChainClient chains(*client, quick());
    chains.start(scene_request(), told(notes));
    LAPILLI_CHECK(notes.until("ended") == "ended finished failed");
}

LAPILLI_TEST("a forgotten chain says nothing more, and the work goes on") {
    Provider provider;
    Notes notes;
    const auto client = dial_provider(provider.open());
    ChainClient chains(*client, quick());
    const auto id = chains.start(scene_request(), told(notes));
    LAPILLI_CHECK_EQ(notes.next(), "advanced 1=running 1.1=running"s);
    chains.forget(id);
    provider.done("1.1");
    provider.finish();
    Notes again;
    chains.start(scene_request(), told(again));
    LAPILLI_CHECK(again.until("ended") == "ended finished succeeded {\"scenes\":5}");
    LAPILLI_CHECK(notes.quiet());
}

LAPILLI_TEST("a provider that breaks the contract is given up on") {
    RawServer server({.identity = &server_identity()});
    std::atomic<int> asked = 0;
    std::thread script([&] {
        for (int round = 0; round < 3; ++round) {
            const auto connection = server.accept();
            const auto request = connection->receive();
            asked += 1;
            connection->send(Kind::response, request->request_id, cbor(Json::object({{"not", "an envelope"}})));
            (void)connection->receive();
        }
    });
    Notes notes;
    const auto client = dial_provider(server.port());
    ChainClient chains(*client, quick());
    chains.start(scene_request(), told(notes));
    LAPILLI_CHECK_EQ(notes.next(), "ended unknown pending"s);
    script.join();
    LAPILLI_CHECK_EQ(asked.load(), 3);
}

LAPILLI_TEST("a durable operation without a store does not start") {
    Provider provider;
    provider.declaration.durable = true;
    provider.chains = std::make_unique<ChainService>(provider.options);
    provider.station.options.operations = provider.chains->operations({{.declaration = provider.declaration, .errors = kErrors, .not_compared = {}, .check = {}, .begin = provider.begin}});
    LAPILLI_CHECK(Server::start(provider.station.options).error == SetupError::operations);
}
