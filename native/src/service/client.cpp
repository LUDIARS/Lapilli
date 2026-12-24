// Domain: service-connection
#include "lapilli/service/client.hpp"

#include "link.hpp"

#include <boost/asio.hpp>
#include <portus/cbor.hpp>
#include <portus/service_frame.hpp>

#include <atomic>
#include <deque>
#include <future>
#include <limits>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <utility>

namespace lapilli::service {

namespace asio = boost::asio;
using tcp = asio::ip::tcp;
using boost::system::error_code;
using Kind = portus::ServiceFrameKind;

namespace {

/** 待つのをやめた後に応答がまだ来ていない番号の上限。超えたら接続ごと新しくする。 */
constexpr std::size_t kMaxAbandoned = 256;

struct Call {
    Call(asio::io_context& ioc, Client::Ticket number, std::string body, Events given) : ticket(number), request(std::move(body)), events(std::move(given)), timer(ioc) {}
    Client::Ticket ticket;
    std::string request;
    Events events;
    asio::steady_timer timer;
    std::uint32_t id = 0;
    enum class Stage : std::uint8_t { queued, waiting, pending, done } stage = Stage::queued;
};
using CallPtr = std::shared_ptr<Call>;
using CallStage = Call::Stage;

void tell_lost(const Events& events, Lost lost, const std::string& reason) noexcept {
    try {
        if (events.lost) events.lost(lost, reason);
    } catch (...) {
        // 呼び出し側の例外で、ほかの要求への知らせを止めない
        return;
    }
}

} // namespace

std::string_view to_string(Lost lost) {
    switch (lost) {
    case Lost::not_sent: return "not_sent";
    case Lost::no_answer: return "no_answer";
    case Lost::interrupted: return "interrupted";
    }
    return "unknown";
}

/** mutex は stopping だけを守る。ほかは I/O の糸だけが触る。 */
struct Client::Impl {
    ClientOptions options;
    std::unique_ptr<detail::TlsContext> tls;  // ioc に残った接続より後に壊す
    asio::io_context ioc{1};
    asio::executor_work_guard<asio::io_context::executor_type> guard{ioc.get_executor()};
    tcp::resolver resolver{ioc};
    asio::steady_timer connect_timer{ioc};

    std::mutex mutex;
    bool stopping = false;
    std::once_flag stopped;
    std::atomic<Ticket> last_ticket{0};

    bool connecting = false;
    std::uint64_t generation = 0;
    std::shared_ptr<tcp::socket> socket;  // TCP を張っている間だけ
    std::shared_ptr<detail::Link> link;
    bool ready = false;  // link の handshake が済んだ
    std::uint32_t last_id = 0;
    std::map<Ticket, CallPtr> calls;
    std::deque<CallPtr> queued;
    std::map<std::uint32_t, CallPtr> sent;  // waiting と pending
    std::size_t pending = 0;
    std::unordered_set<std::uint32_t> abandoned;

    std::thread thread;  // 最後に作り、最初に止める

    explicit Impl(ClientOptions given) : options(std::move(given)) {}

    /** 表から外す。この後は Events を呼ばない。 */
    void retire(const CallPtr& call) {
        if (call->stage == CallStage::queued) std::erase(queued, call);
        if (call->stage == CallStage::pending) pending -= 1;
        if (call->stage == CallStage::waiting || call->stage == CallStage::pending) sent.erase(call->id);
        call->stage = CallStage::done;
        call->timer.cancel();
        calls.erase(call->ticket);
    }
    void lose(const CallPtr& call, Lost lost, const std::string& reason) {
        retire(call);
        tell_lost(call->events, lost, reason);
    }

    void submit(const CallPtr& call, std::chrono::milliseconds wait) {
        if (queued.size() + sent.size() - pending >= options.max_unanswered || pending >= options.max_pending) return tell_lost(call->events, Lost::not_sent, "同時の要求が上限");
        calls.emplace(call->ticket, call);
        call->timer.expires_after(wait);
        call->timer.async_wait([this, call](const error_code& ec) {
            if (!ec) expire(call);
        });
        if (ready && last_id == std::numeric_limits<std::uint32_t>::max()) link->close("requestId を使い切った");
        if (ready) return transmit(call);
        queued.push_back(call);
        if (!connecting) connect();
    }
    /** queued からは外してから呼ぶ。 */
    void transmit(const CallPtr& call) {
        call->id = ++last_id;
        call->stage = CallStage::waiting;
        sent.emplace(call->id, call);
        const auto request = std::exchange(call->request, {});
        // 閉じたときは on_closed が片付けてある
        if (!link->send(Kind::request, call->id, request) && call->stage == CallStage::waiting) lose(call, Lost::not_sent, "要求がフレームの上限を超える");
    }
    void expire(const CallPtr& call) {
        if (call->stage == CallStage::queued) return lose(call, Lost::not_sent, "接続を待つ間に待ち上限");
        if (call->stage != CallStage::waiting) return;
        // 先に外す。abandon が接続を閉じても、同じ要求を二度知らせない
        lose(call, Lost::no_answer, "応答が待ち上限までに無い");
        abandon(call->id);
    }
    void abandon(std::uint32_t id) {
        abandoned.insert(id);
        if (abandoned.size() > kMaxAbandoned) link->close("返らない応答が多すぎる");
    }
    void forget(Ticket ticket) {
        const auto found = calls.find(ticket);
        if (found == calls.end()) return;
        const auto call = found->second;
        const bool unanswered = call->stage == CallStage::waiting;
        retire(call);
        if (unanswered) abandon(call->id);
    }

