// Domain: service-connection
#include "lapilli/service/chain_service.hpp"

#include "ticker.hpp"

#include <portus/cbor.hpp>
#include <portus/util.hpp>

#include <algorithm>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <utility>

namespace lapilli::service {

using portus::ChainDestination;
using portus::ChainError;
using portus::ChainHostOutput;
using portus::ChainKey;
using Kind = portus::ServiceFrameKind;

namespace {

constexpr std::int64_t kSaveRetryMs = 1000;
constexpr const char* kInterrupted = "interrupted";
constexpr ContractErrors kChainErrors{.version_unsupported = static_cast<std::uint16_t>(ChainError::version_unsupported),
                                      .unauthenticated = static_cast<std::uint16_t>(ChainError::unauthenticated),
                                      .busy = static_cast<std::uint16_t>(ChainError::busy),
                                      .unavailable = static_cast<std::uint16_t>(ChainError::unavailable)};

Refusal refusal(ChainError error) { return {.code = static_cast<std::uint16_t>(error), .retryable = portus::chain_error_retryable(error), .message = portus::to_string(error), .diagnostics = {}}; }

portus::ChainPeer peer_of(const Request& request) { return {.service = request.caller.service, .subject = request.caller.subject.value_or(std::string())}; }

/** 要求 1 つの送り先。ChainDestination::connection には、接続の番号ではなくこの要求だけの番号を使う (送信待ちと切断を、要求ごとに扱うため)。 */
struct Slot {
    explicit Slot(Reply given, std::string who) : reply(std::move(given)), subject(std::move(who)) {}
    Reply reply;
    std::string subject;
    std::deque<Push> queue;
    bool following = false;  // pending と答えた
    bool closing = false;    // queue を送ったら終わり
    bool revoked = false;    // 失効を知った。この後に積むのは、終わりの知らせだけ
};

/** 保存を待つ答え (CancelChain)。 */
struct Held {
    Reply reply;
    std::string body;
};

} // namespace

/** mutex_ が、ticker のほかの全部を守る。Reply の操作は I/O の糸へ渡すだけなので、錠を持ったまま呼ぶ。 */
struct ChainService::Core : std::enable_shared_from_this<ChainService::Core> {
    ChainServiceOptions options;
    std::function<bool(const std::string&)> subject_valid;  // 呼び出し側のもの
    std::mutex mutex;
    portus::ChainHost host;
    std::map<std::uint64_t, Slot> slots;
    std::uint64_t last_slot = 0;
    std::map<ChainKey, std::vector<std::string>> stops;
    std::map<ChainKey, std::int64_t> saves;  // 書く時刻
    std::set<ChainKey> writing;
    std::map<ChainKey, std::vector<Held>> held;
    std::vector<ChainKey> forgets;
    std::vector<std::uint64_t> unblocked;  // 送信待ちを捨てたので、また積んでよい

    std::mutex dropped_mutex;  // Source はどの錠の下でも壊れうるので、別に持つ
    std::vector<std::uint64_t> dropped;

    std::unique_ptr<detail::Ticker> ticker;

    explicit Core(ChainServiceOptions given) : options(std::move(given)), subject_valid(std::move(options.host.subject_valid)), host(host_options()) {}

    portus::ChainHostOptions host_options() {
        auto out = options.host;
        out.max_body_bytes = options.max_frame_length - portus::kServiceFrameMinLength;
        out.subject_valid = {};
        if (subject_valid) out.subject_valid = [this](const std::string& subject) { return still_valid(subject); };
        return out;
    }
    [[nodiscard]] std::int64_t now() const { return options.now_ms(); }
    void log(const std::string& message) const noexcept {
        try {
            if (options.log) options.log(message);
        } catch (...) {
            // 記録できないことを、チェーンの失敗にしない
            return;
        }
    }
    void poke() const {
        if (ticker) ticker->poke();
    }

    //---- 失効 (錠の中)

    /** 失効していたら、まだ送っていない行を捨てる。相手は、認証し直した ReadChain で受け取れる。 */
    bool still_valid(const std::string& subject) {
        const bool valid = subject_valid(subject);
        if (!valid) discard(subject);
        return valid;
    }
    /** ChainHost の中から呼ばれることがあるので、ここでは host に触らず、後始末を settle と ticker に任せる。 */
    void discard(const std::string& subject) {
        for (auto& [number, slot] : slots) {
            if (slot.subject != subject || slot.revoked) continue;
            slot.revoked = true;
            slot.queue.clear();
            if (slot.closing) drop_later(number);
            else unblocked.push_back(number);
        }
    }

    //---- 送り出し (錠の中)

    std::uint64_t open_slot(const Reply& reply, const Request& request) {
        slots.emplace(++last_slot, Slot(reply, request.caller.subject.value_or(std::string())));
        return last_slot;
    }
    void close_slot(std::uint64_t number) {
        slots.erase(number);
        host.drop_connection(number);
    }

