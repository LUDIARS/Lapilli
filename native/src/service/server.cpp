// Domain: service-connection
#include "lapilli/service/server.hpp"

#include "link.hpp"

#include <boost/asio.hpp>
#include <portus/cbor.hpp>
#include <portus/service_frame.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <string_view>
#include <thread>
#include <utility>

namespace lapilli::service {

namespace asio = boost::asio;
using tcp = asio::ip::tcp;
using boost::system::error_code;
using Kind = portus::ServiceFrameKind;

namespace {

constexpr std::uint16_t kTransportMalformed = 0x0001;
constexpr std::uint16_t kTransportOperationUnknown = 0x0002;
constexpr std::chrono::milliseconds kAcceptRetry{100};
/** 送信待ちがこれより少ない間だけ push を取り出す。溜めずに source へ残すほど、古い行がまとまる。 */
constexpr std::size_t kPushLowWater = std::size_t{64} * 1024;

enum class Stage : std::uint8_t { unanswered, pending, closed };

/** 一つの要求。atomic の 2 つのほかは I/O の糸だけが触る。 */
struct Exchange {
    Exchange(std::uint32_t request_id, const ContractErrors& contract_errors) : id(request_id), errors(contract_errors) {}
    const std::uint32_t id;
    const ContractErrors errors;
    std::atomic<bool> answered{false};  // Reply の答えを受け付けた
    std::atomic<bool> open{true};
    Stage stage = Stage::unanswered;
    PushSource source;
    bool queued = false;  // Session::woken に入っている
};
using ExchangePtr = std::shared_ptr<Exchange>;

/** 一つの接続。I/O の糸だけが触る。 */
struct Session {
    std::shared_ptr<detail::Link> link;
    std::map<std::uint32_t, ExchangePtr> exchanges;
    std::deque<ExchangePtr> woken;
    std::size_t unanswered = 0;
    std::size_t pending = 0;
};
using SessionPtr = std::shared_ptr<Session>;

std::string error_body(const Refusal& refusal) {
    return portus::encode_service_error({.code = refusal.code, .retryable = refusal.retryable, .message = refusal.message, .diagnostics = refusal.diagnostics});
}

Refusal unavailable(const ContractErrors& errors, std::string message) { return Refusal{.code = errors.unavailable, .message = std::move(message)}; }

SetupError check(const ServerOptions& options) {
    if (!options.peer_check) return SetupError::peer_check;
    if (!options.verify) return SetupError::verifier;
    if (!valid(options.connection)) return SetupError::limits;
    if (options.max_connections == 0 || options.max_handshakes == 0 || options.max_unanswered == 0 || options.max_pending == 0 || options.workers == 0) return SetupError::limits;
    std::set<std::uint16_t> numbers;
    for (const auto& operation : options.operations) {
        const std::array codes{operation.errors.version_unsupported, operation.errors.unauthenticated, operation.errors.busy, operation.errors.unavailable};
        const bool complete = operation.handle && !operation.contract_versions.empty() && !std::ranges::contains(codes, 0);
        if (!complete || !numbers.insert(operation.number).second) return SetupError::operations;
    }
    return SetupError::none;
}

} // namespace

/** 接続の状態は I/O の糸だけが触る。働き手と Reply は、結果を I/O の糸へ渡す。糸は Server::Impl が持つ。 */
struct ServerCore {
    ServerOptions options;
    std::map<std::uint16_t, const Operation*> operations;
    std::unique_ptr<detail::TlsContext> tls;  // ioc に残った接続より後に壊す
    asio::io_context ioc{1};
    tcp::acceptor acceptor{ioc};
    asio::steady_timer accept_timer{ioc};
    std::set<SessionPtr> handshaking;
    std::set<SessionPtr> sessions;
    std::weak_ptr<ServerCore> self;
    asio::thread_pool workers;

    explicit ServerCore(ServerOptions given) : options(std::move(given)), workers(options.workers) {
        for (const auto& operation : options.operations) operations.emplace(operation.number, &operation);
    }

