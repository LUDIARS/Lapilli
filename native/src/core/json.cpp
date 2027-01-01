// Domain: native-common
#include "json_internal.h"

#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lapilli::json {

namespace {

constexpr std::uint64_t kExact = 9007199254740992ULL; // 2^53

[[noreturn]] void fail(JsonErrorKind kind, const std::string& what) { throw JsonError(kind, what); }

// nlohmann_json flattens nonempty containers into an allocating stack during destruction.
// Clear nested containers first when parsing bounded configuration input.
void clear_bounded_tree(Json& value) noexcept {
    if (!value.is_structured()) return;
    for (auto& child : value) clear_bounded_tree(child);
    value.clear();
}

// Builds the tree from nlohmann's SAX events. ordered_json's object insert (operator[] / emplace)
// searches the whole object for the key first, which makes parsing an object of n keys O(n^2):
// a few MiB of text with a million short keys would keep a thread busy for minutes. Each open
// object here keeps a hash index of its keys and appends to the underlying vector directly.
// Equal keys keep the first position and the last value (what nlohmann's own parser produces),
// or fail as duplicate_key under parse_strict.
class TreeBuilder {
public:
    TreeBuilder(lorica::input_budget& budget, bool reject_duplicate_keys,
                bool clear_without_allocation)
        : budget_(budget),
          reject_duplicates_(reject_duplicate_keys),
          clear_without_allocation_(clear_without_allocation) {}

    ~TreeBuilder() {
        if (clear_without_allocation_) clear_bounded_tree(root_);
    }

    bool null() { return scalar(Json(nullptr)); }
    bool boolean(bool value) { return scalar(Json(value)); }
    bool number_integer(Json::number_integer_t value) { return scalar(Json(value)); }
    bool number_unsigned(Json::number_unsigned_t value) { return scalar(Json(value)); }
    bool number_float(Json::number_float_t value, const std::string& /*text*/) { return scalar(Json(value)); }
    bool string(std::string& value) { return scalar(Json(std::move(value))); }
    bool binary(Json::binary_t& value) { return scalar(Json::binary(std::move(value))); }
    bool start_object(std::size_t /*elements*/) { return open(Json::object()); }
    bool start_array(std::size_t /*elements*/) { return open(Json::array()); }
    bool end_object() { return close(); }
    bool end_array() { return close(); }
    bool key(std::string& name) {
        if (!budget_.consume(0, 1, 0)) fail(JsonErrorKind::too_large, "JSON has more values than its budget");
        Frame& frame = open_.back();
        auto& members = static_cast<Json::object_t::Container&>(frame.node->get_ref<Json::object_t&>());
        const auto [slot, added] = frame.keys.try_emplace(name, members.size());
        if (!added && reject_duplicates_) fail(JsonErrorKind::duplicate_key, "JSON object has a duplicate key");
        if (added) {
            if (clear_without_allocation_ && members.size() == members.capacity()) {
                grow_config_object(members);
            }
            members.emplace_back(std::move(name), nullptr);
        }
        frame.slot = slot->second;
        return true;
    }
    bool parse_error(std::size_t /*position*/, const std::string& /*token*/, const Json::exception& error) {
        fail(JsonErrorKind::invalid, error.what());
    }

    Json take() { return std::move(root_); }

private:
    static void grow_config_object(Json::object_t::Container& members) {
        // The keys are const in ordered_json's vector pairs. Copy keys before moving
        // values, so a throwing allocation only destroys null values in replacement.
        Json::object_t::Container replacement;
        replacement.reserve(members.empty() ? 1 : 2 * members.size());
        for (const auto& member : members) replacement.emplace_back(member.first, nullptr);
        for (std::size_t i = 0; i < members.size(); ++i) {
            replacement[i].second = std::move(members[i].second);
        }
        members.swap(replacement);
    }

    struct Frame {
        Json* node;
        std::unordered_map<std::string, std::size_t> keys; // objects only
        std::size_t slot = 0;                               // member the next value fills (objects only)
    };

    Json* place(Json&& value) {
        if (open_.empty()) {
            root_ = std::move(value);
            return &root_;
        }
        Frame& parent = open_.back();
        if (parent.node->is_array()) {
            auto& items = parent.node->get_ref<Json::array_t&>();
            items.push_back(std::move(value));
            return &items.back();
        }
        auto& members = static_cast<Json::object_t::Container&>(parent.node->get_ref<Json::object_t&>());
        Json& member = members[parent.slot].second;
        if (clear_without_allocation_) clear_bounded_tree(member);
        member = std::move(value);
        return &member;
    }
    bool scalar(Json&& value) {
        if (!budget_.consume(0, 1, 0)) fail(JsonErrorKind::too_large, "JSON has more values than its budget");
        place(std::move(value));
        return true;
    }
    bool open(Json&& container) {
        if (!budget_.permits_depth(open_.size() + 1)) fail(JsonErrorKind::too_deep, "JSON nests deeper than its budget");
        if (!budget_.consume(0, 1, 1)) fail(JsonErrorKind::too_large, "JSON has more values than its budget");
        // A container's address stays put while it is open: its parent gets no new element until it closes.
        open_.push_back(Frame{place(std::move(container)), {}, 0});
        return true;
    }
    bool close() {
        open_.pop_back();
        return true;
    }

