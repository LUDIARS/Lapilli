// Domain: service-connection
#include "server_fixture.hpp"

#include <lapilli/test/check.hpp>

#include <array>
#include <chrono>
#include <thread>

using namespace lapilli::service;
using namespace lapilli::service::test;
using namespace std::chrono_literals;

LAPILLI_TEST("the server refuses TLS 1.2, missing or unknown keys, dates out of range and other protocols") {
    static const Identity stranger = make_identity("stranger");
    static const Identity expired = make_identity("expired", -7200, -3600);
    static const Identity early = make_identity("early", 3600, 7200);
    Station station;
    station.options.peer_check = registered({{key_of(caller_identity()), "caller"}, {key_of(expired), "expired"}, {key_of(early), "early"}});
    const auto port = station.open();
    const auto passes = [port](const PeerSetup& setup) {
        const auto peer = connect(setup, port);
        return peer && peer->alive();
    };
    LAPILLI_CHECK(passes({.identity = &caller_identity()}));
    LAPILLI_CHECK(!passes({.identity = &caller_identity(), .version = TLS1_2_VERSION}));
    LAPILLI_CHECK(!passes({.identity = nullptr}));
    LAPILLI_CHECK(!passes({.identity = &stranger}));
    LAPILLI_CHECK(!passes({.identity = &expired}));
    LAPILLI_CHECK(!passes({.identity = &early}));
    LAPILLI_CHECK(!passes({.identity = &caller_identity(), .alpn = "http/1.1"}));
    LAPILLI_CHECK(!passes({.identity = &caller_identity(), .alpn = "ludiars-service/1"}));
    LAPILLI_CHECK(!passes({.identity = &caller_identity(), .alpn = "ludiars-service/20"}));
    LAPILLI_CHECK(!passes({.identity = &caller_identity(), .alpn = ""}));

    // handshake と同時に送った要求も読まれない
    const auto peer = connect({.identity = &stranger}, port);
    if (peer) LAPILLI_CHECK_EQ(ask(*peer, 1, request_body(kEcho)), std::string("closed"));
    LAPILLI_CHECK_EQ(station.verified.load(), 0);
}

LAPILLI_TEST("a peer check that throws or returns an empty code refuses the peer") {
    Station throwing;
    throwing.options.peer_check = [](const PeerCertificate&) -> std::optional<std::string> { throw std::runtime_error("no answer"); };
    const auto first = connect({.identity = &caller_identity()}, throwing.open());
    LAPILLI_CHECK(!first || !first->alive());
    Station empty;
    empty.options.peer_check = [](const PeerCertificate&) -> std::optional<std::string> { return std::string(); };
    const auto second = connect({.identity = &caller_identity()}, empty.open());
    LAPILLI_CHECK(!second || !second->alive());
}

LAPILLI_TEST("the peer check sees the certificate and its key") {
    std::mutex mutex;
    PeerCertificate seen;
    Station station;
    station.options.peer_check = [&](const PeerCertificate& certificate) -> std::optional<std::string> {
        const std::lock_guard lock(mutex);
        seen = certificate;
        return "caller";
    };
    LAPILLI_CHECK(connect({.identity = &caller_identity()}, station.open())->alive());
    const std::lock_guard lock(mutex);
    LAPILLI_CHECK_EQ(seen.public_key_sha256, key_of(caller_identity()));
    LAPILLI_CHECK_EQ(seen.public_key_der.size(), std::size_t{44});  // Ed25519 の SPKI
    LAPILLI_CHECK(seen.der.size() > seen.public_key_der.size() && seen.der.contains(seen.public_key_der));
}

LAPILLI_TEST("early data is not accepted and no session can be resumed") {
    Station station;
    const auto port = station.open();
    const auto peer = connect({.identity = &caller_identity()}, port);
    LAPILLI_CHECK(peer->alive());
    const Held<SSL_SESSION> session(SSL_get1_session(peer->ssl()));
    LAPILLI_CHECK_EQ(SSL_SESSION_is_resumable(session.get()), 0);

    // 勝手に作った PSK で early data を送りつける
    const auto context = client_context({.identity = &caller_identity()});
    SSL_CTX_set_psk_use_session_callback(context.get(), [](SSL* ssl, const EVP_MD*, const unsigned char** id, std::size_t* id_size, SSL_SESSION** out) {
        static const std::array<unsigned char, 1> kName{'x'};
        static const std::array<unsigned char, 32> kKey{1};
        static const std::vector<unsigned char> kProtocol(portus::kServiceAlpn.begin(), portus::kServiceAlpn.end());
        static const std::array<unsigned char, 2> kAes128GcmSha256{0x13, 0x01};
        SSL_SESSION* made = SSL_SESSION_new();
        SSL_SESSION_set1_master_key(made, kKey.data(), kKey.size());
        SSL_SESSION_set_cipher(made, SSL_CIPHER_find(ssl, kAes128GcmSha256.data()));
        SSL_SESSION_set_protocol_version(made, TLS1_3_VERSION);
        SSL_SESSION_set_max_early_data(made, 1024);
        SSL_SESSION_set1_alpn_selected(made, kProtocol.data(), kProtocol.size());
        *id = kName.data();
        *id_size = kName.size();
        *out = made;
        return 1;
    });
    auto ssl = dial(context.get(), port);
    const auto early = frame_bytes(Kind::request, 1, request_body(kEcho));
    std::size_t written = 0;
    LAPILLI_CHECK_EQ(SSL_write_early_data(ssl.get(), early.data(), early.size(), &written), 1);
    LAPILLI_CHECK_EQ(written, early.size());
    const bool connected = SSL_connect(ssl.get()) == 1;
    LAPILLI_CHECK(SSL_get_early_data_status(ssl.get()) != SSL_EARLY_DATA_ACCEPTED);
    if (connected) (void)RawPeer(std::move(ssl)).alive();
    LAPILLI_CHECK_EQ(station.verified.load(), 0);
}

