#pragma once

/// Packet and frame formats of the UDP backend, version 1. See docs/UdpWireProtocol.md for the
/// full description. All integers are big-endian.

#include "Crypto.hpp"
#include "Noise.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace cytransport::udp::detail {

inline constexpr std::uint8_t kWireVersion = 1;

/// First byte of every packet.
enum class PacketType : std::uint8_t {
    Initiation = 1,  ///< handshake message 1, initiator to responder
    Response = 2,    ///< handshake message 2, responder to initiator
    CookieReply = 3, ///< responder to initiator: retry with this cookie
    Data = 4,        ///< encrypted frames
    PlainData = 5,   ///< frames in clear (UdpSecurity::PlaintextLanOnly)
    Reject = 6,      ///< responder to initiator: the handshake is refused
    Punch = 7,       ///< opens a NAT mapping toward a peer; ignored on arrival
};

/// The Introduction frame: peer (32), role (1), status (1), endpoint (19).
inline constexpr std::size_t kIntroductionSize = 1 + 32 + 1 + 1 + 19;
enum class IntroductionRole : std::uint8_t {
    Answer = 0,  ///< to the peer that asked: here is the address of the peer it wants
    Request = 1, ///< to the peer it wants: punch toward the address of the one that asked
};
inline constexpr std::size_t kPunchSize = 8;

/// Third byte of a handshake message.
enum class SecurityMode : std::uint8_t { NoiseIK = 1, Plaintext = 2 };

enum class RejectReason : std::uint8_t {
    NotListening = 1,    ///< the responder does not accept sessions
    UnknownIdentity = 2, ///< the initiator pinned a PeerId that is not the responder's
    Duplicate = 3,       ///< a concurrent session between the two peers wins
    ShuttingDown = 4,
    ModeMismatch = 5, ///< the two peers do not use the same UdpSecurity
    BadVersion = 6,
};

enum class FrameType : std::uint8_t {
    Ping = 0x01,      ///< ack-eliciting, empty
    Ack = 0x02,       ///< largest (8), ack delay in microseconds (4), bitmap of the 64 below (8)
    Stream = 0x03,    ///< stream id (4), offset (8), length (2), bytes
    StreamFin = 0x04, ///< same, and the stream ends after these bytes
    Reset = 0x05,     ///< stream id (4), ResetCode (1)
    Credit = 0x06,    ///< stream id (4), bytes consumed by the receiving application (8)
    Datagram = 0x07,  ///< channel (1), payload up to the end of the packet
    Close = 0x08,     ///< CloseReason (1); the sender has dropped the session
    // Frames that run to the end of the packet, handed to the session layer as they are:
    Fragment = 0x09,     ///< channel (1), datagram id (2), index (1), count (1), part of a datagram
    Relay = 0x0A,        ///< peer (32), a whole packet: to forward (to a server), forwarded (from it)
    Introduce = 0x0B,    ///< peer (32): asks a rendezvous server to introduce that peer
    Introduction = 0x0C, ///< peer (32), role (1), status (1), endpoint (19): see the rendezvous rules
};

/// True for the frames that run to the end of the packet and are not interpreted by the transport.
[[nodiscard]] constexpr bool isExtensionFrame(FrameType type) noexcept {
    return type == FrameType::Fragment || type == FrameType::Relay || type == FrameType::Introduce ||
           type == FrameType::Introduction;
}

enum class ResetCode : std::uint8_t { Aborted = 1, ProtocolNotSupported = 2, ProtocolError = 3 };
enum class CloseReason : std::uint8_t { Closed = 0, ShuttingDown = 1, ProtocolError = 2, Timeout = 3 };

// --- Sizes ------------------------------------------------------------------------------------------

/// The handshake payload, the same in both messages: timestamp (8), stream window (4),
/// max packet size (2), max datagram size (2).
inline constexpr std::size_t kHandshakePayloadSize = 16;