    void log(const std::string& message) const noexcept {
        try {
            if (options.log) options.log(message);
        } catch (...) {
            // 記録できないことを、接続の失敗にしない
            return;
        }
    }

    SetupError listen() {
        error_code ec;
        const auto address = asio::ip::make_address(options.address, ec);
        if (ec) return SetupError::address;
        const tcp::endpoint endpoint(address, options.port);
        acceptor.open(endpoint.protocol(), ec);
#ifndef _WIN32
        // Windows の SO_REUSEADDR は、使用中の port の横取りを許すので使わない
        if (!ec) acceptor.set_option(asio::socket_base::reuse_address(true), ec);
#endif
        if (!ec && address.is_v6()) acceptor.set_option(asio::ip::v6_only(true), ec);
        if (!ec) acceptor.bind(endpoint, ec);
        if (!ec) acceptor.listen(asio::socket_base::max_listen_connections, ec);
        if (ec) log("service: 待ち受けられない: " + ec.message());
        return ec ? SetupError::listen : SetupError::none;
    }

    void accept() {
        acceptor.async_accept([this](const error_code& ec, tcp::socket socket) {
            if (!acceptor.is_open()) return;
            if (ec) {
                // 記述子の枯渇などで空回りしない
                accept_timer.expires_after(kAcceptRetry);
                accept_timer.async_wait([this](const error_code& stopped) {
                    if (!stopped && acceptor.is_open()) accept();
                });
                return;
            }
            if (handshaking.size() < options.max_handshakes) begin(std::move(socket));
            else log("service: 接続を断った (handshake の途中の数の上限)");
            accept();
        });
    }

    void begin(tcp::socket socket) {
        const auto session = std::make_shared<Session>();
        session->link = std::make_shared<detail::Link>(std::move(socket), *tls, options.connection);
        handshaking.insert(session);
        session->link->handshake(detail::Side::server, [this, session](const std::string& failure) {
            handshaking.erase(session);
            if (!failure.empty()) return log("service: 接続を断った (" + failure + ")");
            if (sessions.size() >= options.max_connections) {
                session->link->close("接続数の上限");
                return log("service: 接続を断った (接続数の上限)");
            }
            sessions.insert(session);
            session->link->open({.frame = [this, session](portus::ServiceFrame&& frame) { on_frame(session, std::move(frame)); },
                                 .drained = [this, session] { pump(session); },
                                 .closed = [this, session](const std::string& reason) { on_closed(session, reason); }});
        });
    }

    void on_closed(const SessionPtr& session, const std::string& reason) {
        log("service: 接続が閉じた (" + session->link->peer().service + "): " + reason);
        session->woken.clear();
        for (const auto& [id, exchange] : std::exchange(session->exchanges, {})) retire(exchange);
        sessions.erase(session);
    }

    static void retire(const ExchangePtr& exchange) {
        exchange->stage = Stage::closed;
        exchange->open = false;
        exchange->source = nullptr;
    }

