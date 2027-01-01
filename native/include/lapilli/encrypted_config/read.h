// Domain: native-common
#pragma once

#include "lapilli/encrypted_config/blob.h"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <map>
#include <string>

namespace lapilli::encrypted_config {

using ResolvedConfig = std::map<std::string, std::string, std::less<>>;
inline constexpr std::size_t max_config_file_bytes = 32u << 20;

enum class ReadError {
    Missing,
    IoError,
    InputTooLarge,
    InvalidJson,
    InvalidStructure,
    DuplicateKey,
    InvalidValue,
    InvalidBlob,
    UnsupportedVersion,
    DecryptionFailed,
    AllocationFailed,
};

[[nodiscard]] constexpr std::string_view to_string(ReadError error) noexcept {
    switch (error) {
        case ReadError::Missing: return "encrypted config file is missing";
        case ReadError::IoError: return "encrypted config file cannot be read";
        case ReadError::InputTooLarge: return "encrypted config file exceeds limits";
        case ReadError::InvalidJson: return "encrypted config file is not valid JSON";
        case ReadError::InvalidStructure: return "encrypted config file has an invalid structure";
        case ReadError::DuplicateKey: return "encrypted config key is in both sections";
        case ReadError::InvalidValue: return "encrypted config value is not a string";
        case ReadError::InvalidBlob: return "encrypted config secret has an invalid blob";
        case ReadError::UnsupportedVersion:
            return "encrypted config secret has an unsupported version";
        case ReadError::DecryptionFailed: return "encrypted config secret could not be decrypted";
        case ReadError::AllocationFailed: return "encrypted config allocation failed";
    }
    return "encrypted config read failed";
}

// Resolve the entire document or return an error. Values are UTF-8 strings.
[[nodiscard]] Expected<ResolvedConfig, ReadError> parse_config_strict(
    std::string_view document, std::string_view master_secret) noexcept;

// The caller supplies a trusted local path and the already resolved master secret.
[[nodiscard]] Expected<ResolvedConfig, ReadError> read_config_strict(
    const std::filesystem::path& path, std::string_view master_secret) noexcept;

} // namespace lapilli::encrypted_config
