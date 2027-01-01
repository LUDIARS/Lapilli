// Domain: native-common
#include "lapilli/crypto.hpp"
#include "lapilli/encrypted_config/blob.h"
#include "lapilli/test/check.hpp"

#include <fstream>
#include <iterator>
#include <string>

namespace {
using lapilli::Json;
using namespace lapilli::encrypted_config;

Json fixture() {
    std::ifstream in(LAPILLI_BLOB_FIXTURE, std::ios::binary);
    return lapilli::json::parse(std::string(std::istreambuf_iterator<char>(in), {}));
}
} // namespace

LAPILLI_TEST("encrypted config reads the pinned Node fixture and legacy Base64 spelling") {
    const auto recorded = fixture();
    const auto master = recorded["master"].get<std::string>();
    const auto& secrets = recorded["config"]["secrets"];
    const auto first = decrypt_json(secrets["ANTHROPIC_API_KEY"], master);
    const auto second = decrypt_json(secrets["TIROCINIUM_DISCORD_BOT_TOKEN"], master);
    LAPILLI_CHECK(first && *first == "synthetic-test-value-1");
    LAPILLI_CHECK(second && *second == "日本語のテスト値");

    auto legacy = secrets["ANTHROPIC_API_KEY"];
    for (const char* field : {"salt", "iv", "tag", "data"}) {
        auto& encoded = legacy[field].get_ref<std::string&>();
        while (!encoded.empty() && encoded.back() == '=') encoded.pop_back();
        for (auto& c : encoded) {
            if (c == '+') c = '-';
            if (c == '/') c = '_';
        }
        encoded.insert(1, " \n");
    }
    const auto decoded = decrypt_json(legacy, master);
    LAPILLI_CHECK(decoded && first && *decoded == *first);
}

LAPILLI_TEST("encrypted config emits canonical fields and round trips JSON") {
    const Json value{{"label", "設定"}, {"values", Json::array({1, nullptr, true, ""})}};
    const auto first = encrypt_json(value, "test-only");
    const auto second = encrypt_json(value, "test-only");
    LAPILLI_CHECK(first && second);
    if (!first || !second) return;
    LAPILLI_CHECK((*first)["v"] == 1);
    LAPILLI_CHECK((*first)["salt"] != (*second)["salt"] && (*first)["iv"] != (*second)["iv"]);
    for (const auto& [name, size] : {std::pair{"salt", 16u}, {"iv", 12u}, {"tag", 16u}}) {
        const auto decoded = lapilli::crypto::base64_decode((*first)[name].get<std::string>());
        LAPILLI_CHECK(decoded && decoded->size() == size);
    }
    const auto round_trip = decrypt_json(*first, "test-only");
    LAPILLI_CHECK(round_trip && *round_trip == value);
}

LAPILLI_TEST("encrypted config rejects bad types versions sizes and authentication") {
    const auto result = encrypt_json("synthetic marker", "test-only");
    LAPILLI_CHECK(result.has_value());
    if (!result) return;
    const auto wrong = decrypt_json(*result, "incorrect");
    LAPILLI_CHECK(!wrong && wrong.error() == BlobError::DecryptionFailed);
    LAPILLI_CHECK(!wrong && to_string(wrong.error()) == "encrypted config decryption failed");
    auto modified = *result;
    modified["v"] = 2;
    const auto version = decrypt_json(modified, "test-only");
    LAPILLI_CHECK(!version && version.error() == BlobError::UnsupportedVersion);
    modified["v"] = "1";
    const auto wrong_type = decrypt_json(modified, "test-only");
    LAPILLI_CHECK(!wrong_type && wrong_type.error() == BlobError::InvalidBlob);
    for (const char* field : {"salt", "iv", "tag", "data"}) {
        modified = *result;
        modified.erase(field);
        const auto missing = decrypt_json(modified, "test-only");
        LAPILLI_CHECK(!missing && missing.error() == BlobError::InvalidBlob);
        modified = *result;
        auto& encoded = modified[field].get_ref<std::string&>();
        encoded[0] = encoded[0] == 'A' ? 'B' : 'A';
        const auto tampered = decrypt_json(modified, "test-only");
        LAPILLI_CHECK(!tampered && tampered.error() == BlobError::DecryptionFailed);
    }
    for (const char* field : {"salt", "iv", "tag"}) {
        modified = *result;
        modified[field] = "AA==";
        const auto length = decrypt_json(modified, "test-only");
        LAPILLI_CHECK(!length && length.error() == BlobError::InvalidBlob);
    }
    modified = *result;
    modified["data"] = std::string(((lapilli::json::JsonLimits{}.max_bytes + 2) / 3) * 4 + 1, 'A');
    const auto large = decrypt_json(modified, "test-only");
    LAPILLI_CHECK(!large && large.error() == BlobError::InputTooLarge);

    const auto bad_utf8 = encrypt_json(std::string(1, static_cast<char>(0xff)), "test-only");
    LAPILLI_CHECK(!bad_utf8 && bad_utf8.error() == BlobError::InvalidJson);
    Json nested = nullptr;
    for (std::size_t i = 0; i <= lapilli::json::JsonLimits{}.max_depth; ++i) {
        nested = Json::array({std::move(nested)});
    }
    const auto too_deep = encrypt_json(nested, "test-only");
    LAPILLI_CHECK(!too_deep && too_deep.error() == BlobError::InputTooLarge);
}

