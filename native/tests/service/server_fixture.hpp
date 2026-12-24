// Domain: service-connection
// 受け口の試験の土台。受け口と、そこで見えたことをまとめて持つ。
// Thread-safety: thread-compatible。verified / handled / text() だけは、ハンドラが動いている間も読める。
#pragma once

#include "lapilli/service/server.hpp"
#include "peer.hpp"

#include <portus/cbor.hpp>

#include <atomic>
#include <mutex>
#include <stdexcept>
#include <string>

namespace lapilli::service::test {

inline constexpr std::uint16_t kEcho = 0x7f01;
inline constexpr std::uint16_t kWork = 0x7f02;
inline constexpr ContractErrors kErrors{.version_unsupported = 0x7f01, .unauthenticated = 0x7f02, .busy = 0x7f03, .unavailable = 0x7f04};
inline const std::string kServiceSecret = "SECRET-service-credential";
inline const std::string kPersonSecret = "SECRET-person-proof";

inline const Identity& caller_identity() {
    static const Identity value = make_identity("caller");
    return value;
}
inline const Identity& other_identity() {
    static const Identity value = make_identity("other");
    return value;
}
inline const Identity& server_identity() {
    static const Identity value = make_identity("provider");
    return value;
}

inline std::string cbor(const portus::Json& value) { return portus::cbor_encode(value).bytes.value(); }
inline portus::Json json(std::string_view bytes) { return portus::cbor_decode(bytes).value.value(); }

inline std::string request_body(std::uint16_t operation, std::string_view params = "\xa0", std::string_view service = kServiceSecret, std::string_view subject = "", std::uint16_t version = 1) {
    return portus::encode_service_request({.operation = operation, .contract_version = version, .service_auth = service, .subject_auth = subject, .params = params}).value();
}

/** 応答の種別。error なら番号の名前。 */
inline std::string outcome(const std::optional<ServiceFrame>& frame) {
    if (!frame) return "closed";
    if (frame->kind == Kind::response) return "response";
    if (frame->kind == Kind::push) return "push";
    if (frame->kind != Kind::error) return "?";
    const auto error = portus::decode_service_error(frame->body);
    if (!error) return "broken error";
    switch (error->code) {
    case 0x0001: return "malformed";
    case 0x0002: return "unknown operation";
    case kErrors.version_unsupported: return "version";
    case kErrors.unauthenticated: return "unauthenticated";
    case kErrors.busy: return error->retryable ? "busy" : "busy without retryable";
    case kErrors.unavailable: return "unavailable";
    default: return std::to_string(error->code);
    }
}
inline std::string ask(RawPeer& peer, std::uint32_t id, std::string_view body) {
    peer.send(Kind::request, id, body);
    const auto frame = peer.receive();
    if (frame && frame->request_id != id) return "wrong id";
    return outcome(frame);
}

/** ハンドラが参照する物は、これより先に宣言する (壊すときに、動いているハンドラを待つ)。 */
struct Station {
    std::atomic<int> verified = 0;
    std::atomic<int> handled = 0;
    std::mutex mutex;
    std::string log;
    ServerOptions options;
    std::unique_ptr<Server> server;  // 最初に壊す

    Station() {
        options.address = "127.0.0.1";
        options.identity = server_identity();
        options.peer_check = registered({{key_of(caller_identity()), "caller"}, {key_of(other_identity()), "other"}});
        options.verify = [this](const Credentials& credentials) { return verify(credentials); };
        options.connection.max_frame_length = 65536;
        options.log = [this](const std::string& line) {
            const std::lock_guard lock(mutex);
            log += line + "\n";
        };
        on(kEcho, [](Request&& request, const Reply& reply) { reply.finish(cbor(request.params)); });
    }
    void on(std::uint16_t number, std::function<void(Request&&, Reply)> handle) {
        options.operations.push_back({.number = number, .contract_versions = {1}, .errors = kErrors, .handle = [this, handle = std::move(handle)](Request&& request, Reply reply) {
                                          handled += 1;
                                          handle(std::move(request), std::move(reply));
                                      }});
    }
    std::uint16_t open() {
        auto started = Server::start(options);
        if (!started.server) throw std::runtime_error("cannot start: " + std::string(to_string(started.error)));
        server = std::move(started.server);
        return server->port();
    }
    std::optional<Caller> verify(const Credentials& credentials) {
        verified += 1;
        if (credentials.connected_key != key_of(credentials.connected_service == "caller" ? caller_identity() : other_identity())) throw std::runtime_error("wrong key");
        if (credentials.service_auth == "throw") throw std::runtime_error(kServiceSecret);
        if (credentials.service_auth != kServiceSecret) return std::nullopt;
        Caller caller{.service = "caller", .subject = std::nullopt};
        if (credentials.subject_auth == kPersonSecret) caller.subject = "person-1";
        return caller;
    }
    std::string text() {
        const std::lock_guard lock(mutex);
        return log;
    }
};

} // namespace lapilli::service::test
