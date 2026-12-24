// Domain: service-connection
// 呼ばれた側のチェーンを Server に載せる (AIFormat protocol/stateful-process-chain.md)。
// 木と受付台帳の決まりは Portus の ChainHost が持つ。ここは、時計・排他・送り出し・保存の順だけを受け持つ。
//
// 使い方
//   1. ChainEntrance に操作の宣言と、権限と params の確かめ、始め方を書く
//   2. operations() の結果を ServerOptions::operations に足す (ReadChain と CancelChain も入る)
//   3. begin が呼ばれたら、advance で根を始めて単位を足す。作業が進むたびに advance を呼ぶ
//   規定時間での pending、push、期限、保持、ReadChain、CancelChain は、ここが行う
//
// Thread-safety: thread-safe。
//   - check と begin は Server の働き手の糸から呼ばれる
//   - stop・save・forget は、ここの糸 1 本から順に呼ばれる。長く待つと、期限と push が遅れる
//   - ChainHostOptions::subject_valid と、advance に渡した関数は、錠を持ったまま呼ばれる。その中からこの部品を呼ばない
#pragma once

#include "lapilli/service/server.hpp"

#include <portus/chain_host.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace lapilli::service {

/** チェーンの操作 1 つ。 */
struct ChainEntrance {
    portus::ChainOperation declaration{};       // API の定義に書いた宣言
    ContractErrors errors{};                    // その契約の番号
    std::vector<std::string> not_compared{};  // 同じ要求かを比べないときの、ctx のほかの key (契約が外に置いた waitMs など)
    /** 権限と params を確かめる。断るなら error の中身。ctx の形はもう確かめてある。空なら何も断らない。 */
    std::function<std::optional<Refusal>(const Request& request)> check{};
    /** 新しく受け付けた。例外で終わったら、根を failed (interrupted) にする。 */
    std::function<void(const portus::ChainKey& key, const Request& request)> begin{};
};

struct ChainServiceOptions {
    portus::ChainHostOptions host{};  // max_body_bytes は max_frame_length から決める
    std::size_t max_frame_length = ConnectionLimits{}.max_frame_length;  // Server の ConnectionLimits と同じ値
    /** 止めるべき単位。止まったら advance で confirm_cancelled を呼ぶ。空なら、作業が終わるのを待つ。 */
    std::function<void(const portus::ChainKey& key, std::span<const std::string> units)> stop{};
    /** durable なチェーンの記録を書く。書けなければ false (1 秒後にやり直す)。durable の操作があるなら必須。 */
    std::function<bool(const portus::ChainRecord& record)> save{};
    /** 保存した記録が要らなくなった。 */
    std::function<void(const portus::ChainKey& key)> forget{};
    std::function<void(const std::string&)> log{};  // 資格と params は渡さない
    std::function<std::int64_t()> now_ms{};         // UNIX エポックのミリ秒。空なら OS の時計
};

class ChainService {
public:
    explicit ChainService(ChainServiceOptions options);
    ~ChainService();
    ChainService(const ChainService&) = delete;
    ChainService& operator=(const ChainService&) = delete;

    /**
     * Server に渡す操作。ReadChain と CancelChain を足して返すので、一つの Server には一度だけ使う。
     * 宣言が足りない操作 (begin が無い、durable なのに save が無い) は handle を空にするので、Server::start が operations で断る。
     */
    [[nodiscard]] std::vector<Operation> operations(std::vector<ChainEntrance> entrances) const;
    /** 起動時に、Server を始める前に呼ぶ。途中だったチェーンは interrupted で終える。偽なら記録が使えない。 */
    [[nodiscard]] bool restore(const portus::ChainRecord& record, const portus::ChainOperation& declaration);

    /** 木を進め、送れるものを送る。保持が終わった・知らない key なら false で、act を呼ばない。 */
    bool advance(const portus::ChainKey& key, const std::function<void(portus::ChainTree& tree, std::int64_t now_ms)>& act);
    /** ほかのサービスを呼ぶ単位 (req を付けて足したもの) に渡す ctx。 */
    [[nodiscard]] std::optional<portus::ChainContext> child_context(const portus::ChainKey& key, const std::string& unit) const;

    /** 利用者の証明が失効した。 */
    void revoke_subject(const std::string& subject);
    /** Cernere とのセッションが切れた。 */
    void revoke_all_subjects();

    /** 糸を止める。この後は期限も push も進まない。Server を止めた後に呼ぶ。重ねて呼んでよい。 */
    void stop();

private:
    struct Core;
    std::shared_ptr<Core> core_;
};

} // namespace lapilli::service