    /** 送るものが無くなるまで、台帳の出力を片付ける。 */
    void settle(ChainHostOutput& out) {
        while (!out.frames.empty() || !out.released.empty() || !out.check.empty() || !out.save.empty() || !out.forget.empty() || !unblocked.empty()) {
            auto batch = std::exchange(out, {});
            std::set<std::uint64_t> filled;
            for (const auto& frame : batch.frames) {
                if (frame.kind == Kind::push) filled.insert(frame.to.connection);
            }
            for (auto& frame : batch.frames) {
                // 封筒が一つに収まらなければ、応答の後に残りが push で続く
                const bool ends = std::ranges::contains(batch.released, frame.to) && !filled.contains(frame.to.connection);
                deliver(frame, ends);
            }
            for (const auto& to : batch.released) finish_sending(to.connection);
            for (const auto number : filled) {
                const auto found = slots.find(number);
                if (found == slots.end()) continue;
                // 取り出されるまで次を作らせず、その間の変化を最新の行にまとめる
                if (!found->second.closing) host.set_writable(number, false, now(), out);
                found->second.reply.wake();
            }
            for (const auto& key : batch.check) note_stops(key);
            for (const auto& key : batch.save) saves.try_emplace(key, now());
            forgets.insert(forgets.end(), batch.forget.begin(), batch.forget.end());
            for (const auto number : std::exchange(unblocked, {})) host.set_writable(number, true, now(), out);
        }
        if (!stops.empty() || !saves.empty() || !forgets.empty()) poke();
    }
    void deliver(portus::ChainOutgoing& frame, bool ends) {
        const auto number = frame.to.connection;
        const auto found = slots.find(number);
        if (found == slots.end()) return;
        Slot& slot = found->second;
        if (frame.kind == Kind::push) {
            slot.queue.push_back({.body = std::move(frame.body), .last = false});
            return;
        }
        if (frame.kind == Kind::error) {
            slot.reply.refuse(refusal(frame.error.value_or(ChainError::unavailable)));
            return close_slot(number);
        }
        if (ends) {
            slot.reply.finish(std::move(frame.body));
            return close_slot(number);
        }
        slot.following = true;
        // 接続がもう無い。続きは、張り直した接続の ReadChain で受け取られる
        if (!slot.reply.pending(std::move(frame.body), source(number))) close_slot(number);
    }
    void finish_sending(std::uint64_t number) {
        const auto found = slots.find(number);
        if (found == slots.end()) return;
        Slot& slot = found->second;
        if (slot.queue.empty()) {
            slot.reply.release();
            return close_slot(number);
        }
        slot.queue.back().last = true;
        slot.closing = true;
    }

    PushSource source(std::uint64_t number) {
        // 接続が切れても、送り終えても、source は壊される
        std::shared_ptr<void> guard(nullptr, [core = shared_from_this(), number](void*) { core->drop_later(number); });
        return [core = shared_from_this(), number, guard = std::move(guard)] { return core->next_push(number); };
    }
    std::optional<Push> next_push(std::uint64_t number) {
        const std::lock_guard lock(mutex);
        auto found = slots.find(number);
        if (found == slots.end()) return std::nullopt;
        ChainHostOutput out;
        // 積んでから取り出すまでの間の失効も、送る直前に確かめる
        if (const auto subject = found->second.subject; !subject.empty() && subject_valid && !found->second.revoked && !still_valid(subject)) {
            host.revoke_subject(subject, now(), out);
            settle(out);
            found = slots.find(number);
            if (found == slots.end()) return std::nullopt;
        }
        Slot& slot = found->second;
        if (slot.queue.empty()) return std::nullopt;
        auto push = std::move(slot.queue.front());
        slot.queue.pop_front();
        if (push.last) {
            close_slot(number);
        } else if (slot.queue.empty()) {
            host.set_writable(number, true, now(), out);
            settle(out);
        }
        return push;
    }
    void drop_later(std::uint64_t number) noexcept {
        try {
            {
                const std::lock_guard lock(dropped_mutex);
                dropped.push_back(number);
            }
            poke();
        } catch (...) {
            // 覚えられなくても、次に送るときに切断が分かる
            log("service: 切断を記録できなかった");
        }
    }

    //---- 止める・書く

    void note_stops(const ChainKey& key) {
        auto* tree = host.tree(key);
        if (tree == nullptr) return;
        auto units = tree->take_stops();
        auto& all = stops[key];
        all.insert(all.end(), units.begin(), units.end());
    }

