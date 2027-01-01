// Domain: native-common
#include "lapilli/expected.h"

#include "lapilli/test/check.hpp"

#include <memory>
#include <type_traits>
#include <utility>

namespace {
enum class Problem { Missing };
using Result = lapilli::Expected<std::unique_ptr<int>, Problem>;
static_assert(std::is_constructible_v<Result, std::unique_ptr<int>>);
static_assert(std::is_constructible_v<Result, lapilli::Unexpected<Problem>>);
static_assert(!std::is_convertible_v<Result, bool>);
static_assert(
    std::is_same_v<decltype(*std::declval<const Result&>()), const std::unique_ptr<int>&>);
static_assert(std::is_same_v<decltype(std::declval<const Result&>().error()), const Problem&>);
} // namespace

LAPILLI_TEST("expected preserves the active value or error when moved") {
    Result original(std::make_unique<int>(42));
    const Result value(std::move(original));
    LAPILLI_CHECK(value.has_value() && value && **value == 42);
    Result absent(lapilli::Unexpected(Problem::Missing));
    const Result failure(std::move(absent));
    LAPILLI_CHECK(!failure.has_value() && !failure && failure.error() == Problem::Missing);
}