    lorica::input_budget& budget_;
    bool reject_duplicates_;
    bool clear_without_allocation_;
    Json root_;
    std::vector<Frame> open_;
};

Json parse_charged(std::string_view text, lorica::input_budget& budget, bool reject_duplicate_keys,
                   bool clear_without_allocation = false) {
    if (!budget.consume(text.size(), 0, 1)) fail(JsonErrorKind::too_large, "JSON text exceeds its byte budget");
    TreeBuilder builder(budget, reject_duplicate_keys, clear_without_allocation);
    try {
        if (!Json::sax_parse(text.begin(), text.end(), &builder, Json::input_format_t::json, /*strict=*/true, /*ignore_comments=*/false))
            fail(JsonErrorKind::invalid, "JSON text is not valid");
    } catch (const nlohmann::json::exception& error) {
        fail(JsonErrorKind::invalid, error.what());
    }
    return builder.take();
}

// True when valid JSON text has the number token "-0" (not "-0.5", "-0e1": those are doubles).
bool has_negative_zero_integer(std::string_view text) noexcept {
    bool in_string = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (in_string) {
            if (c == '\\') ++i;
            else if (c == '"') in_string = false;
        } else if (c == '"') {
            in_string = true;
        } else if (c == '-' && i + 1 < text.size() && text[i + 1] == '0') {
            const char next = i + 2 < text.size() ? text[i + 2] : ' ';
            if (next != '.' && next != 'e' && next != 'E') return true;
        }
    }
    return false;
}

} // namespace

const char* kind_name(JsonErrorKind kind) noexcept {
    switch (kind) {
    case JsonErrorKind::too_large: return "too_large";
    case JsonErrorKind::too_deep: return "too_deep";
    case JsonErrorKind::invalid: return "invalid";
    case JsonErrorKind::duplicate_key: return "duplicate_key";
    }
    return "invalid";
}

Json parse(std::string_view text, lorica::input_budget& budget) { return parse_charged(text, budget, false); }

Json parse_strict(std::string_view text, const StrictOptions& options) {
    // nlohmann skips a UTF-8 BOM; RFC 8259 forbids sending one, and a signed text must have one reading.
    if (text.substr(0, 3) == "\xEF\xBB\xBF") fail(JsonErrorKind::invalid, "JSON text starts with a byte order mark");
    lorica::input_budget budget(options.limits.budget());
    Json value = parse_charged(text, budget, true);
    if (!options.negative_zero_as_integer && has_negative_zero_integer(text))
        fail(JsonErrorKind::invalid, "JSON has the integer -0");
    return value;
}

Json parse(std::string_view text, const JsonLimits& limits) {
    lorica::input_budget budget(limits.budget());
    return parse(text, budget);
}

void detail::clear_config_tree(Json& value) noexcept { clear_bounded_tree(value); }

Json detail::parse_config_json(std::string_view text, const JsonLimits& limits) {
    lorica::input_budget budget(limits.budget());
    return parse_charged(text, budget, false, true);
}

std::optional<Json> try_parse(std::string_view text, const JsonLimits& limits, std::string* why, JsonErrorKind* kind) {
    try {
        return parse(text, limits);
    } catch (const JsonError& error) {
        if (why != nullptr) *why = error.what();
        if (kind != nullptr) *kind = error.kind();
        return std::nullopt;
    }
}

std::string number_to_js_string(double value) {
    if (std::isnan(value)) return "NaN";
    if (std::isinf(value)) return value > 0 ? "Infinity" : "-Infinity";
    if (value == 0) return "0";
    if (std::fabs(value) < 9007199254740992.0 && std::trunc(value) == value) return std::to_string(static_cast<std::int64_t>(value));
    std::array<char, 64> buffer{};
    // Shortest round-trip digits in scientific form: d[.ddd]e[+-]x (ECMAScript Number::toString).
    auto [end, error] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), std::fabs(value), std::chars_format::scientific);
    if (error != std::errc()) return "NaN";
    std::string_view text(buffer.data(), static_cast<std::size_t>(end - buffer.data()));
    const auto e = text.find('e');
    std::string digits;
    for (char c : text.substr(0, e))
        if (c != '.') digits.push_back(c);
    int exponent = 0;
    {
        std::string_view exp_text = text.substr(e + 1);
        if (!exp_text.empty() && exp_text.front() == '+') exp_text.remove_prefix(1);
        std::from_chars(exp_text.data(), exp_text.data() + exp_text.size(), exponent);
    }
    while (digits.size() > 1 && digits.back() == '0') digits.pop_back();
    const int k = static_cast<int>(digits.size());
    const int n = exponent + 1;
    std::string out = value < 0 ? "-" : "";
    if (k <= n && n <= 21) {
        out += digits;
        out.append(static_cast<std::size_t>(n - k), '0');
    } else if (0 < n && n <= 21) {
        out += digits.substr(0, static_cast<std::size_t>(n));
        out += '.';
        out += digits.substr(static_cast<std::size_t>(n));
    } else if (-6 < n && n <= 0) {
        out += "0.";
        out.append(static_cast<std::size_t>(-n), '0');
        out += digits;
    } else {
        out += digits.substr(0, 1);
        if (k > 1) {
            out += '.';
            out += digits.substr(1);
        }
        out += 'e';
        out += n - 1 >= 0 ? '+' : '-';
        out += std::to_string(std::abs(n - 1));
    }
    return out;
}

