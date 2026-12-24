// Domain: service-connection
// つないだ相手が、要求の後に任意のバイト列を返して切る。client は落ちず、要求の終わりをちょうど一度だけ知らせる。
#include "../../tests/service/server_fixture.hpp"
#include "lapilli/service/client.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <future>
#include <string>

using namespace lapilli::service;
using namespace lapilli::service::test;

namespace {

struct Target {
    RawServer server{{.identity = &server_identity()}};
    std::unique_ptr<Client> client;

    Target() {
        ClientOptions options{.host = "127.0.0.1", .port = server.port(), .identity = caller_identity(), .peer_check = registered({{key_of(server_identity()), "provider"}}), .service = "provider"};
        options.connection.max_frame_length = 4096;
        client = Client::create(std::move(options)).client;
        if (!client) std::abort();
    }
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    static Target target;
    std::promise<void> ended;
    // 二度目の終わりは promise の例外になり、下の数で見つかる
    const auto ends = std::make_shared<std::atomic<int>>(0);
    const auto end = [ends, &ended] {
        if (ends->fetch_add(1) == 0) ended.set_value();
        else std::abort();
    };
    const auto judge = [end](const portus::Json& body) {
        if (!body.is_object()) std::abort();
        if (body.find("more") != nullptr) return Next::pending;
        if (body.find("broken") != nullptr) return Next::broken;
        end();
        return Next::finished;
    };
    // 番号は接続ごとに 1 から始まるので、コーパスの応答はこの要求に当たる
    target.client->send({.operation = kEcho, .contract_version = 1, .service_auth = "SVC", .subject_auth = {}, .params = "\xa0"}, std::chrono::seconds(60),
                        {.response = judge, .error = [end](const Refused& refused) {
                             if (!refused.diagnostics.is_array()) std::abort();
                             end();
                         },
                         .push = judge, .lost = [end](Lost, const std::string&) { end(); }});
    auto connection = target.server.accept();
    if (!connection || !connection->receive()) std::abort();
    const std::string input(data, data + size);
    if (!input.empty()) connection->send(input);
    SSL_shutdown(connection->ssl());
    // client が閉じるのを待つ。閉じる前に次の要求を出すと、この接続に乗ってしまう
    while (connection->receive()) continue;
    connection.reset();
    ended.get_future().get();
    return 0;
}
