#pragma once

/// The Noise_IK_25519_ChaChaPoly_BLAKE2s handshake (noiseprotocol.org, revision 34), the
/// authenticated key exchange of the UDP backend:
///
///   <- s                    the initiator knows the responder's static key: its PeerId
///   ...
///   -> e, es, s, ss         message 1 (initiation), carries the initiator's static key, encrypted
///   <- e, ee, se            message 2 (response)
///
/// After message 2 both sides hold two transport keys and have proved possession of their static
/// private key. The prologue binds the handshake to this protocol and version.

#include "Crypto.hpp"

#include <optional>
#include <string_view>
#include <span>
#include <vector>

namespace cytransport::udp::detail::noise {

using crypto::Bytes;
using crypto::Hash;
using crypto::Key;

inline constexpr std::string_view kProtocolName = "Noise_IK_25519_ChaChaPoly_BLAKE2s";
inline constexpr std::string_view kPrologue = "CyTransport-UDP/1";

/// Size of message 1 for a payload of `payloadSize` bytes: e (32), encrypted s (48), payload + tag.
[[nodiscard]] constexpr std::size_t initiationSize(std::size_t payloadSize) noexcept {
    return 32 + 32 + crypto::kTagSize + payloadSize + crypto::kTagSize;
}

/// Size of message 2: e (32), payload + tag.
[[nodiscard]] constexpr std::size_t responseSize(std::size_t payloadSize) noexcept {
    return 32 + payloadSize + crypto::kTagSize;
}

/// A static or ephemeral X25519 key pair.
struct KeyPair {
    Key privateKey{};
    Key publicKey{};

    [[nodiscard]] static std::optional<KeyPair> generate() noexcept;
    [[nodiscard]] static KeyPair fromPrivate(const Key &privateKey) noexcept;
};

/// The two keys a completed handshake produces, from the point of view of one side.
struct TransportKeys {
    Key send{};
    Key receive{};
};

/// SymmetricState of the Noise specification (section 5.2), with its CipherState inlined.
class SymmetricState {
public:
    SymmetricState();
    ~SymmetricState();
    // Copyable, so that a message can be tried on a copy and a forged one leaves the state intact.
    SymmetricState(const SymmetricState &) = default;
    SymmetricState &operator=(const SymmetricState &) = default;

    void mixHash(Bytes data) noexcept;
    void mixKey(Bytes inputKeyMaterial) noexcept;
    /// Writes plaintext.size() (+ kTagSize once a key is set) bytes to `out`.
    void encryptAndHash(Bytes plaintext, std::uint8_t *out) noexcept;
    /// Writes ciphertext.size() (- kTagSize once a key is set) bytes to `out`.
    [[nodiscard]] bool decryptAndHash(Bytes ciphertext, std::uint8_t *out) noexcept;
    [[nodiscard]] TransportKeys split(bool initiator) const noexcept;
    [[nodiscard]] bool hasKey() const noexcept { return hasKey_; }

private:
    Hash h_{};
    Hash ck_{};
    Key k_{};
    std::uint64_t n_{0};
    bool hasKey_{false};
};

/// The initiator side: writeMessage() then readMessage().
class Initiator {
public:
    Initiator(const KeyPair &localStatic, const Key &remoteStatic);

    /// Message 1. False when the random generator fails or a DH result is degenerate.
    [[nodiscard]] bool writeMessage(Bytes payload, std::vector<std::uint8_t> &out);
    /// Message 2. False when it was not produced by the expected responder for this handshake.
    [[nodiscard]] bool readMessage(Bytes message, std::vector<std::uint8_t> &payload);
    [[nodiscard]] TransportKeys split() const noexcept { return state_.split(true); }

private:
    SymmetricState state_;
    KeyPair static_;
    Key remoteStatic_;
    KeyPair ephemeral_{};
};

/// The responder side: readMessage() then writeMessage().
class Responder {
public:
    explicit Responder(const KeyPair &localStatic);

    /// Message 1. False when it is malformed, was not meant for this static key, or was modified.
    [[nodiscard]] bool readMessage(Bytes message, std::vector<std::uint8_t> &payload);
    /// Message 2.
    [[nodiscard]] bool writeMessage(Bytes payload, std::vector<std::uint8_t> &out);
    [[nodiscard]] TransportKeys split() const noexcept { return state_.split(false); }

    /// The initiator's static key, known once readMessage() has succeeded.
    [[nodiscard]] const Key &remoteStatic() const noexcept { return remoteStatic_; }

private:
    SymmetricState state_;
    KeyPair static_;
    Key remoteStatic_{};
    Key remoteEphemeral_{};
};

} // namespace cytransport::udp::detail::noise