    void on_frame(const SessionPtr& session, portus::ServiceFrame&& frame) {
        const auto received_at = std::chrono::steady_clock::now();
        auto& link = *session->link;
        if (frame.kind != Kind::request) return link.close("相手が要求でないフレームを送ってきた");
        if (session->exchanges.contains(frame.request_id)) return link.close("使用中の requestId の重複");

        const auto reject = [&](std::uint16_t code, std::string message, bool retryable = false) {
            link.send(Kind::error, frame.request_id, error_body({.code = code, .retryable = retryable, .message = std::move(message)}));
        };
        const auto view = portus::decode_service_request(frame.body);
        if (!view) return reject(kTransportMalformed, "bad request");
        const auto found = operations.find(view->operation);
        if (found == operations.end()) return reject(kTransportOperationUnknown, "unknown operation");
        const Operation& operation = *found->second;
        if (!std::ranges::contains(operation.contract_versions, view->contract_version)) return reject(operation.errors.version_unsupported, "unsupported contract version");
        if (view->service_auth.empty()) return reject(operation.errors.unauthenticated, "service credential required");
        if (session->unanswered >= options.max_unanswered || session->pending >= options.max_pending) return reject(operation.errors.busy, "too many requests", true);

        const auto exchange = std::make_shared<Exchange>(frame.request_id, operation.errors);
        session->exchanges.emplace(exchange->id, exchange);
        session->unanswered += 1;
        Credentials credentials{.operation = view->operation,
                                .contract_version = view->contract_version,
                                .connected_service = link.peer().service,
                                .connected_key = link.peer().certificate.public_key_sha256,
                                .service_auth = std::string(view->service_auth),
                                .subject_auth = std::string(view->subject_auth)};
        asio::post(workers, [this, &operation, received_at, credentials = std::move(credentials), params = std::string(view->params),
                             reply = make_reply(session, exchange)]() mutable { run(operation, credentials, params, received_at, std::move(reply)); });
    }

    [[nodiscard]] Reply make_reply(const SessionPtr& session, const ExchangePtr& exchange) const;

    /** 働き手の糸。 */
    void run(const Operation& operation, const Credentials& credentials, std::string_view params, std::chrono::steady_clock::time_point received_at, Reply reply) const noexcept {
        try {
            auto caller = verified(credentials);
            if (!caller) return void(reply.refuse({.code = operation.errors.unauthenticated, .message = "credential rejected"}));
            auto decoded = portus::cbor_decode(params, {.max_bytes = options.connection.max_frame_length});
            if (!decoded.value || !decoded.value->is_object()) return void(reply.refuse({.code = kTransportMalformed, .message = "bad params"}));
            // ハンドラの例外は unavailable にする。写しを残すのは、ハンドラが受け取った Reply を手放していても答えるため
            const Reply fallback = reply;
            try {
                operation.handle({.caller = std::move(*caller), .operation = credentials.operation, .contract_version = credentials.contract_version,
                                  .params = std::move(*decoded.value), .received_at = received_at}, std::move(reply));
            } catch (...) {
                // 例外の文には params が入りうるので出さない
                log("service: ハンドラが例外で終わった (操作 " + std::to_string(operation.number) + ")");
                fallback.refuse(unavailable(operation.errors, "internal error"));
            }
        } catch (...) {
            // 残った Reply が無くなるときに unavailable を返す
            log("service: 要求を処理できなかった");
        }
    }

    [[nodiscard]] std::optional<Caller> verified(const Credentials& credentials) const noexcept {
        std::optional<Caller> caller;
        try {
            caller = options.verify(credentials);
        } catch (...) {
            log("service: 資格の検証が例外で終わった");
            return std::nullopt;
        }
        // 接続の相手と資格の主体が違う
        if (!caller || caller->service != credentials.connected_service) return std::nullopt;
        // 証明の付いた要求を、利用者のいない要求に読み替えない。その逆も
        if (caller->subject.has_value() == credentials.subject_auth.empty()) return std::nullopt;
        return caller;
    }

    /** source があれば pending の応答。 */
    void respond(const SessionPtr& session, const ExchangePtr& exchange, const std::string& body, PushSource source) {
        if (exchange->stage != Stage::unanswered) return;
        if (body.size() > options.connection.max_frame_length - portus::kServiceFrameMinLength) {
            log("service: 応答がフレームの上限を超えた");
            return refuse(session, exchange, unavailable(exchange->errors, "reply too large"));
        }
        const bool more = static_cast<bool>(source);
        session->unanswered -= 1;
        if (more) {
            exchange->stage = Stage::pending;
            exchange->source = std::move(source);
            session->pending += 1;
        } else {
            session->exchanges.erase(exchange->id);
            retire(exchange);
        }
        session->link->send(Kind::response, exchange->id, body);
        if (more) wake(session, exchange);
    }