LAPILLI_TEST("a connection does not outlive the certificate it was accepted with") {
    const Identity brief = make_identity("brief", -7200, 2);
    Station station;
    station.options.peer_check = registered({{key_of(brief), "caller"}});
    const auto peer = connect({.identity = &brief}, station.open());
    LAPILLI_CHECK(peer && peer->alive());
    LAPILLI_CHECK(!peer->receive());
    station.server->stop();
    LAPILLI_CHECK(station.text().contains("期限"));
}

LAPILLI_TEST("recheck_peers cuts only the peers that are no longer accepted") {
    std::atomic<bool> revoked = false;
    Station station;
    station.options.peer_check = [&revoked, known = station.options.peer_check](const PeerCertificate& certificate) {
        auto service = known(certificate);
        if (revoked && service == "other") service.reset();
        return service;
    };
    const auto port = station.open();
    const auto caller = connect({.identity = &caller_identity()}, port);
    const auto other = connect({.identity = &other_identity()}, port);
    LAPILLI_CHECK(caller->alive() && other->alive());
    station.server->recheck_peers();
    LAPILLI_CHECK(caller->alive() && other->alive());
    revoked = true;
    station.server->recheck_peers();
    LAPILLI_CHECK(!other->receive());
    LAPILLI_CHECK(caller->alive());
}

LAPILLI_TEST("a peer that never finishes the handshake is cut, and does not take the place of others") {
    Station station;
    station.options.connection.handshake_timeout = 300ms;
    station.options.max_handshakes = 1;
    const auto port = station.open();
    const auto context = client_context({.identity = &caller_identity()});
    const auto silent = dial(context.get(), port);
    char byte = 0;
    LAPILLI_CHECK(BIO_read(SSL_get_rbio(silent.get()), &byte, 1) <= 0);  // 相手が切るまで待つ
    LAPILLI_CHECK(connect({.identity = &caller_identity()}, port)->alive());
    station.server->stop();
    LAPILLI_CHECK(station.text().contains("handshake"));
}

LAPILLI_TEST("connections over the limit are refused") {
    Station station;
    station.options.max_connections = 1;
    const auto port = station.open();
    auto first = connect({.identity = &caller_identity()}, port);
    LAPILLI_CHECK(first->alive());
    const auto second = connect({.identity = &caller_identity()}, port);
    LAPILLI_CHECK(!second || !second->alive());
    LAPILLI_CHECK(first->alive());
}

LAPILLI_TEST("a server does not start without what it needs") {
    const auto error_with = [](const std::function<void(ServerOptions&)>& change) {
        Station station;
        change(station.options);
        return Server::start(station.options).error;
    };
    LAPILLI_CHECK(error_with([](ServerOptions&) {}) == SetupError::none);
    LAPILLI_CHECK(error_with([](ServerOptions& o) { o.peer_check = {}; }) == SetupError::peer_check);
    LAPILLI_CHECK(error_with([](ServerOptions& o) { o.verify = {}; }) == SetupError::verifier);
    LAPILLI_CHECK(error_with([](ServerOptions& o) { o.identity.certificate_pem = "x"; }) == SetupError::certificate);
    LAPILLI_CHECK(error_with([](ServerOptions& o) { o.identity.private_key_pem = "x"; }) == SetupError::private_key);
    LAPILLI_CHECK(error_with([](ServerOptions& o) { o.identity.private_key_pem = other_identity().private_key_pem; }) == SetupError::key_mismatch);
    LAPILLI_CHECK(error_with([](ServerOptions& o) { o.address = "localhost"; }) == SetupError::address);
    LAPILLI_CHECK(error_with([](ServerOptions& o) { o.workers = 0; }) == SetupError::limits);
    LAPILLI_CHECK(error_with([](ServerOptions& o) { o.connection.max_frame_length = 1023; }) == SetupError::limits);
    LAPILLI_CHECK(error_with([](ServerOptions& o) { o.connection.max_buffered = o.connection.max_frame_length; }) == SetupError::limits);
    LAPILLI_CHECK(error_with([](ServerOptions& o) { o.connection.ping_interval = 0ms; }) == SetupError::limits);
    LAPILLI_CHECK(error_with([](ServerOptions& o) { o.operations.push_back(o.operations.front()); }) == SetupError::operations);
    LAPILLI_CHECK(error_with([](ServerOptions& o) { o.operations.front().handle = {}; }) == SetupError::operations);
    LAPILLI_CHECK(error_with([](ServerOptions& o) { o.operations.front().errors.busy = 0; }) == SetupError::operations);
    LAPILLI_CHECK(error_with([](ServerOptions& o) { o.operations.front().contract_versions.clear(); }) == SetupError::operations);
    Station running;
    const auto port = running.open();
    LAPILLI_CHECK(error_with([port](ServerOptions& o) { o.port = port; }) == SetupError::listen);
    LAPILLI_CHECK(!public_key_sha256("x"));
}
