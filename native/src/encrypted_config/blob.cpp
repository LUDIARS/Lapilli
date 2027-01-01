// Domain: native-common
#include "lapilli/encrypted_config/blob.h"

#include "../core/json_internal.h"
#include "lapilli/crypto.hpp"
#include "lapilli/text.hpp"

#include <openssl/evp.h>

#include <memory>
#include <new>
#include <stdexcept>
#include <string>

namespace lapilli::encrypted_config {
namespace {

constexpr std::size_t kSaltBytes = 16;
constexpr std::size_t kIvBytes = 12;
constexpr std::size_t kTagBytes = 16;
constexpr std::size_t kKeyBytes = 32;
constexpr std::size_t kMaxMetadataFieldBytes = 256;
constexpr json::JsonLimits kJsonLimits{};
constexpr std::size_t kMaxEncodedBytes = ((kJsonLimits.max_bytes + 2) / 3) * 4;

struct SensitiveBuffer {
    std::string bytes;
    ~SensitiveBuffer() { crypto::cleanse(bytes); }
};

using CipherContext = std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)>;

unsigned char* bytes(std::string& text) { return reinterpret_cast<unsigned char*>(text.data()); }

const unsigned char* bytes(const std::string& text) {
    return reinterpret_cast<const unsigned char*>(text.data());
}

bool derive_key(std::string_view secret, const std::string& salt, std::string& key) {
    return EVP_PBE_scrypt(secret.empty() ? "" : secret.data(), secret.size(), bytes(salt),
                          salt.size(), 16384, 8, 1, 32u << 20, bytes(key), key.size()) == 1;
}

// Tirocinium's legacy decoder accepts both alphabets, skips nonalphabet characters,
// and stops at the first '='. Normalize that spelling before calling OpenSSL.
std::string decode_legacy(std::string_view input,
                          std::optional<std::size_t> expected_bytes = std::nullopt) {
    std::string base64;
    base64.reserve(input.size());
    for (const char c : input) {
        if (c == '=') break;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '+' || c == '/') {
            base64.push_back(c);
        } else if (c == '-' || c == '_') {
            base64.push_back(c == '-' ? '+' : '/');
        }
    }
    if (base64.size() % 4 == 1) base64.pop_back();
    if (base64.empty()) return {};
    const auto padding = (4 - base64.size() % 4) % 4;
    base64.append(padding, '=');
    const auto decoded_capacity = base64.size() / 4 * 3;
    if (expected_bytes && decoded_capacity - padding != *expected_bytes) return {};
    std::string decoded(decoded_capacity, '\0');
    const int count =
        EVP_DecodeBlock(bytes(decoded), bytes(base64), static_cast<int>(base64.size()));
    if (count < 0) return {};
    decoded.resize(static_cast<std::size_t>(count) - padding);
    return decoded;
}

std::optional<BlobError> validate_json(const Json& value, std::size_t depth,
                                       std::size_t& remaining) {
    if (remaining == 0 || depth > kJsonLimits.max_depth) return BlobError::InputTooLarge;
    --remaining;
    if (value.is_string() && !text::is_valid_utf8(value.get_ref<const std::string&>())) {
        return BlobError::InvalidJson;
    }
    if (value.is_binary() || value.is_discarded()) return BlobError::InvalidJson;
    if (!value.is_structured()) return {};
    if (depth == kJsonLimits.max_depth) return BlobError::InputTooLarge;
    for (auto it = value.begin(); it != value.end(); ++it) {
        if (value.is_object()) {
            if (remaining == 0) return BlobError::InputTooLarge;
            --remaining;
            if (!text::is_valid_utf8(it.key())) return BlobError::InvalidJson;
        }
        if (auto error = validate_json(it.value(), depth + 1, remaining)) return error;
    }
    return {};
}

} // namespace