    void refuse(const SessionPtr& session, const ExchangePtr& exchange, Refusal refusal) {
        if (exchange->stage != Stage::unanswered) return;
        // 0x0000 は使わない番号
        if (refusal.code == 0) refusal.code = exchange->errors.unavailable;
        auto body = error_body(refusal);
        if (body.size() > options.connection.max_frame_length - portus::kServiceFrameMinLength) {
            log("service: diagnostics がフレームの上限を超えたので省いた");
            refusal.diagnostics.clear();
            body = error_body(refusal);
        }
        session->unanswered -= 1;
        session->exchanges.erase(exchange->id);
        retire(exchange);
        session->link->send(Kind::error, exchange->id, body);
    }

    void release(const SessionPtr& session, const ExchangePtr& exchange) {
        if (exchange->stage != Stage::pending) return;
        session->pending -= 1;
        session->exchanges.erase(exchange->id);
        retire(exchange);
    }

    void wake(const SessionPtr& session, const ExchangePtr& exchange) {
        if (exchange->stage != Stage::pending || exchange->queued) return;
        exchange->queued = true;
        session->woken.push_back(exchange);
        pump(session);
    }

    /** 送信待ちに余裕がある間、続きのある要求から 1 つずつ順に送る。残りは送り終えたときに呼ばれて続ける。 */
    void pump(const SessionPtr& session) {
        while (!session->woken.empty() && session->link->buffered() < kPushLowWater) {
            const auto exchange = session->woken.front();
            session->woken.pop_front();
            exchange->queued = false;
            if (exchange->stage != Stage::pending) continue;
            std::optional<Push> push;
            try {
                push = exchange->source();
            } catch (...) {
                // 相手は ReadChain で受け取り直せる
                log("service: 続きの取り出しが例外で終わった");
                return session->link->close("続きを取り出せない");
            }
            if (!push) continue;
            if (push->body.size() > options.connection.max_frame_length - portus::kServiceFrameMinLength) {
                log("service: 続きがフレームの上限を超えた");
                return session->link->close("続きがフレームの上限を超えた");
            }
            if (push->last) {
                release(session, exchange);
            } else {
                exchange->queued = true;
                session->woken.push_back(exchange);
            }
            session->link->send(Kind::push, exchange->id, push->body);
        }
    }

    void shut_down() {
        error_code ignored;
        acceptor.close(ignored);
        accept_timer.cancel();
        // 閉じると集合から抜けるので写しを回す
        for (const auto& session : std::set(handshaking)) session->link->close("停止した");
        for (const auto& session : std::set(sessions)) session->link->close("停止した");
    }
};

struct Reply::State {
    std::weak_ptr<ServerCore> core;
    std::weak_ptr<Session> session;
    ExchangePtr exchange;

    State(std::weak_ptr<ServerCore> c, std::weak_ptr<Session> s, ExchangePtr e) : core(std::move(c)), session(std::move(s)), exchange(std::move(e)) {}
    State(const State&) = delete;
    State& operator=(const State&) = delete;
    ~State() {
        try {
            if (exchange->answered.exchange(true)) {
                post([](ServerCore& c, const SessionPtr& s, const ExchangePtr& e) { c.release(s, e); });
            } else {
                post([](ServerCore& c, const SessionPtr& s, const ExchangePtr& e) { c.refuse(s, e, unavailable(e->errors, "not answered")); });
            }
        } catch (...) {
            // I/O の糸へ渡せない (メモリが無い)。相手は待ち上限で気づき、番号は接続が切れるときに片付く
            exchange->open = false;
        }
    }