    /** ticker の糸。 */
    std::optional<std::int64_t> step() noexcept {
        try {
            return work();
        } catch (...) {
            log("service: チェーンの時計の仕事が例外で終わった");
            return now() + kSaveRetryMs;
        }
    }
    std::optional<std::int64_t> work() {
        std::unique_lock lock(mutex);
        ChainHostOutput out;
        for (const auto number : take_dropped()) close_slot(number);
        host.poll(now(), out);
        settle(out);

        for (const auto& [key, units] : std::exchange(stops, {})) {
            if (!options.stop || units.empty()) continue;
            lock.unlock();
            tell("stop", [&] { options.stop(key, units); });
            lock.lock();
        }
        for (const auto& key : std::exchange(forgets, {})) {
            if (!options.forget) continue;
            lock.unlock();
            tell("forget", [&] { options.forget(key); });
            lock.lock();
        }
        write_due(lock);

        auto due = host.next_due();
        for (const auto& [key, at] : saves) due = std::min(at, due.value_or(at));
        if (!stops.empty() || !forgets.empty()) due = now();
        return due;
    }
    std::vector<std::uint64_t> take_dropped() {
        const std::lock_guard lock(dropped_mutex);
        return std::exchange(dropped, {});
    }
    template <std::invocable Act>
    void tell(const char* name, Act act) const noexcept {
        try {
            act();
        } catch (...) {
            log("service: " + std::string(name) + " が例外で終わった");
        }
    }

    void write_due(std::unique_lock<std::mutex>& lock) {
        std::vector<ChainKey> ready;
        for (const auto& [key, at] : saves) {
            if (at <= now()) ready.push_back(key);
        }
        for (const auto& key : ready) {
            saves.erase(key);
            const auto record = host.record(key);
            auto answers = std::exchange(held[key], {});
            held.erase(key);
            if (!record) continue;
            bool written = false;
            writing.insert(key);
            lock.unlock();
            tell("save", [&] { written = options.save(*record); });
            lock.lock();
            writing.erase(key);
            if (!written) {
                log("service: チェーンを保存できなかった。やり直す");
                saves[key] = now() + kSaveRetryMs;
                auto& waiting = held[key];
                waiting.insert(waiting.begin(), std::make_move_iterator(answers.begin()), std::make_move_iterator(answers.end()));
                continue;
            }
            for (auto& answer : answers) answer.reply.finish(std::move(answer.body));
            ChainHostOutput out;
            host.saved(key, record->envelope.seq, now(), out);
            settle(out);
        }
    }

    //---- 要求 (Server の働き手の糸)

