// Domain: service-connection
// 接続 1 本ごとの上限と時間。server と client で同じものを使う。
#pragma once

#include <chrono>
#include <cstddef>

namespace lapilli::service {

struct ConnectionLimits {
    /** フレームの length の上限。超えるフレームは body を読まずに接続を切る。1 KiB 〜 16 MiB。 */
    std::size_t max_frame_length = std::size_t{1024} * 1024;
    /** 相手が読まずに溜まった送信待ちの上限 (bytes)。超えたら接続を切る。フレーム 2 つ分以上。 */
    std::size_t max_buffered = std::size_t{8} * 1024 * 1024;
    /** TCP がつながってから handshake が済むまで。 */
    std::chrono::milliseconds handshake_timeout{5000};
    /** 最後に揃ったフレームからこの時間が経てば ping を送る。 */
    std::chrono::milliseconds ping_interval{30000};
    /** ping に pong が返るまで。過ぎたら接続を切る。 */
    std::chrono::milliseconds pong_timeout{10000};
};

/** 範囲の内か。始めるときに確かめる。 */
bool valid(const ConnectionLimits& limits);

} // namespace lapilli::service
