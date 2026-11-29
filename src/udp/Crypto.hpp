#pragma once

/// Self-contained cryptographic primitives of the UDP backend, in portable C++20:
///
///   ChaCha20-Poly1305   AEAD of RFC 8439 (96-bit nonce)
///   BLAKE2s             hash of RFC 7693, plain and keyed, plus HMAC-BLAKE2s and the HKDF of Noise
///   X25519              Diffie-Hellman of RFC 7748
///   randomBytes         the operating system's CSPRNG
///
/// They are written for clarity and constant-time behaviour with respect to secret data, not for
/// raw speed. Nothing here allocates.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace cytransport::udp::detail::crypto {

inline constexpr std::size_t kKeySize = 32;
inline constexpr std::size_t kHashSize = 32;
inline constexpr std::size_t kTagSize = 16;
inline constexpr std::size_t kNonceSize = 12;
inline constexpr std::size_t kMacSize = 16;

using Key = std::array<std::uint8_t, kKeySize>;
using Hash = std::array<std::uint8_t, kHashSize>;
using Nonce = std::array<std::uint8_t, kNonceSize>;
using Mac = std::array<std::uint8_t, kMacSize>;
using Bytes = std::span<const std::uint8_t>;

// --- Utilities -------------------------------------------------------------------------------------

/// Fills `out` from the operating system's cryptographic random generator. False on failure.
[[nodiscard]] bool randomBytes(std::span<std::uint8_t> out) noexcept;

/// Overwrites memory in a way the optimizer does not remove.
void secureZero(void *data, std::size_t size) noexcept;

/// Compares two equally sized buffers in time independent of their contents.
[[nodiscard]] bool constantTimeEqual(Bytes a, Bytes b) noexcept;

/// The 96-bit nonce Noise uses for ChaChaPoly: 32 zero bits, then `counter` in little-endian order.
[[nodiscard]] Nonce counterNonce(std::uint64_t counter) noexcept;

// --- ChaCha20-Poly1305 -------------------------------------------------------------------------------

/// Encrypts `plaintext` and appends the tag: writes plaintext.size() + kTagSize bytes to `out`.
/// `out` may alias `plaintext` exactly (in-place encryption).
void aeadSeal(const Key &key, const Nonce &nonce, Bytes aad, Bytes plaintext, std::uint8_t *out) noexcept;

/// Verifies and decrypts `sealed` (ciphertext followed by the tag): writes sealed.size() - kTagSize
/// bytes to `out`. Returns false, leaving `out` unspecified, when the tag does not match. `out` may
/// alias `sealed` exactly.
[[nodiscard]] bool aeadOpen(const Key &key, const Nonce &nonce, Bytes aad, Bytes sealed,
                            std::uint8_t *out) noexcept;

// --- BLAKE2s ------------------------------------------------------------------------------------------

/// Incremental BLAKE2s with an output of 1 to 32 bytes and an optional key of up to 32 bytes.
class Blake2s {
public:
    explicit Blake2s(std::size_t outputSize = kHashSize, Bytes key = {}) noexcept;
    void update(Bytes data) noexcept;
    /// Writes outputSize bytes. The object must not be used afterwards.
    void finish(std::uint8_t *out) noexcept;

private:
    void compress(bool last) noexcept;

    std::array<std::uint32_t, 8> h_{};
    std::array<std::uint8_t, 64> buffer_{};
    std::uint64_t counter_{0};
    std::size_t buffered_{0};
    std::size_t outputSize_;
};

/// BLAKE2s-256 of the concatenation of up to three parts.
[[nodiscard]] Hash hash(Bytes a, Bytes b = {}, Bytes c = {}) noexcept;

/// Keyed BLAKE2s with a 16-byte output, the MAC of the handshake messages and cookies.
[[nodiscard]] Mac mac(Bytes key, Bytes data) noexcept;

/// HMAC-BLAKE2s (block size 64) of the concatenation of `a` and `b`.
[[nodiscard]] Hash hmac(Bytes key, Bytes a, Bytes b = {}) noexcept;

/// HKDF of the Noise specification: two or three 32-byte outputs from a chaining key and input
/// key material. `third` may be null.
void hkdf(const Hash &chainingKey, Bytes inputKeyMaterial, Hash &first, Hash &second,
          Hash *third = nullptr) noexcept;

// --- X25519 -------------------------------------------------------------------------------------------

/// scalar * point. Returns false when the result is all zeroes (a low-order point): the shared
/// secret must then be rejected.
[[nodiscard]] bool x25519(Key &out, const Key &scalar, const Key &point) noexcept;

/// The public key of a private key: scalar * 9.
[[nodiscard]] Key x25519PublicKey(const Key &privateKey) noexcept;

} // namespace cytransport::udp::detail::crypto