    void enter(const ChainEntrance& entrance, const Request& request, const Reply& reply) {
        const auto context = portus::parse_chain_context(request.params.at("ctx"));
        if (!context.value) {
            reply.refuse(refusal(ChainError::invalid_argument));
            return;
        }
        if (entrance.check) {
            if (auto refused = entrance.check(request)) {
                reply.refuse(std::move(*refused));
                return;
            }
        }
        auto digest = portus::chain_request_digest(request.operation, request.contract_version, request.params, entrance.not_compared);
        const ChainKey key{.service = request.caller.service, .chain = context.value->chain, .call = context.value->call};
        portus::ChainAdmission admission;
        {
            const std::lock_guard lock(mutex);
            const auto number = open_slot(reply, request);
            ChainHostOutput out;
            admission = host.accept(peer_of(request), entrance.declaration, *context.value, std::move(digest), {.connection = number}, now(), out);
            if (admission.kind == portus::ChainAdmission::Kind::refused) {
                reply.refuse(refusal(admission.error));
                close_slot(number);
            }
            settle(out);
        }
        poke();
        if (admission.kind != portus::ChainAdmission::Kind::started) return;
        try {
            entrance.begin(key, request);
        } catch (...) {
            // 例外の文には params が入りうるので出さない
            log("service: チェーンの begin が例外で終わった (操作 " + std::to_string(request.operation) + ")");
            abandon(key);
        }
    }
    /** 始められなかったチェーンを、期限まで待たせずに終える。 */
    void abandon(const ChainKey& key) {
        advance(key, [&key](portus::ChainTree& tree, std::int64_t at) {
            // もう始まっていてもよい。終わっていれば何も変わらない
            (void)tree.start(key.call, at);
            (void)tree.fail(key.call, {.kind = kInterrupted, .retryable = false, .retry_after_ms = {}}, portus::UnitEffect::unknown, at);
        });
    }
    bool advance(const ChainKey& key, const std::function<void(portus::ChainTree&, std::int64_t)>& act) {
        {
            const std::lock_guard lock(mutex);
            auto* tree = host.tree(key);
            if (tree == nullptr) return false;
            act(*tree, now());
            ChainHostOutput out;
            host.flush(key, now(), out);
            settle(out);
        }
        poke();
        return true;
    }
    void read(const Request& request, const Reply& reply) {
        const auto parsed = portus::parse_read_chain(request.params);
        if (!parsed.value) {
            reply.refuse(refusal(ChainError::invalid_argument));
            return;
        }
        {
            const std::lock_guard lock(mutex);
            const auto number = open_slot(reply, request);
            ChainHostOutput out;
            if (const auto error = host.read(peer_of(request), *parsed.value, {.connection = number}, now(), out)) {
                reply.refuse(refusal(*error));
                close_slot(number);
            }
            settle(out);
        }
        poke();
    }
    void cancel(const Request& request, const Reply& reply) {
        const auto parsed = portus::parse_cancel_chain(request.params);
        if (!parsed.value) {
            reply.refuse(refusal(ChainError::invalid_argument));
            return;
        }
        {
            const std::lock_guard lock(mutex);
            ChainHostOutput out;
            const auto result = host.cancel(peer_of(request), *parsed.value, now(), out);
            settle(out);
            auto body = result.error ? std::nullopt : portus::cbor_encode(portus::to_json(result.reply)).bytes;
            const ChainKey key{.service = request.caller.service, .chain = parsed.value->chain, .call = parsed.value->call};
            if (!body) {
                reply.refuse(refusal(result.error.value_or(ChainError::unavailable)));
            } else if (saves.contains(key) || writing.contains(key)) {
                // durable なら、取消を受けたことを保存してから答える
                saves.try_emplace(key, now());
                held[key].push_back({.reply = reply, .body = std::move(*body)});
            } else {
                reply.finish(std::move(*body));
            }
        }
        poke();
    }
};

ChainService::ChainService(ChainServiceOptions options) {
    if (!options.now_ms) options.now_ms = portus::now_ms;
    core_ = std::make_shared<Core>(std::move(options));
    core_->ticker = std::make_unique<detail::Ticker>(core_->options.now_ms, [core = core_.get()] { return core->step(); });
}
ChainService::~ChainService() { stop(); }

void ChainService::stop() {
    core_->ticker->stop();
    // Reply と source が互いに持ち合ったまま残らないように、送り先を放す
    const std::lock_guard lock(core_->mutex);
    core_->slots.clear();
    core_->held.clear();
}

std::vector<Operation> ChainService::operations(std::vector<ChainEntrance> entrances) const {
    std::vector<Operation> out;
    for (auto& given : entrances) {
        const auto entrance = std::make_shared<const ChainEntrance>(std::move(given));
        Operation operation{.number = entrance->declaration.operation, .contract_versions = {entrance->declaration.contract_version}, .errors = entrance->errors, .handle = {}};
        const bool complete = entrance->begin && (!entrance->declaration.durable || core_->options.save);
        if (complete) operation.handle = [core = core_, entrance](Request&& request, const Reply& reply) { core->enter(*entrance, request, reply); };
        out.push_back(std::move(operation));
    }
    out.push_back({.number = portus::kReadChainOperation, .contract_versions = {portus::kChainContractVersion}, .errors = kChainErrors,
                   .handle = [core = core_](Request&& request, const Reply& reply) { core->read(request, reply); }});
    out.push_back({.number = portus::kCancelChainOperation, .contract_versions = {portus::kChainContractVersion}, .errors = kChainErrors,
                   .handle = [core = core_](Request&& request, const Reply& reply) { core->cancel(request, reply); }});
    return out;
}

bool ChainService::restore(const portus::ChainRecord& record, const portus::ChainOperation& declaration) {
    const std::lock_guard lock(core_->mutex);
    ChainHostOutput out;
    const bool usable = core_->host.restore(record, declaration, core_->now(), out);
    core_->settle(out);
    return usable;
}

bool ChainService::advance(const ChainKey& key, const std::function<void(portus::ChainTree&, std::int64_t)>& act) { return core_->advance(key, act); }

std::optional<portus::ChainContext> ChainService::child_context(const ChainKey& key, const std::string& unit) const {
    const std::lock_guard lock(core_->mutex);
    return core_->host.child_context(key, unit, core_->now());
}

void ChainService::revoke_subject(const std::string& subject) {
    {
        const std::lock_guard lock(core_->mutex);
        core_->discard(subject);
        ChainHostOutput out;
        core_->host.revoke_subject(subject, core_->now(), out);
        core_->settle(out);
    }
    core_->poke();
}

void ChainService::revoke_all_subjects() {
    {
        const std::lock_guard lock(core_->mutex);
        std::set<std::string> subjects;
        for (const auto& [number, slot] : core_->slots) {
            if (!slot.subject.empty()) subjects.insert(slot.subject);
        }
        for (const auto& subject : subjects) core_->discard(subject);
        ChainHostOutput out;
        core_->host.revoke_all_subjects(core_->now(), out);
        core_->settle(out);
    }
    core_->poke();
}

} // namespace lapilli::service
