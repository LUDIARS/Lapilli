// Domain: native-common
#include "lapilli/encrypted_config/blob.h"

#include <cstdlib>
#include <exception>
#include <fstream>
#include <iostream>
#include <iterator>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace {
enum class AllocationFailure { None, OutOfMemory, StandardException, ForeignException };
AllocationFailure next_failure = AllocationFailure::None;
int successful_allocations_left = -1;
int* allocation_count = nullptr;

struct ForeignException {
    const char* diagnostic;
};

static_assert(noexcept(lapilli::encrypted_config::decrypt_json(std::declval<const lapilli::Json&>(),
                                                               std::declval<std::string_view>())));
// Keep the deallocator opaque to GCC's allocation-pair analysis for this test allocator.
#if defined(__GNUC__) && !defined(__clang__)
[[gnu::noinline]]
#endif
void release_test_allocation(void* ptr) noexcept {
    std::free(ptr);
}
} // namespace

void* operator new(std::size_t size) {
    if (allocation_count) ++*allocation_count;
    if (successful_allocations_left == 0) throw std::bad_alloc();
    if (successful_allocations_left > 0) --successful_allocations_left;
    switch (std::exchange(next_failure, AllocationFailure::None)) {
        case AllocationFailure::OutOfMemory: throw std::bad_alloc();
        case AllocationFailure::StandardException:
            throw std::runtime_error("synthetic-failure-std-diagnostic");
        case AllocationFailure::ForeignException:
            throw ForeignException{"synthetic-failure-foreign-diagnostic"};
        case AllocationFailure::None: break;
    }
    if (auto* ptr = std::malloc(size == 0 ? 1 : size)) return ptr;
    throw std::bad_alloc();
}
void operator delete(void* ptr) noexcept { release_test_allocation(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { release_test_allocation(ptr); }

int fixed_diagnostics() {
    namespace ec = lapilli::encrypted_config;
    constexpr auto secret = "synthetic-failure-master";
    const lapilli::Json value(std::string("synthetic-failure-plaintext") + std::string(128, 'a'));
    const auto blob = ec::encrypt_json(value, secret);
    if (!blob) return 1;
    next_failure = AllocationFailure::OutOfMemory;
    const auto encryption = ec::encrypt_json(value, secret);
    if (next_failure != AllocationFailure::None || encryption ||
        encryption.error() != ec::BlobError::AllocationFailed)
        return 2;
    next_failure = AllocationFailure::OutOfMemory;
    const auto decryption = ec::decrypt_json(*blob, secret);
    if (next_failure != AllocationFailure::None || decryption ||
        decryption.error() != ec::BlobError::AllocationFailed)
        return 3;
    const auto authentication = ec::decrypt_json(*blob, "synthetic-failure-wrong-master");
    if (authentication || authentication.error() != ec::BlobError::DecryptionFailed) return 4;
    std::cout << ec::to_string(encryption.error()) << '\n'
              << ec::to_string(decryption.error()) << '\n'
              << ec::to_string(authentication.error()) << '\n';
    for (const auto injection :
         {AllocationFailure::StandardException, AllocationFailure::ForeignException}) {
        next_failure = injection;
        const auto rejected = ec::decrypt_json(*blob, secret);
        if (next_failure != AllocationFailure::None || rejected ||
            rejected.error() != ec::BlobError::DecryptionFailed)
            return 5;
        std::cout << ec::to_string(rejected.error()) << '\n';
    }

    return 0;
}

namespace {
template <typename Operation>
int test_persistent_oom(std::string_view name, Operation operation, const lapilli::Json& expected) {
    using lapilli::encrypted_config::BlobError;
    int allocations = 0;
    allocation_count = &allocations;
    const auto baseline = operation();
    allocation_count = nullptr;
    if (!baseline || allocations <= 0 || allocations > 512) return 10;
    if (!expected.is_null() && *baseline != expected) return 11;

    int failed = 0;
    int succeeded = 0;
    for (int allowed = 0; allowed <= allocations + 2; ++allowed) {
        successful_allocations_left = allowed;
        const auto result = operation();
        successful_allocations_left = -1;
        if (result) {
            if (allowed < allocations || (!expected.is_null() && *result != expected)) return 12;
            ++succeeded;
        } else {
            if (allowed >= allocations || result.error() != BlobError::AllocationFailed) return 13;
            ++failed;
        }
    }
    std::cout << name << ' ' << allocations << ' ' << failed << ' ' << succeeded << '\n';
    return 0;
}
} // namespace

int main(int argc, char** argv) {
    namespace ec = lapilli::encrypted_config;
    std::set_terminate([] { std::_Exit(90); });
    if (argc < 2 || argc > 3) return 6;
    const std::string_view mode = argv[1];
    if (mode == "diagnostics") return fixed_diagnostics();

    constexpr auto secret = "synthetic-failure-master";
    if (mode == "encrypt") {
        const auto value = lapilli::json::parse(R"({"first":[{},42],"second":"test"})");
        return test_persistent_oom(mode, [&] { return ec::encrypt_json(value, secret); }, nullptr);
    }

    // Use the checked-in authenticated fixture for duplicate keys, which cannot be
    // produced by serializing a Json object. The insertion fixture has two earlier
    // nonempty members when the third, long key triggers vector growth.
    const auto growth = lapilli::json::parse(
        R"({"first_member_with_a_long_key":{"child":[1,2]},"second_member_with_a_long_key":[{"k":3}],"third_member_with_a_long_key":4})");
    if (mode == "insert") {
        const auto blob = ec::encrypt_json(growth, secret);
        if (!blob) return 14;
        return test_persistent_oom(mode, [&] { return ec::decrypt_json(*blob, secret); }, growth);
    }
    if (mode == "duplicate" && argc == 3) {
        std::ifstream stream(argv[2], std::ios::binary);
        const auto cases =
            lapilli::json::parse(std::string(std::istreambuf_iterator<char>(stream), {}));
        const auto expected = lapilli::json::parse(R"({"replace":{"new":[2]}})");
        return test_persistent_oom(
            mode, [&] { return ec::decrypt_json(cases, "synthetic-json-duplicate-oom"); },
            expected);
    }
    return 15;
}
