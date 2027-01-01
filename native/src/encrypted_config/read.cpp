// Domain: native-common
#include "lapilli/encrypted_config/read.h"

#include "../core/json_internal.h"
#include "lapilli/crypto.hpp"
#include "lapilli/fs.hpp"

#include <new>
#include <system_error>

namespace lapilli::encrypted_config {
namespace {

constexpr json::JsonLimits kFileLimits{.max_bytes = max_config_file_bytes};

struct ConfigDocument {
    Json value;
    ~ConfigDocument() { json::detail::clear_config_tree(value); }
};

struct WorkingConfig {
    ResolvedConfig values;
    ~WorkingConfig() {
        for (auto& entry : values) crypto::cleanse(entry.second);
    }
};

ReadError blob_failure(BlobError error) noexcept {
    switch (error) {
        case BlobError::UnsupportedVersion: return ReadError::UnsupportedVersion;
        case BlobError::InputTooLarge: return ReadError::InputTooLarge;
        case BlobError::AllocationFailed: return ReadError::AllocationFailed;
        case BlobError::InvalidBlob: return ReadError::InvalidBlob;
        default: return ReadError::DecryptionFailed;
    }
}

} // namespace

Expected<ResolvedConfig, ReadError> parse_config_strict(std::string_view document,
                                                        std::string_view master_secret) noexcept
    try {
    if (document.size() > kFileLimits.max_bytes) return Unexpected(ReadError::InputTooLarge);
    if (document.starts_with("\xEF\xBB\xBF") || document.find('\0') != std::string_view::npos)
        return Unexpected(ReadError::InvalidJson);

    ConfigDocument config{json::detail::parse_config_json(document, kFileLimits)};
    const auto& root = config.value;
    if (!root.is_object() || !root.contains("plain") || !root["plain"].is_object() ||
        !root.contains("secrets") || !root["secrets"].is_object()) {
        return Unexpected(ReadError::InvalidStructure);
    }
    WorkingConfig result;
    for (const auto& [key, value] : root["plain"].items()) {
        if (!value.is_string()) return Unexpected(ReadError::InvalidValue);
        result.values.try_emplace(key, value.get_ref<const std::string&>());
    }
    for (const auto& [key, blob] : root["secrets"].items()) {
        if (result.values.contains(key)) return Unexpected(ReadError::DuplicateKey);
        auto decrypted = decrypt_json(blob, master_secret);
        if (!decrypted) return Unexpected(blob_failure(decrypted.error()));
        ConfigDocument value{*std::move(decrypted)};
        if (!value.value.is_string()) return Unexpected(ReadError::InvalidValue);
        auto& text = value.value.get_ref<std::string&>();
        try {
            result.values.try_emplace(key, std::move(text));
        } catch (...) {
            crypto::cleanse(text);
            throw;
        }
    }
    return std::move(result.values);
} catch (const json::JsonError& error) {
    if (error.kind() == json::JsonErrorKind::too_large ||
        error.kind() == json::JsonErrorKind::too_deep) {
        return Unexpected(ReadError::InputTooLarge);
    }
    return Unexpected(ReadError::InvalidJson);
} catch (const std::bad_alloc&) {
    return Unexpected(ReadError::AllocationFailed);
} catch (...) {
    return Unexpected(ReadError::IoError);
}

Expected<ResolvedConfig, ReadError> read_config_strict(const std::filesystem::path& path,
                                                       std::string_view master_secret) noexcept
    try {
    std::error_code error;
    const auto status = std::filesystem::status(path, error);
    if (error == std::errc::no_such_file_or_directory || error == std::errc::not_a_directory ||
        status.type() == std::filesystem::file_type::not_found) {
        return Unexpected(ReadError::Missing);
    }
    if (error || !std::filesystem::is_regular_file(status)) return Unexpected(ReadError::IoError);

    auto file = fs::read_file(path, max_config_file_bytes);
    switch (file.status) {
        case fs::ReadStatus::missing: return Unexpected(ReadError::Missing);
        case fs::ReadStatus::too_large: return Unexpected(ReadError::InputTooLarge);
        case fs::ReadStatus::io_error: return Unexpected(ReadError::IoError);
        case fs::ReadStatus::ok: break;
    }
    auto result = parse_config_strict(file.bytes, master_secret);
    crypto::cleanse(file.bytes);
    return result;
} catch (const std::bad_alloc&) {
    return Unexpected(ReadError::AllocationFailed);
} catch (...) {
    return Unexpected(ReadError::IoError);
}

} // namespace lapilli::encrypted_config