    void connect() {
        connecting = true;
        const auto mine = ++generation;
        connect_timer.expires_after(options.connect_timeout);
        connect_timer.async_wait([this, mine](const error_code& ec) {
            // 取り消しと行き違った知らせで、handshake の途中の接続を切らない
            if (!ec && !link) connect_failed(mine, "待ち上限");
        });
        resolver.async_resolve(options.host, std::to_string(options.port), [this, mine](const error_code& ec, const tcp::resolver::results_type& found) {
            if (!is_connecting(mine)) return;
            if (ec) return connect_failed(mine, ec.message());
            socket = std::make_shared<tcp::socket>(ioc);
            asio::async_connect(*socket, found, [this, mine, keep = socket](const error_code& error, const tcp::endpoint&) {
                if (!is_connecting(mine)) return;
                if (error) return connect_failed(mine, error.message());
                secure(mine);
            });
        });
    }
    [[nodiscard]] bool is_connecting(std::uint64_t mine) const { return connecting && mine == generation; }
    void secure(std::uint64_t mine) {
        connect_timer.cancel();
        link = std::make_shared<detail::Link>(std::move(*socket), *tls, options.connection);
        socket.reset();
        link->handshake(detail::Side::client, [this, mine](const std::string& failure) {
            if (!is_connecting(mine)) return;
            if (!failure.empty()) return connect_failed(mine, failure);
            connecting = false;
            ready = true;
            last_id = 0;
            link->open({.frame = [this](portus::ServiceFrame&& frame) { on_frame(frame); },
                        .drained = {},
                        .closed = [this](const std::string& reason) { on_closed(reason); }});
            for (const auto& call : std::exchange(queued, {})) {
                // 送る途中で閉じたら、残りは届いていない
                if (ready) transmit(call);
                else lose(call, Lost::not_sent, "接続が切れた");
            }
        });
    }
    void connect_failed(std::uint64_t mine, const std::string& reason) {
        if (!is_connecting(mine)) return;
        connecting = false;
        connect_timer.cancel();
        resolver.cancel();
        error_code ignored;
        if (socket) socket->close(ignored);
        socket.reset();
        if (link) link->close(reason);
        link.reset();
        for (const auto& call : std::exchange(queued, {})) lose(call, Lost::not_sent, "接続できない: " + reason);
    }

    void on_frame(const portus::ServiceFrame& frame) {
        if (frame.kind == Kind::request) return link->close("相手が要求を送ってきた");
        const auto found = sent.find(frame.request_id);
        const CallPtr call = found == sent.end() ? nullptr : found->second;
        if (frame.kind == Kind::push) {
            // 待っていない番号の push は捨てる
            if (call && call->stage == CallStage::pending) on_body(call, call->events.push, frame.body);
            return;
        }
        if (!call || call->stage != CallStage::waiting) {
            // 待つのをやめた要求の応答は捨てる。それ以外の番号は配置の違反
            if (abandoned.erase(frame.request_id) == 0) link->close("待っていない requestId の応答");
            return;
        }
        if (frame.kind == Kind::error) return on_error(call, frame.body);
        on_body(call, call->events.response, frame.body);
    }
    void on_body(const CallPtr& call, const std::function<Next(const portus::Json&)>& read, std::string_view body) {
        if (!read) return;
        const auto decoded = portus::cbor_decode(body, {.max_bytes = options.connection.max_frame_length});
        if (!decoded.value || !decoded.value->is_object()) return link->close("応答か push が配置に合わない");
        auto next = Next::broken;
        try {
            next = read(*decoded.value);
        } catch (...) {
            // 読めなかったものとして扱う
            next = Next::broken;
        }
        switch (next) {
        case Next::finished: return retire(call);
        case Next::pending:
            if (call->stage == CallStage::pending) return;
            call->stage = CallStage::pending;
            call->timer.cancel();
            pending += 1;
            return;
        case Next::broken: return link->close("応答か push が契約に合わない");
        }
    }
    void on_error(const CallPtr& call, std::string_view body) {
        const auto view = portus::decode_service_error(body);
        auto diagnostics = view ? portus::cbor_decode(view->diagnostics, {.max_bytes = options.connection.max_frame_length}) : portus::CborDecoded{};
        if (!diagnostics.value || !diagnostics.value->is_array()) return link->close("error が配置に合わない");
        const Refused refused{.code = view->code, .retryable = view->retryable, .message = std::string(view->message), .diagnostics = std::move(*diagnostics.value)};
        retire(call);
        try {
            if (call->events.error) call->events.error(refused);
        } catch (...) {
            // 呼び出し側の例外で、接続を道連れにしない
            return;
        }
    }
    void on_closed(const std::string& reason) {
        ready = false;
        link.reset();
        abandoned.clear();
        const auto all = sent;
        for (const auto& [id, call] : all) {
            if (call->stage == CallStage::pending) lose(call, Lost::interrupted, "続きを待つ間に接続が切れた: " + reason);
            else lose(call, Lost::no_answer, "応答の前に接続が切れた: " + reason);
        }
    }

