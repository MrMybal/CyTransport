#pragma once

/// @file Bytes.hpp
/// Zero-copy views between the byte spans used by the transport contract and the buffers and strings
/// an application already owns. Nothing here allocates or copies.

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>

namespace cytransport {

/// A contiguous buffer whose elements are single bytes (char, unsigned char, std::byte,
/// std::uint8_t, ...): std::string, std::vector<std::uint8_t>, std::array<std::byte, N>, std::span.
///
/// Built-in arrays are deliberately excluded: a string literal is a `const char[N]` that includes
/// its terminating NUL, which is almost never what a caller wants to send. Literals go through the
/// std::string_view overload of asBytes() instead.
///
/// Written with type traits rather than with the <concepts> library, which is missing from the
/// libc++ of Android NDK releases older than r26.
template <class R>
concept ByteBuffer = (!std::is_array_v<R>) && requires(const R &buffer) {
    requires std::is_pointer_v<decltype(std::data(buffer))>;
    requires std::is_convertible_v<decltype(std::size(buffer)), std::size_t>;
    requires sizeof(*std::data(buffer)) == 1;
    requires std::is_trivially_copyable_v<std::remove_cvref_t<decltype(*std::data(buffer))>>;
};

/// Views a byte buffer as the span type taken by IStream::send() and IPeerSession::sendDatagram().
/// The view is valid as long as `buffer` is alive and not reallocated.
template <ByteBuffer R>
[[nodiscard]] inline std::span<const std::uint8_t> asBytes(const R &buffer) noexcept {
    return {reinterpret_cast<const std::uint8_t *>(std::data(buffer)),
            static_cast<std::size_t>(std::size(buffer))};
}

/// Views text as bytes, without a terminating NUL. Also selected for string literals.
[[nodiscard]] inline std::span<const std::uint8_t> asBytes(std::string_view text) noexcept {
    return {reinterpret_cast<const std::uint8_t *>(text.data()), text.size()};
}

/// Views received bytes as text. The view is valid as long as the span's storage is: inside an onData
/// or datagram callback, that is until the callback returns.
[[nodiscard]] inline std::string_view asStringView(std::span<const std::uint8_t> bytes) noexcept {
    return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
}

} // namespace cytransport
