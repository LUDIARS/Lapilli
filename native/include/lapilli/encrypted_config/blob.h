// Domain: native-common
#pragma once

#include "lapilli/expected.h"
#include "lapilli/json.hpp"

#include <cstdint>
#include <string_view>

namespace lapilli::encrypted_config {

enum class BlobError : std::uint8_t {
    InvalidBlob,
    UnsupportedVersion,
    InputTooLarge,
    InvalidJson,
    RandomFailed,
    KeyDerivationFailed,
    EncryptionFailed,
    DecryptionFailed,
    AllocationFailed,
};

[[nodiscard]] constexpr std::string_view to_string(BlobError error) noexcept {
    switch (error) {
        case BlobError::InvalidBlob: return "invalid encrypted config blob";
        case BlobError::UnsupportedVersion: return "unsupported encrypted config version";
        case BlobError::InputTooLarge: return "encrypted config input exceeds limits";
        case BlobError::InvalidJson: return "invalid encrypted config JSON";
        case BlobError::RandomFailed: return "encrypted config randomness failed";
        case BlobError::KeyDerivationFailed: return "encrypted config key derivation failed";
        case BlobError::EncryptionFailed: return "encrypted config encryption failed";
        case BlobError::DecryptionFailed: return "encrypted config decryption failed";
        case BlobError::AllocationFailed: return "encrypted config allocation failed";
    }
    return "encrypted config failed";
}

// v1 uses UTF-8 JSON and the default Lapilli JSON limits (16 MiB, depth 256).
[[nodiscard]] Expected<Json, BlobError> encrypt_json(const Json& value,
                                                     std::string_view master_secret);
// Validates the v1 envelope before deriving a key and verifies the GCM tag before parsing JSON.
[[nodiscard]] Expected<Json, BlobError> decrypt_json(const Json& blob,
                                                     std::string_view master_secret) noexcept;

} // namespace lapilli::encrypted_config
