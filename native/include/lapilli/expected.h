// Domain: native-common
#pragma once

#include <utility>
#include <variant>

namespace lapilli {

// The subset of expected needed by native APIs on toolchains without std::expected.
template <class E>
class Unexpected {
public:
    explicit Unexpected(E error) : error_(error) {}
    const E& error() const noexcept { return error_; }

private:
    E error_;
};

template <class T, class E>
class [[nodiscard]] Expected {
public:
    Expected(T value) : storage_(std::in_place_index<0>, std::move(value)) {}
    Expected(Unexpected<E> failure) : storage_(std::in_place_index<1>, failure.error()) {}

    bool has_value() const noexcept { return storage_.index() == 0; }
    explicit operator bool() const noexcept { return has_value(); }
    // Dereference requires has_value(). error() requires !has_value().
    T&& operator*() && noexcept { return std::move(*std::get_if<0>(&storage_)); }
    const T& operator*() const& noexcept { return *std::get_if<0>(&storage_); }
    const E& error() const& noexcept { return *std::get_if<1>(&storage_); }

private:
    std::variant<T, E> storage_;
};

} // namespace lapilli
