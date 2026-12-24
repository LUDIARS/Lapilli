// Domain: service-connection
// 認めた相手が、handshake の後に任意のバイト列を送ってくる。受け口は落ちず、壊れたフレームを返さず、ほかの接続を巻き込まない。
#include "../../tests/service/server_fixture.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>

using namespace lapilli::service;
using namespace lapilli::service::test;

namespace {

/** 操作は echo と、続きを 1 つ送るもの。検証器は「SVC」だけを通す。 */
struct Target {
    Station station;
    std::uint16_t port = 0;
    std::unique_ptr<RawPeer> healthy;

    Target() {
        station.options.connection.max_frame_length = 4096;
        station.options.log = {};
        station.options.verify = [](const Credentials& credentials) -> std::optional<Caller> {
            if (credentials.service_auth != "SVC") return std::nullopt;
            Caller caller{.service = "caller", .subject = std::nullopt};
            if (!credentials.subject_auth.empty()) caller.subject = "person";
            return caller;
        };
        station.on(kWork, [](Request&& request, const Reply& reply) {
            if (!request.params.is_object()) std::abort();
            reply.pending("\xa0", [reply, sent = false]() mutable -> std::optional<Push> {
                if (std::exchange(sent, true)) return std::nullopt;
                return Push{.body = "\xa0", .last = true};
            });
        });
        port = station.open();
        healthy = connect({.identity = &caller_identity()}, port);
    }
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    static Target target;
    const auto peer = connect({.identity = &caller_identity()}, target.port);
    if (!peer) std::abort();
    const std::string input(data, data + size);
    if (!input.empty()) peer->send(input);
    // 送り終えたことを知らせ、相手が閉じるまで読む (壊れたフレームなら例外)
    SSL_shutdown(peer->ssl());
    while (const auto frame = peer->receive()) {
        if (frame->kind == Kind::request) std::abort();
        if (frame->kind == Kind::error && !portus::decode_service_error(frame->body)) std::abort();
    }
    if (!target.healthy->alive()) std::abort();
    return 0;
}
