// Domain: service-connection
// 1 つのサービスへの、張ったままの接続 (発信側。AIFormat protocol/service-transport.md)。
//   - 最初の要求で張り、切れたら次の要求で張り直す
//   - 要求を出し直さない。再送と ReadChain の判断は呼び出し側 (操作の状態契約) が持つ
//   - requestId は一つの接続で使い回さない。待つのをやめた要求の応答と push は捨てる
//
// 一つの要求について、Events は次のどれかの順で呼ばれ、finished / error / lost の後は何も呼ばれない。
//   response(finished) | error | lost | response(pending) → push(pending)* → push(finished) か lost
//
// Thread-safety: thread-safe。Events と PeerCheck は、この client の I/O の糸から呼ばれる。その中から send と forget は
// 呼んでよいが、待つ call と stop は呼ばない (終わらなくなる)。
#pragma once

#include "lapilli/service/limits.hpp"
#include "lapilli/service/setup.hpp"

#include <portus/json.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace lapilli::service {

struct Outgoing {
    std::uint16_t operation = 0;
    std::uint16_t contract_version = 0;
    std::string service_auth{};  // 秘匿値。ログに出さない
    std::string subject_auth{};  // 秘匿値。ログに出さない。空なら利用者のいない要求
    std::string params{};        // CBOR の map (portus::cbor_encode の結果)
};

/** 応答か push を読んだ呼び出し側の判断。 */
enum class Next : std::uint8_t {
    finished,  // 終わり
    pending,   // chainState が pending。続きの push を待つ
    broken,    // 契約の形に合わない。接続を切る (この要求の lost も呼ばれる)
};

/** error フレームの中身。 */
struct Refused {
    std::uint16_t code = 0;
    bool retryable = false;
    std::string message{};       // 人が読む説明。処理の分岐に使わない
    portus::Json diagnostics{};  // 配列
};

enum class Lost : std::uint8_t {
    not_sent,     // 送っていない。相手には届いていない
    no_answer,    // 送ったが応答が無い。届いたかどうかは分からない
    interrupted,  // pending の応答の後に接続が切れた。続きは ReadChain で受け取り直す
};
std::string_view to_string(Lost lost);

struct Events {
    std::function<Next(const portus::Json& body)> response{};
    std::function<void(const Refused& refused)> error{};
    /** 空なら、pending と答えた後の push を読まずに捨てる。 */
    std::function<Next(const portus::Json& body)> push{};
    /** reason は表示用。 */
    std::function<void(Lost lost, const std::string& reason)> lost{};
};

struct ClientOptions {
    std::string host{};
    std::uint16_t port = 0;
    Identity identity{};
    PeerCheck peer_check{};
    std::string service{};  // つなぐ相手の code。PeerCheck がほかの code を返した相手へは送らない
    ConnectionLimits connection{};
    std::chrono::milliseconds connect_timeout{5000};  // 名前を引き、TCP をつなぎ終えるまで
    std::size_t max_unanswered = 64;                  // まだ応答の無い要求
    std::size_t max_pending = 1024;                   // 続きを待っている要求
};

class Client {
public:
    struct Created {
        std::unique_ptr<Client> client{};  // 失敗なら空
        SetupError error = SetupError::none;
    };
    static Created create(ClientOptions options);
    ~Client();
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    /** 要求の控え。forget に使う。 */
    using Ticket = std::uint64_t;

    /** 要求を出す。wait は応答までの上限で、つなぐ時間を含む (pending の後の push は待ち続ける)。結果は Events だけで返す。 */
    Ticket send(Outgoing request, std::chrono::milliseconds wait, Events events);
    /** その要求を待つのをやめる。Events は、呼ばれている最中のものを除いて、もう呼ばれない。 */
    void forget(Ticket ticket);

    struct Answer {
        std::optional<portus::Json> body{};  // 成功の応答
        std::optional<Refused> refused{};    // error フレーム
        Lost lost = Lost::not_sent;        // 上の二つが空のとき
        std::string reason{};                // 上の二つが空のとき。表示用
    };
    /** 一度だけ答える操作を呼んで待つ。accept が false を返した応答は契約に合わないものとして、接続を切る。 */
    Answer call(Outgoing request, std::chrono::milliseconds wait, std::function<bool(const portus::Json& body)> accept = {});

    /** 張ってある接続の相手を PeerCheck で見直し、認めなければ切る。 */
    void recheck_peer();
    /** 待っている要求をすべて lost にして止める。重ねて呼んでよい。この後の send は not_sent になる。 */
    void stop();

private:
    struct Impl;
    explicit Client(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace lapilli::service
