#pragma once

/// @file Types.hpp
/// Vocabulary types shared by every CyTransport interface: peer identity, connection mode, stream
/// priority, error codes and link metrics. Everything here is a value type with no dependency beyond
/// the C++20 standard library.

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace cytransport {

// ---------------------------------------------------------------------------------------------------
// PeerId
// ---------------------------------------------------------------------------------------------------

/// Cryptographic identity of a peer: 32 raw bytes.
///
/// The value is whatever the backend authenticates the peer with, reduced to 32 bytes. In practice
/// this is the SHA-256 fingerprint of the peer's TLS 1.3 certificate, which is also the raw form of a
/// Syncthing Device ID. Textual encodings other than hexadecimal (for example the base32 Device ID
/// with check digits) belong to the backend that uses them.
///
/// A default-constructed PeerId is the *null* id (all zeroes). It never identifies a real peer.
///
/// PeerId is a regular, trivially copyable value type: comparable, ordered, hashable, usable as a key
/// in ordered and unordered containers, and safe to copy across threads.
class PeerId {
public:
    static constexpr std::size_t kSize = 32;
    using Bytes = std::array<std::uint8_t, kSize>;

    /// The null id.
    constexpr PeerId() noexcept = default;

    constexpr explicit PeerId(const Bytes &bytes) noexcept : bytes_(bytes) {}

    /// Builds an id from exactly kSize raw bytes. Returns nullopt for any other length.
    [[nodiscard]] static constexpr std::optional<PeerId>
    fromBytes(std::span<const std::uint8_t> raw) noexcept {
        if (raw.size() != kSize) {
            return std::nullopt;
        }
        PeerId id;
        for (std::size_t i = 0; i < kSize; ++i) {
            id.bytes_[i] = raw[i];
        }
        return id;
    }

    /// Parses exactly 2 * kSize hexadecimal digits (upper or lower case, no separators).
    [[nodiscard]] static constexpr std::optional<PeerId> fromHex(std::string_view hex) noexcept {
        if (hex.size() != kSize * 2) {
            return std::nullopt;
        }
        PeerId id;
        for (std::size_t i = 0; i < kSize; ++i) {
            const int high = hexValue(hex[2 * i]);
            const int low = hexValue(hex[2 * i + 1]);
            if (high < 0 || low < 0) {
                return std::nullopt;
            }
            id.bytes_[i] = static_cast<std::uint8_t>((high << 4) | low);
        }
        return id;
    }

    /// Lower-case hexadecimal form, 2 * kSize characters. Round-trips through fromHex().
    [[nodiscard]] std::string toHex() const {
        static constexpr char kDigits[] = "0123456789abcdef";
        std::string out(kSize * 2, '0');
        for (std::size_t i = 0; i < kSize; ++i) {
            out[2 * i] = kDigits[bytes_[i] >> 4];
            out[2 * i + 1] = kDigits[bytes_[i] & 0x0F];
        }
        return out;
    }

    /// First 8 hexadecimal digits. For logs only: not unique, never compare identities with it.
    [[nodiscard]] std::string toShortHex() const { return toHex().substr(0, 8); }

    [[nodiscard]] constexpr std::span<const std::uint8_t, kSize> bytes() const noexcept {
        return std::span<const std::uint8_t, kSize>(bytes_);
    }

    [[nodiscard]] constexpr bool isNull() const noexcept {
        for (const std::uint8_t byte : bytes_) {
            if (byte != 0) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] friend constexpr bool operator==(const PeerId &a, const PeerId &b) noexcept {
        for (std::size_t i = 0; i < kSize; ++i) {
            if (a.bytes_[i] != b.bytes_[i]) {
                return false;
            }
        }
        return true;
    }

    /// Lexicographic byte order.
    [[nodiscard]] friend constexpr std::strong_ordering operator<=>(const PeerId &a,
                                                                    const PeerId &b) noexcept {
        for (std::size_t i = 0; i < kSize; ++i) {
            if (a.bytes_[i] != b.bytes_[i]) {
                return a.bytes_[i] <=> b.bytes_[i];
            }
        }
        return std::strong_ordering::equal;
    }

private:
    [[nodiscard]] static constexpr int hexValue(char c) noexcept {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f') {
            return c - 'a' + 10;
        }
        if (c >= 'A' && c <= 'F') {
            return c - 'A' + 10;
        }
        return -1;
    }

    Bytes bytes_{};
};

// ---------------------------------------------------------------------------------------------------
// ConnectionMode
// ---------------------------------------------------------------------------------------------------

/// How the two endpoints of a session currently reach each other.
enum class ConnectionMode : std::uint8_t {
    Unknown = 0,   ///< Not determined (yet).
    Loopback,      ///< Same process or same host, no network involved.
    DirectLAN,     ///< Direct connection inside a local network.
    DirectWAN_P2P, ///< Direct connection across the internet (NAT traversal, hole punching).
    Relayed,       ///< Traffic flows through a relay server.
    ClientServer,  ///< Classic client to server connection, no peer-to-peer path.
};

[[nodiscard]] constexpr std::string_view toString(ConnectionMode mode) noexcept {
    switch (mode) {
    case ConnectionMode::Unknown:
        return "Unknown";
    case ConnectionMode::Loopback:
        return "Loopback";
    case ConnectionMode::DirectLAN:
        return "DirectLAN";
    case ConnectionMode::DirectWAN_P2P:
        return "DirectWAN_P2P";
    case ConnectionMode::Relayed:
        return "Relayed";
    case ConnectionMode::ClientServer:
        return "ClientServer";
    }
    return "Invalid";
}

// ---------------------------------------------------------------------------------------------------
// StreamPriority
// ---------------------------------------------------------------------------------------------------

/// Quality-of-service class of a stream. Lower numeric value means more urgent.
///
/// When several streams of a session compete for the link, a backend serves the more urgent class
/// first. Priority is a scheduling hint, not a bandwidth reservation: a backend whose stack cannot
/// prioritise treats every class alike and stays conformant.
///
/// Suggested mapping in the CyLink ecosystem: Realtime for CyRTC signalling, High for CyEIPBridge
/// RPC, Normal for CyPTchat messages, Background for CyPSend bulk transfers.
enum class StreamPriority : std::uint8_t {
    Realtime = 0, ///< Latency critical: served before everything else.
    High,         ///< Interactive request/response traffic.
    Normal,       ///< Default.
    Background,   ///< Bulk data that must not delay the other classes.
};

[[nodiscard]] constexpr std::string_view toString(StreamPriority priority) noexcept {
    switch (priority) {
    case StreamPriority::Realtime:
        return "Realtime";
    case StreamPriority::High:
        return "High";
    case StreamPriority::Normal:
        return "Normal";
    case StreamPriority::Background:
        return "Background";
    }
    return "Invalid";
}

// ---------------------------------------------------------------------------------------------------
// TransportError
// ---------------------------------------------------------------------------------------------------

/// Error codes of the transport contract. No CyTransport interface reports failure through an
/// exception: operations return a Result (see Result.hpp) and asynchronous outcomes are passed to a
/// callback.
enum class TransportError : std::uint8_t {
    None = 0,             ///< Success. As a close reason: graceful, intentional close.
    Disconnected,         ///< The session is closed or was lost.
    Timeout,              ///< The operation did not complete in time.
    StreamClosed,         ///< The stream is closed: nothing more can be sent on it.
    StreamReset,          ///< The stream was aborted (by either side); undelivered data was discarded.
    BufferFull,           ///< Backpressure: nothing was accepted. Wait for onWritable, then retry.
    NotSupported,         ///< The backend or the session does not provide this feature.
    InvalidArgument,      ///< An argument is malformed (empty handler, invalid protocol id, ...).
    PeerUnreachable,      ///< No route to the peer, or the peer is not listening.
    AuthenticationFailed, ///< The TLS handshake failed or the peer's identity did not match.
    ProtocolNotSupported, ///< The remote peer has no handler registered for the protocol id.
    MessageTooLarge,      ///< A datagram exceeds maxDatagramSize().
    AlreadyExists,        ///< The handler, listener or resource is already registered.
    ShuttingDown,         ///< The backend is shut down; the operation was not started or was cancelled.
    InternalError,        ///< Unexpected failure inside the backend.
};

[[nodiscard]] constexpr std::string_view toString(TransportError error) noexcept {
    switch (error) {
    case TransportError::None:
        return "None";
    case TransportError::Disconnected:
        return "Disconnected";
    case TransportError::Timeout:
        return "Timeout";
    case TransportError::StreamClosed:
        return "StreamClosed";
    case TransportError::StreamReset:
        return "StreamReset";
    case TransportError::BufferFull:
        return "BufferFull";
    case TransportError::NotSupported:
        return "NotSupported";
    case TransportError::InvalidArgument:
        return "InvalidArgument";
    case TransportError::PeerUnreachable:
        return "PeerUnreachable";
    case TransportError::AuthenticationFailed:
        return "AuthenticationFailed";
    case TransportError::ProtocolNotSupported:
        return "ProtocolNotSupported";
    case TransportError::MessageTooLarge:
        return "MessageTooLarge";
    case TransportError::AlreadyExists:
        return "AlreadyExists";
    case TransportError::ShuttingDown:
        return "ShuttingDown";
    case TransportError::InternalError:
        return "InternalError";
    }
    return "Invalid";
}

// ---------------------------------------------------------------------------------------------------
// LinkMetrics
// ---------------------------------------------------------------------------------------------------

/// Snapshot of the quality of a session's link, as estimated by the backend.
///
/// A plain value: IPeerSession::metrics() returns a copy that never changes afterwards. Fields a
/// backend cannot measure keep their default value.
struct LinkMetrics {
    /// Path currently in use. May change during the life of a session (for example Relayed to
    /// DirectWAN_P2P once hole punching succeeds).
    ConnectionMode mode{ConnectionMode::Unknown};

    /// Smoothed round-trip time, in milliseconds.
    double rttMs{0.0};

    /// Round-trip time variation (jitter), in milliseconds.
    double jitterMs{0.0};

    /// Estimated available send bandwidth, in bits per second. 0 means unknown.
    std::uint64_t estimatedBandwidthBps{0};

    /// Fraction of sent packets or datagrams considered lost, in [0, 1].
    double packetLossRatio{0.0};

    /// Application payload bytes sent and received on this session (streams and datagrams).
    std::uint64_t bytesSent{0};
    std::uint64_t bytesReceived{0};
};

// ---------------------------------------------------------------------------------------------------
// Protocol identifiers
// ---------------------------------------------------------------------------------------------------

/// Maximum length of a protocol id, in bytes.
inline constexpr std::size_t kMaxProtocolIdLength = 255;

/// A protocol id names the application protocol spoken on a stream, for example "cyptchat/1.0" or
/// "cypsend/1.0". It is valid when it holds 1 to kMaxProtocolIdLength printable ASCII characters
/// without spaces (0x21 to 0x7E). Ids are compared byte for byte, so they are case sensitive.
[[nodiscard]] constexpr bool isValidProtocolId(std::string_view protocolId) noexcept {
    if (protocolId.empty() || protocolId.size() > kMaxProtocolIdLength) {
        return false;
    }
    for (const char c : protocolId) {
        if (c < 0x21 || c > 0x7E) {
            return false;
        }
    }
    return true;
}

} // namespace cytransport

/// The id is already a uniformly distributed fingerprint, so its leading bytes make a good hash.
template <>
struct std::hash<cytransport::PeerId> {
    [[nodiscard]] std::size_t operator()(const cytransport::PeerId &id) const noexcept {
        const auto bytes = id.bytes();
        std::size_t value = 0;
        for (std::size_t i = 0; i < sizeof(std::size_t); ++i) {
            value = (value << 8) | static_cast<std::size_t>(bytes[i]);
        }
        return value;
    }
};