Expected<Json, BlobError> encrypt_json(const Json& value, std::string_view master_secret) try {
    auto remaining = kJsonLimits.max_elements;
    if (auto error = validate_json(value, 0, remaining)) return Unexpected(*error);
    SensitiveBuffer plain;
    json::detail::stringify_bounded(value, plain.bytes, kJsonLimits.max_bytes);
    std::string salt;
    std::string iv;
    try {
        salt = crypto::random_bytes(kSaltBytes);
        iv = crypto::random_bytes(kIvBytes);
    } catch (const crypto::CryptoError&) {
        return Unexpected(BlobError::RandomFailed);
    }
    SensitiveBuffer key{std::string(kKeyBytes, '\0')};
    if (!derive_key(master_secret, salt, key.bytes))
        return Unexpected(BlobError::KeyDerivationFailed);

    CipherContext ctx(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    std::string data(plain.bytes.size() + EVP_MAX_BLOCK_LENGTH, '\0');
    std::string tag(kTagBytes, '\0');
    int written = 0;
    int final = 0;
    if (!ctx ||
        EVP_EncryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, bytes(key.bytes), bytes(iv)) !=
            1 ||
        EVP_EncryptUpdate(ctx.get(), bytes(data), &written, bytes(plain.bytes),
                          static_cast<int>(plain.bytes.size())) != 1 ||
        EVP_EncryptFinal_ex(ctx.get(), bytes(data) + written, &final) != 1 ||
        EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_GET_TAG, kTagBytes, tag.data()) != 1) {
        return Unexpected(BlobError::EncryptionFailed);
    }
    data.resize(static_cast<std::size_t>(written + final));
    // Own the flat fields directly so partial construction only destroys scalars.
    Json::object_t envelope;
    auto& fields = static_cast<Json::object_t::Container&>(envelope);
    fields.reserve(5);
    fields.emplace_back("v", 1);
    fields.emplace_back("salt", crypto::base64_encode(salt));
    fields.emplace_back("iv", crypto::base64_encode(iv));
    fields.emplace_back("tag", crypto::base64_encode(tag));
    fields.emplace_back("data", crypto::base64_encode(data));
    return Json(std::move(envelope));
} catch (const json::JsonError&) {
    return Unexpected(BlobError::InputTooLarge);
} catch (const std::length_error&) {
    return Unexpected(BlobError::InputTooLarge);
} catch (const std::bad_alloc&) {
    return Unexpected(BlobError::AllocationFailed);
} catch (...) {
    return Unexpected(BlobError::EncryptionFailed);
}

Expected<Json, BlobError> decrypt_json(const Json& blob, std::string_view master_secret) noexcept
    try {
    if (!blob.is_object() || !blob.contains("v") || !blob["v"].is_number()) {
        return Unexpected(BlobError::InvalidBlob);
    }
    if (blob["v"] != 1) return Unexpected(BlobError::UnsupportedVersion);
    for (const char* field : {"salt", "iv", "tag", "data"}) {
        if (!blob.contains(field) || !blob[field].is_string())
            return Unexpected(BlobError::InvalidBlob);
        const auto limit =
            std::string_view(field) == "data" ? kMaxEncodedBytes : kMaxMetadataFieldBytes;
        if (blob[field].get_ref<const std::string&>().size() > limit) {
            return Unexpected(BlobError::InputTooLarge);
        }
    }
    const auto salt = decode_legacy(blob["salt"].get_ref<const std::string&>(), kSaltBytes);
    const auto iv = decode_legacy(blob["iv"].get_ref<const std::string&>(), kIvBytes);
    auto tag = decode_legacy(blob["tag"].get_ref<const std::string&>(), kTagBytes);
    if (salt.size() != kSaltBytes || iv.size() != kIvBytes || tag.size() != kTagBytes) {
        return Unexpected(BlobError::InvalidBlob);
    }
    const auto data = decode_legacy(blob["data"].get_ref<const std::string&>());
    if (data.size() > kJsonLimits.max_bytes) return Unexpected(BlobError::InputTooLarge);

    SensitiveBuffer key{std::string(kKeyBytes, '\0')};
    if (!derive_key(master_secret, salt, key.bytes))
        return Unexpected(BlobError::KeyDerivationFailed);
    CipherContext ctx(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    SensitiveBuffer plain{std::string(data.size() + EVP_MAX_BLOCK_LENGTH, '\0')};
    int written = 0;
    int final = 0;
    if (!ctx ||
        EVP_DecryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, bytes(key.bytes), bytes(iv)) !=
            1 ||
        EVP_DecryptUpdate(ctx.get(), bytes(plain.bytes), &written, bytes(data),
                          static_cast<int>(data.size())) != 1 ||
        EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_TAG, kTagBytes, tag.data()) != 1 ||
        EVP_DecryptFinal_ex(ctx.get(), bytes(plain.bytes) + written, &final) != 1) {
        return Unexpected(BlobError::DecryptionFailed);
    }
    const std::string_view plaintext(plain.bytes.data(), static_cast<std::size_t>(written + final));
    if (plaintext.starts_with("\xEF\xBB\xBF") || plaintext.find('\0') != std::string_view::npos) {
        return Unexpected(BlobError::InvalidJson);
    }
    try {
        return json::detail::parse_config_json(plaintext, kJsonLimits);
    } catch (const json::JsonError& error) {
        if (error.kind() == json::JsonErrorKind::too_large ||
            error.kind() == json::JsonErrorKind::too_deep) {
            return Unexpected(BlobError::InputTooLarge);
        }
        return Unexpected(BlobError::InvalidJson);
    }
} catch (const std::length_error&) {
    return Unexpected(BlobError::InputTooLarge);
} catch (const std::bad_alloc&) {
    return Unexpected(BlobError::AllocationFailed);
} catch (...) {
    return Unexpected(BlobError::DecryptionFailed);
}

} // namespace lapilli::encrypted_config