/// type, version, mode, reserved, sender index.
inline constexpr std::size_t kInitiationHeaderSize = 8;
/// type, version, mode, reserved, sender index, receiver index.
inline constexpr std::size_t kResponseHeaderSize = 12;

inline constexpr std::size_t kInitiationNoiseSize = noise::initiationSize(kHandshakePayloadSize);
inline constexpr std::size_t kResponseNoiseSize = noise::responseSize(kHandshakePayloadSize);
/// Plaintext mode: the static key in clear, then the payload.
inline constexpr std::size_t kPlainHandshakeBodySize = 32 + kHandshakePayloadSize;

/// mac1 and mac2 close an initiation; a response has mac1 only.
inline constexpr std::size_t kInitiationSize =
    kInitiationHeaderSize + kInitiationNoiseSize + 2 * crypto::kMacSize;
inline constexpr std::size_t kPlainInitiationSize =
    kInitiationHeaderSize + kPlainHandshakeBodySize + 2 * crypto::kMacSize;
inline constexpr std::size_t kResponseSize = kResponseHeaderSize + kResponseNoiseSize + crypto::kMacSize;
inline constexpr std::size_t kPlainResponseSize =
    kResponseHeaderSize + kPlainHandshakeBodySize + crypto::kMacSize;

/// type, version, reserved (2), receiver index (4), nonce (12), encrypted cookie (16 + 16).
inline constexpr std::size_t kCookieReplySize = 8 + crypto::kNonceSize + crypto::kMacSize + crypto::kTagSize;
/// type, version, reason, reserved, receiver index.
inline constexpr std::size_t kRejectSize = 8;

/// type (1), receiver index (4), packet number (8).
inline constexpr std::size_t kDataHeaderSize = 13;

inline constexpr std::size_t kAckFrameSize = 1 + 8 + 4 + 8;
inline constexpr std::size_t kStreamFrameHeaderSize = 1 + 4 + 8 + 2;
inline constexpr std::size_t kResetFrameSize = 1 + 4 + 1;
inline constexpr std::size_t kCreditFrameSize = 1 + 4 + 8;
inline constexpr std::size_t kDatagramFrameHeaderSize = 1 + 1;
inline constexpr std::size_t kCloseFrameSize = 1 + 1;
inline constexpr std::size_t kFragmentHeaderSize = 1 + 1 + 2 + 1 + 1;
inline constexpr std::size_t kRelayHeaderSize = 1 + 32;
/// Largest datagram a session carries: fragments are numbered with one byte.
inline constexpr std::size_t kMaxDatagramSize = 65535;

inline constexpr std::size_t kMinPacketSize = 576;
inline constexpr std::size_t kMaxPacketSize = 65507;

/// Largest frame payload of a data packet of `packetSize` bytes.
[[nodiscard]] constexpr std::size_t framesBudget(std::size_t packetSize, bool encrypted) noexcept {
    return packetSize - kDataHeaderSize - (encrypted ? crypto::kTagSize : 0);
}

// --- Byte order -------------------------------------------------------------------------------------

inline void putU16(std::uint8_t *out, std::uint16_t value) noexcept {
    out[0] = static_cast<std::uint8_t>(value >> 8);
    out[1] = static_cast<std::uint8_t>(value);
}

inline void putU32(std::uint8_t *out, std::uint32_t value) noexcept {
    out[0] = static_cast<std::uint8_t>(value >> 24);
    out[1] = static_cast<std::uint8_t>(value >> 16);
    out[2] = static_cast<std::uint8_t>(value >> 8);
    out[3] = static_cast<std::uint8_t>(value);
}

inline void putU64(std::uint8_t *out, std::uint64_t value) noexcept {
    putU32(out, static_cast<std::uint32_t>(value >> 32));
    putU32(out + 4, static_cast<std::uint32_t>(value));
}

[[nodiscard]] inline std::uint16_t getU16(const std::uint8_t *in) noexcept {
    return static_cast<std::uint16_t>((static_cast<unsigned>(in[0]) << 8) | static_cast<unsigned>(in[1]));
}