    void shut_down() {
        connect_failed(generation, "停止した");
        if (link) link->close("停止した");
        guard.reset();
    }
};

Client::Client(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Client::~Client() { stop(); }

Client::Created Client::create(ClientOptions options) {
    const auto fail = [](SetupError error) { return Created{.client = nullptr, .error = error}; };
    if (options.host.empty() || options.port == 0 || options.service.empty()) return fail(SetupError::address);
    if (!options.peer_check) return fail(SetupError::peer_check);
    if (!valid(options.connection) || options.max_unanswered == 0 || options.max_pending == 0 || options.connect_timeout <= std::chrono::milliseconds(0)) return fail(SetupError::limits);
    auto impl = std::make_unique<Impl>(std::move(options));
    auto error = SetupError::none;
    // 認めた相手でも、つなぐつもりのサービスでなければ handshake で断る
    auto only = [check = impl->options.peer_check, wanted = impl->options.service](const PeerCertificate& certificate) {
        auto service = check(certificate);
        if (service != wanted) service.reset();
        return service;
    };
    impl->tls = detail::TlsContext::create(detail::Side::client, impl->options.identity, std::move(only), error);
    if (!impl->tls) return fail(error);
    impl->thread = std::thread([&ioc = impl->ioc]() noexcept {
        for (;;) {
            try {
                ioc.run();
                return;
            } catch (...) {
                // 落ちた 1 つの仕事だけを失う。その接続は生存の確認で切れ、待っている要求は lost になる
                continue;
            }
        }
    });
    return {.client = std::unique_ptr<Client>(new Client(std::move(impl))), .error = SetupError::none};
}

Client::Ticket Client::send(Outgoing request, std::chrono::milliseconds wait, Events events) {
    const auto ticket = ++impl_->last_ticket;
    auto body = portus::encode_service_request({.operation = request.operation, .contract_version = request.contract_version,
                                                .service_auth = request.service_auth, .subject_auth = request.subject_auth, .params = request.params});
    if (!body) {
        tell_lost(events, Lost::not_sent, "資格情報が長すぎる");
        return ticket;
    }
    const auto call = std::make_shared<Call>(impl_->ioc, ticket, std::move(*body), std::move(events));
    {
        // 止めた後に積むと誰も答えないので、stop と同じ錠の中で積む
        const std::lock_guard lock(impl_->mutex);
        if (!impl_->stopping) {
            asio::post(impl_->ioc, [impl = impl_.get(), call, wait] { impl->submit(call, wait); });
            return ticket;
        }
    }
    tell_lost(call->events, Lost::not_sent, "停止した");
    return ticket;
}

void Client::forget(Ticket ticket) {
    const std::lock_guard lock(impl_->mutex);
    if (!impl_->stopping) asio::post(impl_->ioc, [impl = impl_.get(), ticket] { impl->forget(ticket); });
}

Client::Answer Client::call(Outgoing request, std::chrono::milliseconds wait, std::function<bool(const portus::Json&)> accept) {
    const auto promise = std::make_shared<std::promise<Answer>>();
    auto answer = promise->get_future();
    send(std::move(request), wait,
         {.response =
              [promise, accept = std::move(accept)](const portus::Json& body) {
                  if (accept && !accept(body)) return Next::broken;
                  promise->set_value({.body = body, .refused = std::nullopt, .lost = Lost::not_sent, .reason = {}});
                  return Next::finished;
              },
          .error = [promise](const Refused& refused) { promise->set_value({.body = std::nullopt, .refused = refused, .lost = Lost::not_sent, .reason = {}}); },
          .push = {},
          .lost = [promise](Lost lost, const std::string& reason) { promise->set_value({.body = std::nullopt, .refused = std::nullopt, .lost = lost, .reason = reason}); }});
    return answer.get();
}

void Client::recheck_peer() {
    const std::lock_guard lock(impl_->mutex);
    if (impl_->stopping) return;
    asio::post(impl_->ioc, [impl = impl_.get()] {
        if (impl->ready) impl->link->recheck();
    });
}

void Client::stop() {
    std::call_once(impl_->stopped, [this] {
        {
            const std::lock_guard lock(impl_->mutex);
            impl_->stopping = true;
            asio::post(impl_->ioc, [impl = impl_.get()] { impl->shut_down(); });
        }
        impl_->thread.join();
    });
}

} // namespace lapilli::service
