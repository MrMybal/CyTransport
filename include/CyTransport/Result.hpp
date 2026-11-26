#pragma once

/// @file Result.hpp
/// Result<T>: a value or a TransportError. It plays the role of std::expected<T, TransportError>,
/// which is C++23 and therefore not available to a C++20 library.

#include <CyTransport/Types.hpp>

#include <cassert>
#include <type_traits>
#include <utility>
#include <variant>

namespace cytransport {

/// Holds either a value of type T or a TransportError other than None.
///
/// @code
/// Result<std::shared_ptr<IStream>> opened = session->openStream("cyptchat/1.0");
/// if (!opened) {
///     log(toString(opened.error()));
///     return;
/// }
/// std::shared_ptr<IStream> stream = std::move(opened).value();
/// @endcode
///
/// Accessing value() on a Result that holds an error is a precondition violation (checked by assert
/// in debug builds), exactly like dereferencing an empty std::optional.
template <class T>
class [[nodiscard]] Result {
    static_assert(!std::is_reference_v<T>, "Result<T&> is not supported");
    static_assert(!std::is_same_v<std::remove_cv_t<T>, TransportError>,
                  "Result<TransportError> is ambiguous");

public:
    using value_type = T;

    /// Success: implicit from anything convertible to T, so `return value;` just works.
    ///
    /// The constraints are written with type traits rather than with the <concepts> library, which
    /// is missing from the libc++ of Android NDK releases older than r26.
    template <class U = T>
        requires std::is_convertible_v<U, T> && (!std::is_same_v<std::remove_cvref_t<U>, Result>) &&
                 (!std::is_same_v<std::remove_cvref_t<U>, TransportError>)
    constexpr Result(U &&value) noexcept(std::is_nothrow_constructible_v<T, U>)
        : storage_(std::in_place_index<0>, std::forward<U>(value)) {}

    /// Failure: implicit from an error code, so `return TransportError::Timeout;` just works.
    /// TransportError::None carries no value and is not a valid failure: it is stored as InternalError.
    constexpr Result(TransportError error) noexcept
        : storage_(std::in_place_index<1>,
                   error == TransportError::None ? TransportError::InternalError : error) {
        assert(error != TransportError::None && "a Result<T> cannot hold TransportError::None");
    }

    [[nodiscard]] constexpr bool hasValue() const noexcept { return storage_.index() == 0; }
    constexpr explicit operator bool() const noexcept { return hasValue(); }

    /// The error, or TransportError::None when a value is held.
    [[nodiscard]] constexpr TransportError error() const noexcept {
        const TransportError *error = std::get_if<1>(&storage_);
        return error != nullptr ? *error : TransportError::None;
    }

    /// @pre hasValue()
    [[nodiscard]] constexpr T &value() & noexcept {
        assert(hasValue());
        return *std::get_if<0>(&storage_);
    }
    /// @pre hasValue()
    [[nodiscard]] constexpr const T &value() const & noexcept {
        assert(hasValue());
        return *std::get_if<0>(&storage_);
    }
    /// @pre hasValue()
    [[nodiscard]] constexpr T &&value() && noexcept {
        assert(hasValue());
        return std::move(*std::get_if<0>(&storage_));
    }

    /// @pre hasValue()
    [[nodiscard]] constexpr T &operator*() & noexcept { return value(); }
    /// @pre hasValue()
    [[nodiscard]] constexpr const T &operator*() const & noexcept { return value(); }
    /// @pre hasValue()
    [[nodiscard]] constexpr T *operator->() noexcept { return &value(); }
    /// @pre hasValue()
    [[nodiscard]] constexpr const T *operator->() const noexcept { return &value(); }

    /// The value, or `fallback` converted to T when an error is held.
    template <class U>
        requires std::is_convertible_v<U, T> && std::is_copy_constructible_v<T>
    [[nodiscard]] constexpr T valueOr(U &&fallback) const & {
        return hasValue() ? value() : static_cast<T>(std::forward<U>(fallback));
    }

private:
    std::variant<T, TransportError> storage_;
};

/// Outcome of an operation that produces no value. Default-constructed means success.
template <>
class [[nodiscard]] Result<void> {
public:
    using value_type = void;

    /// Success.
    constexpr Result() noexcept = default;

    /// Failure, or success when `error` is TransportError::None.
    constexpr Result(TransportError error) noexcept : error_(error) {}

    [[nodiscard]] constexpr bool hasValue() const noexcept { return error_ == TransportError::None; }
    constexpr explicit operator bool() const noexcept { return hasValue(); }

    /// The error, or TransportError::None on success.
    [[nodiscard]] constexpr TransportError error() const noexcept { return error_; }

private:
    TransportError error_{TransportError::None};
};

/// Outcome of an operation that produces no value.
using Status = Result<void>;

} // namespace cytransport
