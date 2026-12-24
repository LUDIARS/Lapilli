// Domain: service-connection
#include "tls_context.hpp"

#include "lapilli/crypto.hpp"

#include <lorica/checked_integer.hpp>
#include <portus/service_frame.hpp>

#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <utility>

namespace lapilli::service {

namespace {

struct Release {
    void operator()(BIO* p) const noexcept { BIO_free(p); }
    void operator()(X509* p) const noexcept { X509_free(p); }
    void operator()(EVP_PKEY* p) const noexcept { EVP_PKEY_free(p); }
    void operator()(unsigned char* p) const noexcept { OPENSSL_free(p); }
};
template <class T>
using Owned = std::unique_ptr<T, Release>;

constexpr std::string_view kAlpn = portus::kServiceAlpn;
static_assert(!kAlpn.empty() && kAlpn.size() < 256);

/** ALPN の一覧の形 (長さ 1 バイトと名前)。 */
constexpr auto kAlpnList = [] {
    std::array<unsigned char, kAlpn.size() + 1> list{};
    list[0] = static_cast<unsigned char>(kAlpn.size());
    std::ranges::transform(kAlpn, list.begin() + 1, [](char c) { return static_cast<unsigned char>(c); });
    return list;
}();
constexpr unsigned int kAlpnListSize{kAlpnList.size()};

bool is_alpn(const unsigned char* name, std::size_t size) { return name != nullptr && std::equal(kAlpnList.begin() + 1, kAlpnList.end(), name, name + size); }

/** 鍵に合言葉があっても端末に聞きに行かない。 */
int no_passphrase(char*, int, int, void*) noexcept { return -1; }

Owned<BIO> memory(const std::string& text) {
    const auto size = lorica::narrow<int>(text.size());
    if (!size) return nullptr;
    return Owned<BIO>(BIO_new_mem_buf(text.data(), *size));
}

Owned<X509> read_certificate(const std::string& pem) {
    const auto bio = memory(pem);
    Owned<X509> out(bio ? PEM_read_bio_X509(bio.get(), nullptr, no_passphrase, nullptr) : nullptr);
    ERR_clear_error();
    return out;
}

/** i2d_* の結果を文字列に写す。失敗なら空。 */
std::string copy_der(int size, unsigned char* raw) {
    const Owned<unsigned char> bytes(raw);
    if (size <= 0 || raw == nullptr) return {};
    return std::string(raw, raw + size);
}

std::optional<PeerCertificate> describe(X509* certificate) {
    PeerCertificate out;
    unsigned char* raw = nullptr;
    int size = i2d_X509(certificate, &raw);
    out.der = copy_der(size, raw);
    raw = nullptr;
    size = i2d_X509_PUBKEY(X509_get_X509_PUBKEY(certificate), &raw);
    out.public_key_der = copy_der(size, raw);
    if (out.der.empty() || out.public_key_der.empty()) return std::nullopt;
    out.public_key_sha256 = crypto::sha256_hex(out.public_key_der);
    return out;
}

int choose_alpn(SSL*, const unsigned char** out, unsigned char* out_size, const unsigned char* in, unsigned int in_size, void*) noexcept {
    for (unsigned int at = 0; at < in_size && in[at] <= in_size - at - 1; at += 1U + in[at]) {
        if (!is_alpn(in + at + 1, in[at])) continue;
        *out = in + at + 1;
        *out_size = in[at];
        return SSL_TLSEXT_ERR_OK;
    }
    return SSL_TLSEXT_ERR_ALERT_FATAL;
}

SetupError use_identity(SSL_CTX* context, const Identity& identity) {
    const auto certificate = read_certificate(identity.certificate_pem);
    if (!certificate) return SetupError::certificate;
    const auto bio = memory(identity.private_key_pem);
    const Owned<EVP_PKEY> key(bio ? PEM_read_bio_PrivateKey(bio.get(), nullptr, no_passphrase, nullptr) : nullptr);
    if (!key) return SetupError::private_key;
    if (X509_check_private_key(certificate.get(), key.get()) != 1) return SetupError::key_mismatch;
    if (SSL_CTX_use_certificate(context, certificate.get()) != 1 || SSL_CTX_use_PrivateKey(context, key.get()) != 1) return SetupError::tls;
    return SetupError::none;
}

bool lock_down(SSL_CTX* context) {
    if (SSL_CTX_set_min_proto_version(context, TLS1_3_VERSION) != 1 || SSL_CTX_set_max_proto_version(context, TLS1_3_VERSION) != 1) return false;
    // 再開した接続では相手の証明書を確かめ直さないので、チケットもセッションの使い回しも持たない
    SSL_CTX_set_options(context, SSL_OP_NO_TICKET | SSL_OP_NO_COMPRESSION);
    SSL_CTX_set_session_cache_mode(context, SSL_SESS_CACHE_OFF);
    return SSL_CTX_set_num_tickets(context, 0) == 1 && SSL_CTX_set_max_early_data(context, 0) == 1 && SSL_CTX_set_recv_max_early_data(context, 0) == 1;
}

} // namespace

std::optional<std::string> public_key_sha256(const std::string& certificate_pem) {
    const auto certificate = read_certificate(certificate_pem);
    if (!certificate) return std::nullopt;
    auto described = describe(certificate.get());
    ERR_clear_error();
    if (!described) return std::nullopt;
    return std::move(described->public_key_sha256);
}

namespace detail {

TlsContext::TlsContext(Side side, PeerCheck check)
    : context_(side == Side::server ? boost::asio::ssl::context::tlsv13_server : boost::asio::ssl::context::tlsv13_client), check_(std::move(check)) {}

std::unique_ptr<TlsContext> TlsContext::create(Side side, const Identity& identity, PeerCheck check, SetupError& error) {
    const auto fail = [&error](SetupError reason) {
        ERR_clear_error();
        error = reason;
        return nullptr;
    };
    if (!check) return fail(SetupError::peer_check);
    std::unique_ptr<TlsContext> out;
    try {
        out.reset(new TlsContext(side, std::move(check)));
    } catch (const boost::system::system_error&) {
        return fail(SetupError::tls);
    }
    SSL_CTX* const context = out->context_.native_handle();
    if (!lock_down(context)) return fail(SetupError::tls);
    if (const auto reason = use_identity(context, identity); reason != SetupError::none) return fail(reason);
    SSL_CTX_set_verify(context, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
    SSL_CTX_set_cert_verify_callback(context, &TlsContext::verify, out.get());
    if (side == Side::server) {
        SSL_CTX_set_alpn_select_cb(context, choose_alpn, nullptr);
    } else if (SSL_CTX_set_alpn_protos(context, kAlpnList.data(), kAlpnListSize) != 0) {
        // この関数だけ成功が 0
        return fail(SetupError::tls);
    }
    return out;
}

std::optional<Peer> TlsContext::judge(const SSL* ssl, X509* certificate) const {
    if (ssl == nullptr || certificate == nullptr) return std::nullopt;
    // ALPN を示さない相手には選択のコールバックが呼ばれないので、ここで併せて見る
    const unsigned char* name = nullptr;
    unsigned int size = 0;
    SSL_get0_alpn_selected(ssl, &name, &size);
    if (!is_alpn(name, size)) return std::nullopt;
    if (X509_cmp_current_time(X509_get0_notBefore(certificate)) >= 0) return std::nullopt;
    int days = 0;
    int seconds = 0;
    if (ASN1_TIME_diff(&days, &seconds, nullptr, X509_get0_notAfter(certificate)) != 1) return std::nullopt;
    const auto left = std::chrono::days(days) + std::chrono::seconds(seconds);
    if (left <= std::chrono::seconds(0)) return std::nullopt;
    auto described = describe(certificate);
    if (!described) return std::nullopt;
    auto service = check_(*described);
    if (!service || service->empty()) return std::nullopt;
    const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
    return Peer{.service = std::move(*service), .certificate = std::move(*described), .expires_at = now + left};
}

/** OpenSSL の証明書検証を丸ごと置き換える。 */
int TlsContext::verify(X509_STORE_CTX* store, void* self) noexcept {
    try {
        const auto* ssl = static_cast<const SSL*>(X509_STORE_CTX_get_ex_data(store, SSL_get_ex_data_X509_STORE_CTX_idx()));
        if (static_cast<const TlsContext*>(self)->judge(ssl, X509_STORE_CTX_get0_cert(store))) return 1;
    } catch (...) {
        // 確かめられなければ通さない (下で拒む)
        ERR_clear_error();
    }
    X509_STORE_CTX_set_error(store, X509_V_ERR_CERT_REJECTED);
    return 0;
}

std::optional<Peer> TlsContext::peer(const SSL* ssl) const noexcept {
    try {
        const Owned<X509> certificate(SSL_get1_peer_certificate(ssl));
        auto out = judge(ssl, certificate.get());
        ERR_clear_error();
        return out;
    } catch (...) {
        // 確かめられない相手は、居ないものとして扱う
        return std::nullopt;
    }
}

bool TlsContext::still_accepted(const Peer& peer) const noexcept {
    try {
        return check_(peer.certificate) == peer.service;
    } catch (...) {
        // 確かめられなければ認めない
        return false;
    }
}

} // namespace detail

} // namespace lapilli::service