    /** I/O の糸で act を呼ぶ。接続か server がもう無ければ何もしない。 */
    template <std::invocable<ServerCore&, const SessionPtr&, const ExchangePtr&> Act>
    void post(Act act) const {
        const auto alive = core.lock();
        const auto on = session.lock();
        if (!alive || !on || !exchange->open) return;
        // ioc が持つ仕事から core を参照し続けないよう、生ポインタで渡す (ioc は core の一部)
        asio::post(alive->ioc, [c = alive.get(), on, e = exchange, act = std::move(act)]() mutable {
            if (!on->link->closed()) act(*c, on, e);
        });
    }
    /** 最初の答えだけを通す。 */
    [[nodiscard]] bool claim() const { return exchange->open && !exchange->answered.exchange(true); }
};

Reply ServerCore::make_reply(const SessionPtr& session, const ExchangePtr& exchange) const { return Reply(std::make_shared<Reply::State>(self, session, exchange)); }

bool Reply::finish(std::string body) const {
    if (!state_->claim()) return false;
    state_->post([body = std::move(body)](ServerCore& c, const SessionPtr& s, const ExchangePtr& e) { c.respond(s, e, body, nullptr); });
    return true;
}

bool Reply::refuse(Refusal refusal) const {
    if (!state_->claim()) return false;
    state_->post([refusal = std::move(refusal)](ServerCore& c, const SessionPtr& s, const ExchangePtr& e) mutable { c.refuse(s, e, std::move(refusal)); });
    return true;
}

bool Reply::pending(std::string body, PushSource source) const {
    if (!source || !state_->claim()) return false;
    state_->post([body = std::move(body), source = std::move(source)](ServerCore& c, const SessionPtr& s, const ExchangePtr& e) mutable { c.respond(s, e, body, std::move(source)); });
    return true;
}

void Reply::wake() const {
    state_->post([](ServerCore& c, const SessionPtr& s, const ExchangePtr& e) { c.wake(s, e); });
}

void Reply::release() const {
    state_->post([](ServerCore& c, const SessionPtr& s, const ExchangePtr& e) { c.release(s, e); });
}

bool Reply::open() const { return state_->exchange->open; }

struct Server::Impl {
    std::shared_ptr<ServerCore> core;
    std::uint16_t bound_port = 0;
    std::thread thread;
    std::once_flag stopped;
};

Server::Server(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Server::~Server() { stop(); }

Server::Started Server::start(ServerOptions options) {
    if (const auto error = check(options); error != SetupError::none) return {.server = nullptr, .error = error};
    const auto core = std::make_shared<ServerCore>(std::move(options));
    core->self = core;
    auto error = SetupError::none;
    core->tls = detail::TlsContext::create(detail::Side::server, core->options.identity, core->options.peer_check, error);
    if (!core->tls) return {.server = nullptr, .error = error};
    error = core->listen();
    if (error != SetupError::none) return {.server = nullptr, .error = error};

    auto impl = std::make_unique<Impl>();
    impl->core = core;
    error_code ec;
    impl->bound_port = core->acceptor.local_endpoint(ec).port();
    if (ec) return {.server = nullptr, .error = SetupError::listen};
    core->accept();
    impl->thread = std::thread([c = core.get()]() noexcept {
        for (;;) {
            try {
                c->ioc.run();
                return;
            } catch (...) {
                // 落ちた 1 つの仕事だけを失う。その接続は生存の確認で切れる
                c->log("service: I/O の仕事が例外で終わった");
            }
        }
    });
    return {.server = std::unique_ptr<Server>(new Server(std::move(impl))), .error = SetupError::none};
}

std::uint16_t Server::port() const { return impl_->bound_port; }

void Server::recheck_peers() {
    asio::post(impl_->core->ioc, [c = impl_->core.get()] {
        for (const auto& session : std::set(c->sessions)) session->link->recheck();
    });
}

void Server::stop() {
    std::call_once(impl_->stopped, [this] {
        const auto& core = impl_->core;
        asio::post(core->ioc, [c = core.get()] { c->shut_down(); });
        // 接続が閉じ終わると、仕事が無くなって抜ける
        impl_->thread.join();
        core->workers.join();
    });
}

} // namespace lapilli::service
