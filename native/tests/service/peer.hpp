// Domain: service-connection
// 接続部の相手役。製品側の Link を使わず、OpenSSL だけでその場限りの鍵を作り、生のフレームをやり取りする。
#pragma once

#include "lapilli/service/setup.hpp"

#include <lorica/checked_integer.hpp>
#include <portus/service_frame.hpp>

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lapilli::service::test {

using portus::ServiceFrame;
using Kind = portus::ServiceFrameKind;

struct Release {
    void operator()(BIO* p) const { BIO_free_all(p); }
    void operator()(EVP_PKEY* p) const { EVP_PKEY_free(p); }
    void operator()(X509* p) const { X509_free(p); }
    void operator()(SSL_CTX* p) const { SSL_CTX_free(p); }
    void operator()(SSL* p) const { SSL_free(p); }
    void operator()(SSL_SESSION* p) const { SSL_SESSION_free(p); }
};
template <class T>
using Held = std::unique_ptr<T, Release>;

inline std::string text_of(BIO* bio) {
    char* data = nullptr;
    const long size = BIO_get_mem_data(bio, &data);
    return std::string(data, static_cast<std::size_t>(size));
}

/** 自己署名の Ed25519。有効期間は今から見た秒数。 */
inline Identity make_identity(const std::string& name, long valid_from = -7200, long valid_until = 3600) {
    const Held<EVP_PKEY> key(EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519"));
    const Held<X509> certificate(X509_new());
    X509_set_version(certificate.get(), 2);
    ASN1_INTEGER_set(X509_get_serialNumber(certificate.get()), 1);
    X509_gmtime_adj(X509_getm_notBefore(certificate.get()), valid_from);
    X509_gmtime_adj(X509_getm_notAfter(certificate.get()), valid_until);
    X509_set_pubkey(certificate.get(), key.get());
    const std::vector<unsigned char> common_name(name.begin(), name.end());
    X509_NAME* subject = X509_get_subject_name(certificate.get());
    X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_UTF8, common_name.data(), lorica::narrow<int>(common_name.size()).value(), -1, 0);
    X509_set_issuer_name(certificate.get(), subject);
    if (X509_sign(certificate.get(), key.get(), nullptr) == 0) throw std::runtime_error("cannot sign a test certificate");
    const Held<BIO> certificate_pem(BIO_new(BIO_s_mem()));
    const Held<BIO> key_pem(BIO_new(BIO_s_mem()));
    PEM_write_bio_X509(certificate_pem.get(), certificate.get());
    PEM_write_bio_PrivateKey(key_pem.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr);
    return {.certificate_pem = text_of(certificate_pem.get()), .private_key_pem = text_of(key_pem.get())};
}

inline std::string key_of(const Identity& identity) { return public_key_sha256(identity.certificate_pem).value(); }

/** 登録した公開鍵だけを認める。 */
inline PeerCheck registered(std::map<std::string, std::string> services) {
    return [services = std::move(services)](const PeerCertificate& certificate) -> std::optional<std::string> {
        const auto found = services.find(certificate.public_key_sha256);
        if (found == services.end()) return std::nullopt;
        return found->second;
    };
}

struct PeerSetup {
    const Identity* identity = nullptr;                      // 無ければ鍵を示さない
    std::string alpn = std::string(portus::kServiceAlpn);  // 空なら示さない
    int version = TLS1_3_VERSION;
};

inline void apply(SSL_CTX* context, const PeerSetup& setup) {
    SSL_CTX_set_min_proto_version(context, setup.version);
    SSL_CTX_set_max_proto_version(context, setup.version);
    if (setup.identity == nullptr) return;
    const Held<BIO> certificate_pem(BIO_new_mem_buf(setup.identity->certificate_pem.data(), -1));
    const Held<BIO> key_pem(BIO_new_mem_buf(setup.identity->private_key_pem.data(), -1));
    const Held<X509> certificate(PEM_read_bio_X509(certificate_pem.get(), nullptr, nullptr, nullptr));
    const Held<EVP_PKEY> key(PEM_read_bio_PrivateKey(key_pem.get(), nullptr, nullptr, nullptr));
    if (SSL_CTX_use_certificate(context, certificate.get()) != 1 || SSL_CTX_use_PrivateKey(context, key.get()) != 1) throw std::runtime_error("cannot use the test identity");
}

inline std::string frame_bytes(Kind kind, std::uint32_t id, std::string_view body = {}) { return portus::encode_service_frame(kind, id, body).value(); }

/** 1 本の接続。待つ読み書き。 */
class RawPeer {
public:
    explicit RawPeer(Held<SSL> ssl) : ssl_(std::move(ssl)) {}

    bool send(std::string_view bytes) {
        std::size_t written = 0;
        return SSL_write_ex(ssl_.get(), bytes.data(), bytes.size(), &written) == 1 && written == bytes.size();
    }
    bool send(Kind kind, std::uint32_t id, std::string_view body = {}) { return send(frame_bytes(kind, id, body)); }
    /** 切れたら空。 */
    std::optional<ServiceFrame> receive() {
        for (;;) {
            if (auto frame = reader_.next()) return frame;
            if (reader_.failed()) throw std::runtime_error("the peer sent a broken frame");
            char chunk[4096];
            const int size = SSL_read(ssl_.get(), chunk, sizeof(chunk));
            if (size <= 0) return std::nullopt;
            reader_.append(std::string_view(chunk, static_cast<std::size_t>(size)));
        }
    }
    /** 相手がフレームを処理しているか。 */
    bool alive() {
        if (!send(Kind::ping, 77)) return false;
        const auto pong = receive();
        return pong && pong->kind == Kind::pong && pong->request_id == 77 && pong->body.empty();
    }
    [[nodiscard]] SSL* ssl() const { return ssl_.get(); }

private:
    Held<SSL> ssl_;
    portus::ServiceFrameReader reader_{std::size_t{1} << 20};
};

inline Held<SSL_CTX> client_context(const PeerSetup& setup) {
    Held<SSL_CTX> context(SSL_CTX_new(TLS_client_method()));
    apply(context.get(), setup);
    if (!setup.alpn.empty()) {
        std::vector<unsigned char> list(1, lorica::narrow<unsigned char>(setup.alpn.size()).value());
        list.insert(list.end(), setup.alpn.begin(), setup.alpn.end());
        SSL_CTX_set_alpn_protos(context.get(), list.data(), lorica::narrow<unsigned int>(list.size()).value());
    }
    return context;
}
inline Held<SSL> over(SSL_CTX* context, BIO* socket) {
    Held<SSL> ssl(SSL_new(context));
    SSL_set_bio(ssl.get(), socket, socket);
    return ssl;
}
/** 小さい書き込みが続いても、相手の遅延 ACK を待たせない。 */
inline void send_at_once(const SSL* ssl) { BIO_set_tcp_ndelay(static_cast<int>(SSL_get_fd(ssl)), 1); }
inline Held<SSL> dial(SSL_CTX* context, std::uint16_t port) {
    BIO* socket = BIO_new_connect(("127.0.0.1:" + std::to_string(port)).c_str());
    auto ssl = over(context, socket);
    if (BIO_do_connect(socket) != 1) throw std::runtime_error("cannot connect to the test server");
    send_at_once(ssl.get());
    return ssl;
}
/** handshake に失敗したら空。TLS 1.3 では server の拒否が後から届くので、通ったかは alive で確かめる。 */
inline std::unique_ptr<RawPeer> connect(const PeerSetup& setup, std::uint16_t port) {
    const auto context = client_context(setup);
    auto ssl = dial(context.get(), port);
    if (SSL_connect(ssl.get()) != 1) return nullptr;
    return std::make_unique<RawPeer>(std::move(ssl));
}

/** サービスの振りをする受け口。相手の証明書は求めるが確かめない。 */
class RawServer {
public:
    explicit RawServer(PeerSetup setup) : setup_(std::move(setup)), context_(SSL_CTX_new(TLS_server_method())), listener_(BIO_new_accept("127.0.0.1:0")) {
        apply(context_.get(), setup_);
        SSL_CTX_set_verify(context_.get(), SSL_VERIFY_PEER, [](int, X509_STORE_CTX*) { return 1; });
        const std::vector<unsigned char> name(setup_.alpn.begin(), setup_.alpn.end());
        alpn_ = name;
        SSL_CTX_set_alpn_select_cb(context_.get(), select, this);
        if (BIO_do_accept(listener_.get()) != 1) throw std::runtime_error("cannot listen");
    }
    [[nodiscard]] std::uint16_t port() const { return static_cast<std::uint16_t>(std::strtoul(BIO_get_accept_port(listener_.get()), nullptr, 10)); }
    /** handshake に失敗したら空。 */
    std::unique_ptr<RawPeer> accept() {
        if (BIO_do_accept(listener_.get()) != 1) throw std::runtime_error("cannot accept");
        BIO* socket = BIO_pop(listener_.get());
        auto ssl = over(context_.get(), socket);
        send_at_once(ssl.get());
        if (SSL_accept(ssl.get()) != 1) return nullptr;
        return std::make_unique<RawPeer>(std::move(ssl));
    }

private:
    static int select(SSL*, const unsigned char** out, unsigned char* size, const unsigned char*, unsigned int, void* self) {
        const auto& alpn = static_cast<RawServer*>(self)->alpn_;
        if (alpn.empty()) return SSL_TLSEXT_ERR_NOACK;
        *out = alpn.data();
        *size = lorica::narrow<unsigned char>(alpn.size()).value();
        return SSL_TLSEXT_ERR_OK;
    }
    PeerSetup setup_;
    std::vector<unsigned char> alpn_;
    Held<SSL_CTX> context_;
    Held<BIO> listener_;
};

/** 切れた相手への書き込みで、試験のプロセスごと落ちないように。 */
inline const bool kIgnoreSigpipe = [] {
#ifdef SIGPIPE
    std::signal(SIGPIPE, SIG_IGN);
#endif
    return true;
}();

} // namespace lapilli::service::test