LAPILLI_TEST("encrypted config reports authenticated malformed JSON after verification") {
    std::ifstream in(LAPILLI_BLOB_INVALID_FIXTURE, std::ios::binary);
    const auto blob = lapilli::json::parse(std::string(std::istreambuf_iterator<char>(in), {}));
    const auto valid_tag = decrypt_json(blob, "synthetic-invalid-json");
    LAPILLI_CHECK(!valid_tag && valid_tag.error() == BlobError::InvalidJson);
    const auto wrong_key = decrypt_json(blob, "another-test-input");
    LAPILLI_CHECK(!wrong_key && wrong_key.error() == BlobError::DecryptionFailed);
}

LAPILLI_TEST("encrypted config budgets escaped JSON and encoded metadata") {
    constexpr auto max = lapilli::json::JsonLimits{}.max_bytes;
    const auto count = (max - 3) / 6;
    std::string value(count, '\x01');
    value.append(max - 3 - count * 6, 'a');
    LAPILLI_CHECK(encrypt_json(value, "test-only"));
    value.push_back('a');
    const auto limit = encrypt_json(value, "test-only");
    LAPILLI_CHECK(limit);
    const auto decoded = decrypt_json(*limit, "test-only");
    LAPILLI_CHECK(decoded && *decoded == value);
    value.push_back('a');
    const auto overflow = encrypt_json(value, "test-only");
    LAPILLI_CHECK(!overflow && overflow.error() == BlobError::InputTooLarge);

    const auto small = encrypt_json("", "test-only");
    LAPILLI_CHECK(small);
    for (const char* field : {"salt", "iv", "tag"}) {
        auto blob = *small;
        auto& encoded = blob[field].get_ref<std::string&>();
        encoded.insert(0, 255 - encoded.size(), ' ');
        LAPILLI_CHECK(decrypt_json(blob, "test-only"));
        encoded.insert(0, 1, ' ');
        LAPILLI_CHECK(decrypt_json(blob, "test-only"));
        encoded.insert(0, 1, ' ');
        const auto rejected = decrypt_json(blob, "test-only");
        LAPILLI_CHECK(!rejected && rejected.error() == BlobError::InputTooLarge);
    }
}

LAPILLI_TEST("authenticated JSON rejects raw NUL and BOM and keeps compatible JSON semantics") {
    std::ifstream in(LAPILLI_BLOB_JSON_FIXTURE, std::ios::binary);
    const auto cases = lapilli::json::parse(std::string(std::istreambuf_iterator<char>(in), {}));
    for (const char* name : {"bom", "raw_nul"}) {
        const auto result = decrypt_json(cases[name], "synthetic-json-boundary");
        LAPILLI_CHECK(!result && result.error() == BlobError::InvalidJson);
    }
    const auto result = decrypt_json(cases["valid"], "synthetic-json-boundary");
    LAPILLI_CHECK(result);
    LAPILLI_CHECK((*result)["nul"] == std::string("a\0b", 3));
    LAPILLI_CHECK((*result)["duplicate"] == 2);
    LAPILLI_CHECK((*result)["negative_zero"] == 0);
}