[[nodiscard]] inline std::uint32_t getU32(const std::uint8_t *in) noexcept {
    return (static_cast<std::uint32_t>(in[0]) << 24) | (static_cast<std::uint32_t>(in[1]) << 16) |
           (static_cast<std::uint32_t>(in[2]) << 8) | static_cast<std::uint32_t>(in[3]);
}

[[nodiscard]] inline std::uint64_t getU64(const std::uint8_t *in) noexcept {
    return (static_cast<std::uint64_t>(getU32(in)) << 32) | getU32(in + 4);
}

// --- Handshake payload ------------------------------------------------------------------------------

struct HandshakeParameters {
    std::uint64_t timestamp{0};
    std::uint32_t streamWindow{0};
    std::uint16_t maxPacketSize{0};
    std::uint16_t maxDatagramSize{0};

    void write(std::uint8_t *out) const noexcept {
        putU64(out, timestamp);
        putU32(out + 8, streamWindow);
        putU16(out + 12, maxPacketSize);
        putU16(out + 14, maxDatagramSize);
    }

    [[nodiscard]] static HandshakeParameters read(const std::uint8_t *in) noexcept {
        HandshakeParameters parameters;
        parameters.timestamp = getU64(in);
        parameters.streamWindow = getU32(in + 8);
        parameters.maxPacketSize = getU16(in + 12);
        parameters.maxDatagramSize = getU16(in + 14);
        return parameters;
    }
};

// --- Labels of the MAC and cookie keys (as in WireGuard) ---------------------------------------------

inline constexpr std::array<std::uint8_t, 8> kMac1Label = {'m', 'a', 'c', '1', '-', '-', '-', '-'};
inline constexpr std::array<std::uint8_t, 8> kCookieLabel = {'c', 'o', 'o', 'k', 'i', 'e', '-', '-'};

/// Key of the mac1 of the messages sent to the holder of `staticPublic`.
[[nodiscard]] inline crypto::Hash mac1Key(const crypto::Key &staticPublic) noexcept {
    return crypto::hash(kMac1Label, staticPublic);
}

/// Key that encrypts the cookies sent by the holder of `staticPublic`.
[[nodiscard]] inline crypto::Key cookieKey(const crypto::Key &staticPublic) noexcept {
    return crypto::hash(kCookieLabel, staticPublic);
}

/// Replay protection of a receive key: accepts each packet number once, within a window of the
/// highest number seen.
class ReplayWindow {
public:
    static constexpr std::uint64_t kBits = 4096;

    /// True, recording `number`, when it was not seen and is not too old.
    [[nodiscard]] bool accept(std::uint64_t number) noexcept {
        if (!any_) {
            any_ = true;
            highest_ = number;
            set(number);
            return true;
        }
        if (number > highest_) {
            const std::uint64_t advance = number - highest_;
            if (advance >= kBits) {
                bits_.fill(0);
            } else {
                for (std::uint64_t n = highest_ + 1; n <= number; ++n) {
                    clear(n);
                }
            }
            highest_ = number;
            set(number);
            return true;
        }
        if (highest_ - number >= kBits || test(number)) {
            return false;
        }
        set(number);
        return true;
    }

private:
    [[nodiscard]] bool test(std::uint64_t n) const noexcept {
        return ((bits_[(n % kBits) / 64] >> (n % 64)) & 1U) != 0;
    }
    void set(std::uint64_t n) noexcept { bits_[(n % kBits) / 64] |= std::uint64_t{1} << (n % 64); }
    void clear(std::uint64_t n) noexcept { bits_[(n % kBits) / 64] &= ~(std::uint64_t{1} << (n % 64)); }

    std::array<std::uint64_t, kBits / 64> bits_{};
    std::uint64_t highest_{0};
    bool any_{false};
};

} // namespace cytransport::udp::detail
