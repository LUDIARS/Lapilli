// Domain: native-common
#pragma once

#include "lapilli/json.hpp"

namespace lapilli::json::detail {

// Counts escaped output before reserving or replacing out. The caller bounds value depth.
// Throws JsonError(too_large) on overflow and lets the caller translate allocation failures.
void stringify_bounded(const Json& value, std::string& out, std::size_t max_bytes);

// Uses the normal JSON rules and releases partial trees without allocating on failure.
Json parse_config_json(std::string_view text, const JsonLimits& limits);

// Releases a bounded tree without allocating, including during exception unwinding.
void clear_config_tree(Json& value) noexcept;

} // namespace lapilli::json::detail
