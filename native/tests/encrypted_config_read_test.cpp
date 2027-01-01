// Domain: native-common
#include "lapilli/encrypted_config/read.h"
#include "lapilli/fs.hpp"
#include "lapilli/test/check.hpp"

namespace {
namespace ec = lapilli::encrypted_config;
using ec::ReadError;

const std::filesystem::path fixture(LAPILLI_CONFIG_READ_FIXTURE);
constexpr auto master = "synthetic-read-integration-master";
constexpr auto expected = "synthetic-string-設定";

void check_error(const lapilli::Expected<ec::ResolvedConfig, ReadError>& result, ReadError error) {
    LAPILLI_CHECK(!result);
    if (!result) LAPILLI_CHECK(result.error() == error);
}

lapilli::Json sample() {
    return lapilli::json::parse(
        lapilli::fs::read_file_or_throw(fixture, ec::max_config_file_bytes));
}
} // namespace

LAPILLI_TEST("reads old-Node standard v1 and own string keys from the same file repeatedly") {
    const auto before = lapilli::fs::read_file_or_throw(fixture, ec::max_config_file_bytes);
    for (int run = 0; run < 2; ++run) {
        const auto value = ec::read_config_strict(fixture, master);
        LAPILLI_CHECK(value);
        if (!value) return;
        LAPILLI_CHECK((*value).size() == 3);
        LAPILLI_CHECK((*value).at("secret") == expected);
        LAPILLI_CHECK((*value).at("__proto__") == "literal-own-key");
        LAPILLI_CHECK((*value).at("plain") == "126");
    }
    LAPILLI_CHECK(lapilli::fs::read_file_or_throw(fixture, ec::max_config_file_bytes) == before);
    check_error(ec::read_config_strict(fixture / "missing.json", master), ReadError::Missing);
    check_error(ec::read_config_strict(fixture.parent_path(), master), ReadError::IoError);
}

LAPILLI_TEST("rejects invalid JSON, sections, plain value types and cross-section duplicates") {
    for (auto bad : {"", "{", "\xEF\xBB\xBF{}", "{]"})
        check_error(ec::parse_config_strict(bad, master), ReadError::InvalidJson);
    const std::string raw_nul("{}", 3);
    check_error(ec::parse_config_strict(raw_nul, master), ReadError::InvalidJson);
    for (auto bad :
         {"null", "[]", "{}", R"({"plain":[],"secrets":{}})", R"({"plain":{},"secrets":null})"})
        check_error(ec::parse_config_strict(bad, master), ReadError::InvalidStructure);
    check_error(ec::parse_config_strict(R"({"plain":{"k":1},"secrets":{}})", master),
                ReadError::InvalidValue);
    auto config = sample();
    config["plain"]["secret"] = "duplicate";
    check_error(ec::parse_config_strict(lapilli::json::stringify(config), master),
                ReadError::DuplicateKey);
    const auto empty = ec::parse_config_strict(R"({"plain":{},"secrets":{}})", master);
    LAPILLI_CHECK(empty && (*empty).empty());
}

LAPILLI_TEST("rejects unknown versions, nonstandard lengths, wrong keys and tampering") {
    const auto original = sample();
    auto config = original;
    auto read = [&] { return ec::parse_config_strict(lapilli::json::stringify(config), master); };
    config["secrets"]["secret"]["v"] = 2;
    check_error(read(), ReadError::UnsupportedVersion);
    for (const char* field : {"salt", "iv", "tag"}) {
        config = original;
        config["secrets"]["secret"][field] = "AA==";
        check_error(read(), ReadError::InvalidBlob);
    }
    config = original;
    config["secrets"]["secret"].erase("tag");
    check_error(read(), ReadError::InvalidBlob);
    check_error(ec::read_config_strict(fixture, "synthetic-wrong-master"),
                ReadError::DecryptionFailed);

    const auto number = ec::encrypt_json(42, master);
    LAPILLI_CHECK(number);
    if (!number) return;
    config = original;
    config["secrets"]["secret"] = *number;
    check_error(read(), ReadError::InvalidValue);
    auto& tag = config["secrets"]["secret"]["tag"].get_ref<std::string&>();
    tag.front() = tag.front() == 'A' ? 'B' : 'A';
    check_error(read(), ReadError::DecryptionFailed);
    LAPILLI_CHECK(ec::to_string(ReadError::DecryptionFailed) ==
                  "encrypted config secret could not be decrypted");
}

LAPILLI_TEST("enforces document bytes and depth at their boundaries") {
    std::string doc = R"({"plain":{},"secrets":{}})";
    doc.resize(ec::max_config_file_bytes, ' ');
    LAPILLI_CHECK(ec::parse_config_strict(doc, master));
    doc.push_back(' ');
    check_error(ec::parse_config_strict(doc, master), ReadError::InputTooLarge);

    constexpr auto depth = lapilli::json::JsonLimits{}.max_depth;
    std::string nested = R"({"plain":{},"secrets":{},"extra":)";
    nested.append(depth - 1, '[');
    nested += "0";
    nested.append(depth - 1, ']');
    nested += "}";
    LAPILLI_CHECK(ec::parse_config_strict(nested, master));
    nested.insert(nested.find('['), "[");
    nested.insert(nested.rfind(']'), "]");
    check_error(ec::parse_config_strict(nested, master), ReadError::InputTooLarge);
}
