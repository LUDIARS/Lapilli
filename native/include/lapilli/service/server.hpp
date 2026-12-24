// Domain: service-connection
// サービスから要求を受ける口 (AIFormat protocol/service-transport.md)。操作ごとのハンドラを持つ。
//
// 1 つの要求を次の順に見て、最初に当たった理由だけを返す。資格が通るまで params を CBOR として読まない。
//   配置 → 操作 → 契約の版 → serviceAuth の有無 → 混雑 → 資格の検証 (要求ごと) → CBOR → ハンドラ
//
// ハンドラは Reply を受け取り、後から、どの糸からでも答えられる。
//   - finish / refuse: 一つだけ返して終わり
//   - pending: 「続きがある」と答え、終わるまで push を送る。続きは PushSource から取り出す
// 送る速さに合わせて取り出すので、相手が読むのを待つ間に起きた変化は、次の取り出しで一つにまとめられる。
// 一つも答えずに Reply が無くなったら、その契約の unavailable を返す。
//
// 接続が切れても、受けた仕事を止めない。Reply への答えは捨てられ、open() が false になる。
//
// Thread-safety: thread-safe。検証器とハンドラは働き手の複数の糸から、PeerCheck と PushSource は I/O の糸から、
// log はその両方から呼ばれる。これらの中から stop() を呼ばない。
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
#include <vector>

namespace lapilli::service {

/** 検証した呼び出し元。 */
struct Caller {
    std::string service{};                 // サービスの code
    std::optional<std::string> subject{};  // 利用者の ID。利用者のいない要求では空
};

struct Credentials {
    std::uint16_t operation = 0;
    std::uint16_t contract_version = 0;
    std::string connected_service{};  // TLS で確かめた接続の相手
    std::string connected_key{};      // その公開鍵の SHA-256 (小文字の hex)。資格が接続の鍵に結び付いているかを見る
    std::string service_auth{};       // 秘匿値。ログに出さない
    std::string subject_auth{};       // 秘匿値。ログに出さない。空なら利用者のいない要求
};

/**
 * 要求ごとに呼ぶ。検証できない・確かめられないなら空。例外も「検証できない」と扱う。
 * 接続の相手と違うサービスを返したもの、subject_auth の有無と subject の有無が食い違うものは、接続部が拒む。
 */
using Verifier = std::function<std::optional<Caller>(const Credentials& credentials)>;

struct Request {
    Caller caller{};
    std::uint16_t operation = 0;
    std::uint16_t contract_version = 0;
    portus::Json params{};                                // map
    std::chrono::steady_clock::time_point received_at{};  // 要求の全体を受け取った時。規定時間 (waitMs) の起点
};

/** error フレームの中身。 */
struct Refusal {
    std::uint16_t code = 0;
    bool retryable = false;
    std::string message{};      // 人が読む説明。1024 bytes までに切り詰める
    std::string diagnostics{};  // CBOR の配列。空なら空の配列
};

/** pending の続き 1 つ。 */
struct Push {
    std::string body{};   // CBOR の map (portus::cbor_encode の結果)
    bool last = false;  // chainState が pending でない封筒。この後は何も送らない
};
/** 今送る続きを返す。無ければ空。待たない。送る直前の認可の確かめもここで行い、送ってはいけないなら空を返す。 */
using PushSource = std::function<std::optional<Push>()>;

/** 一つの要求への答え。写しは同じ要求を指す。答えは最初の一つだけが有効で、後のものは false を返す。 */
class Reply {
public:
    struct State;
    explicit Reply(std::shared_ptr<State> state) : state_(std::move(state)) {}

    /** 応答を返して終わる。body は CBOR の map。 */
    bool finish(std::string body) const;
    /** エラーを返して終わる。 */
    bool refuse(Refusal refusal) const;
    /** chainState が pending の応答を返し、続きを source から送る。応答を積んだ後に、一度は source を呼ぶ。 */
    bool pending(std::string body, PushSource source) const;
    /** source に続きができた。どの糸から何度呼んでもよい。 */
    void wake() const;
    /** pending の続きを送るのをやめる (届け先がほかの要求へ移ったとき)。写しがすべて無くなったときも同じ。 */
    void release() const;
    /** まだ、この要求の相手へ何かを送れるか。false になったら戻らない。 */
    [[nodiscard]] bool open() const;

private:
    std::shared_ptr<State> state_;
};

/** 接続部がその契約の代わりに返すエラーの番号 (AIFormat protocol/README.md「番号の割り当て」)。 */
struct ContractErrors {
    std::uint16_t version_unsupported = 0;
    std::uint16_t unauthenticated = 0;
    std::uint16_t busy = 0;
    std::uint16_t unavailable = 0;
};

struct Operation {
    std::uint16_t number = 0;
    std::vector<std::uint16_t> contract_versions{};  // 受ける版
    ContractErrors errors{};
    /** 例外で終わったら unavailable を返す (retryable は立てない)。 */
    std::function<void(Request&& request, Reply reply)> handle{};
};

struct ServerOptions {
    std::string address{};     // 待ち受ける IP
    std::uint16_t port = 0;  // 0 なら空いている port
    Identity identity{};
    PeerCheck peer_check{};
    Verifier verify{};
    std::vector<Operation> operations{};
    ConnectionLimits connection{};
    std::size_t max_connections = 64;   // handshake の済んだ接続
    std::size_t max_handshakes = 32;    // handshake の途中の接続。相手が誰か分かる前なので別に数える
    std::size_t max_unanswered = 16;    // 1 接続の、まだ答えていない要求。超えたら busy
    std::size_t max_pending = 1024;     // 1 接続の、続きを送っている要求。超えたら busy
    std::size_t workers = 4;            // 検証とハンドラの糸
    std::function<void(const std::string&)> log{};  // 資格と params は渡さない
};

class Server {
public:
    struct Started {
        std::unique_ptr<Server> server{};  // 失敗なら空
        SetupError error = SetupError::none;
    };
    static Started start(ServerOptions options);
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    [[nodiscard]] std::uint16_t port() const;
    /** 張ってある接続の相手を PeerCheck で見直し、認めないものを切る。鍵の失効の後に呼ぶ。 */
    void recheck_peers();
    /** 待ち受けをやめて接続を閉じ、動いているハンドラが戻るのを待つ。重ねて呼んでよい。 */
    void stop();

private:
    struct Impl;
    explicit Server(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace lapilli::service