std::string number_to_json(double value) { return std::isfinite(value) ? number_to_js_string(value) : "null"; }

double js_number_value(const Json& value) {
    if (value.is_number_float()) return value.get<double>();
    if (value.is_number_unsigned()) return static_cast<double>(value.get<std::uint64_t>());
    if (value.is_number_integer()) return static_cast<double>(value.get<std::int64_t>());
    return std::numeric_limits<double>::quiet_NaN();
}

namespace {

template <class Output>
void write_string(Output& out, std::string_view text) {
    static constexpr const char* hex = "0123456789abcdef";
    out += '"';
    for (unsigned char c : text) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                out += "\\u00";
                out += hex[c >> 4];
                out += hex[c & 0xf];
            } else {
                out += static_cast<char>(c);
            }
        }
    }
    out += '"';
}

template <class Output>
void write_number(Output& out, const Json& value) {
    if (value.is_number_float()) {
        out += number_to_json(value.get<double>());
        return;
    }
    if (value.is_number_unsigned()) {
        const auto u = value.get<std::uint64_t>();
        out += u <= kExact ? std::to_string(u) : number_to_js_string(static_cast<double>(u));
        return;
    }
    const auto i = value.get<std::int64_t>();
    const auto magnitude = i < 0 ? static_cast<std::uint64_t>(-(i + 1)) + 1 : static_cast<std::uint64_t>(i);
    out += magnitude <= kExact ? std::to_string(i) : number_to_js_string(static_cast<double>(i));
}

template <class Output>
void write(Output& out, const Json& value, int indent, int level) {
    auto newline = [&](int depth) {
        out += '\n';
        out.append(static_cast<std::size_t>(indent) * static_cast<std::size_t>(depth), ' ');
    };
    switch (value.type()) {
    case Json::value_t::null:
    case Json::value_t::discarded:
    case Json::value_t::binary:
        out += "null";
        break;
    case Json::value_t::boolean:
        out += value.get<bool>() ? "true" : "false";
        break;
    case Json::value_t::number_integer:
    case Json::value_t::number_unsigned:
    case Json::value_t::number_float:
        write_number(out, value);
        break;
    case Json::value_t::string: write_string(out, value.get_ref<const std::string&>()); break;
    case Json::value_t::array: {
        if (value.empty()) {
            out += "[]";
            break;
        }
        out += '[';
        bool first = true;
        for (const auto& item : value) {
            if (!first) out += ',';
            first = false;
            if (indent > 0) newline(level + 1);
            write(out, item, indent, level + 1);
        }
        if (indent > 0) newline(level);
        out += ']';
        break;
    }
    case Json::value_t::object: {
        if (value.empty()) {
            out += "{}";
            break;
        }
        out += '{';
        bool first = true;
        for (const auto& [key, item] : value.items()) {
            if (!first) out += ',';
            first = false;
            if (indent > 0) newline(level + 1);
            write_string(out, key);
            out += indent > 0 ? ": " : ":";
            write(out, item, indent, level + 1);
        }
        if (indent > 0) newline(level);
        out += '}';
        break;
    }
    }
}

class OutputBudget {
public:
    explicit OutputBudget(std::size_t limit) : remaining_(limit) {}

    void operator+=(char) { charge(1); }
    void operator+=(std::string_view text) { charge(text.size()); }
    void append(std::size_t count, char) { charge(count); }
    std::size_t remaining() const { return remaining_; }

private:
    void charge(std::size_t count) {
        if (count > remaining_)
            fail(JsonErrorKind::too_large, "JSON output exceeds its byte budget");
        remaining_ -= count;
    }

    std::size_t remaining_;
};

} // namespace

void append_json_string(std::string& out, std::string_view text) { write_string(out, text); }

void append_json_number(std::string& out, double value) { out += number_to_json(value); }

void detail::stringify_bounded(const Json& value, std::string& out, std::size_t max_bytes) {
    OutputBudget budget(max_bytes);
    write(budget, value, 0, 0);
    out.clear();
    out.reserve(max_bytes - budget.remaining());
    write(out, value, 0, 0);
}

std::string stringify(const Json& value, int indent) {
    std::string out;
    write(out, value, indent < 0 ? 0 : (indent > 10 ? 10 : indent), 0);
    return out;
}

} // namespace lapilli::json
