#pragma once

/// The framing carried inside the TLS connection of a session (ALPN "cytransport/1"). See
/// docs/TlsWireProtocol.md for the full description.
///
/// Every frame starts with a 9-byte header, big-endian: type (1), id (4), payload length (4).

#include "../common/DispatchQueue.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace cytransport::tls::detail {

using cytransport::detail::kLaneCount;
using cytransport::detail::Lane;

inline constexpr char kAlpn[] = "cytransport/1";
inline constexpr std::uint8_t kWireVersion = 1;

enum class FrameType : std::uint8_t {
    Hello = 1,    ///< id 0; version (1), stream window (4), max datagram size (4)
    Open = 2,     ///< id = stream; priority (1), protocol id (1..255)
    Data = 3,     ///< id = stream; bytes
    Credit = 4,   ///< id = stream; byte count (4) the receiver has consumed
    Close = 5,    ///< id = stream; graceful end, after the last Data frame
    Reset = 6,    ///< id = stream; ResetReason (1)
    Datagram = 7, ///< id = channel (0..255); payload
    Ping = 8,     ///< id 0; opaque (8)
    Pong = 9,     ///< id 0; the opaque bytes of the Ping
    GoAway = 10,  ///< id 0; GoAwayReason (1); the sender closes the connection
};

enum class ResetReason : std::uint8_t { Aborted = 1, ProtocolNotSupported = 2, ProtocolError = 3 };
enum class GoAwayReason : std::uint8_t { Closed = 0, Duplicate = 1, ShuttingDown = 2, ProtocolError = 3 };

inline constexpr std::size_t kFrameHeaderSize = 9;
inline constexpr std::size_t kMaxDataFramePayload = 16 * 1024;
inline constexpr std::uint32_t kMaxFramePayload = 1U << 20; // larger frames are a protocol error
inline constexpr std::size_t kHelloPayloadSize = 9;

inline void putU32(std::uint8_t *out, std::uint32_t value) noexcept {
    out[0] = static_cast<std::uint8_t>(value >> 24);
    out[1] = static_cast<std::uint8_t>(value >> 16);
    out[2] = static_cast<std::uint8_t>(value >> 8);
    out[3] = static_cast<std::uint8_t>(value);
}

[[nodiscard]] inline std::uint32_t getU32(const std::uint8_t *in) noexcept {
    return (static_cast<std::uint32_t>(in[0]) << 24) | (static_cast<std::uint32_t>(in[1]) << 16) |
           (static_cast<std::uint32_t>(in[2]) << 8) | static_cast<std::uint32_t>(in[3]);
}

inline void putU64(std::uint8_t *out, std::uint64_t value) noexcept {
    putU32(out, static_cast<std::uint32_t>(value >> 32));
    putU32(out + 4, static_cast<std::uint32_t>(value));
}

[[nodiscard]] inline std::uint64_t getU64(const std::uint8_t *in) noexcept {
    return (static_cast<std::uint64_t>(getU32(in)) << 32) | getU32(in + 4);
}

/// A FIFO of bytes: appended at the back, consumed at the front, compacted lazily so that the
/// steady state does not allocate.
class ByteQueue {
public:
    [[nodiscard]] std::size_t size() const noexcept { return bytes_.size() - head_; }
    [[nodiscard]] bool empty() const noexcept { return size() == 0; }
    [[nodiscard]] const std::uint8_t *data() const noexcept { return bytes_.data() + head_; }

    void append(std::span<const std::uint8_t> data) {
        if (!data.empty()) {
            bytes_.insert(bytes_.end(), data.begin(), data.end());
        }
    }

    void consume(std::size_t count) noexcept {
        head_ += count;
        if (head_ == bytes_.size()) {
            bytes_.clear();
            head_ = 0;
        } else if (head_ > 64 * 1024 && head_ * 2 > bytes_.size()) {
            bytes_.erase(bytes_.begin(), bytes_.begin() + static_cast<std::ptrdiff_t>(head_));
            head_ = 0;
        }
    }

    void clear() noexcept {
        bytes_.clear();
        head_ = 0;
    }

private:
    std::vector<std::uint8_t> bytes_;
    std::size_t head_{0};
};

/// Outgoing frames of a session, one queue per priority lane. Not thread-safe: the session's mutex
/// guards it.
class FrameLanes {
public:
    /// Appends one frame whose payload is the concatenation of `a` and `b`.
    void append(Lane lane, FrameType type, std::uint32_t id, std::span<const std::uint8_t> a,
                std::span<const std::uint8_t> b = {}) {
        std::array<std::uint8_t, kFrameHeaderSize> header{};
        header[0] = static_cast<std::uint8_t>(type);
        putU32(header.data() + 1, id);
        putU32(header.data() + 5, static_cast<std::uint32_t>(a.size() + b.size()));
        ByteQueue &queue = lanes_[static_cast<std::size_t>(lane)];
        queue.append(header);
        queue.append(a);
        queue.append(b);
        if (type == FrameType::Datagram) {
            ++queuedDatagrams_;
        }
    }

    [[nodiscard]] bool empty() const noexcept {
        for (const ByteQueue &queue : lanes_) {
            if (!queue.empty()) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] std::size_t queuedDatagrams() const noexcept { return queuedDatagrams_; }

    /// Moves whole frames into `out`, always from the most urgent non-empty lane, until `out` holds
    /// at least `budget` bytes or every lane is empty.
    void take(std::vector<std::uint8_t> &out, std::size_t budget) {
        while (out.size() < budget) {
            ByteQueue *queue = nullptr;
            for (ByteQueue &candidate : lanes_) {
                if (!candidate.empty()) {
                    queue = &candidate;
                    break;
                }
            }
            if (queue == nullptr) {
                return;
            }
            const std::uint8_t *frame = queue->data();
            const std::size_t size = kFrameHeaderSize + getU32(frame + 5);
            if (static_cast<FrameType>(frame[0]) == FrameType::Datagram) {
                --queuedDatagrams_;
            }
            out.insert(out.end(), frame, frame + size);
            queue->consume(size);
        }
    }

    void clear() noexcept {
        for (ByteQueue &queue : lanes_) {
            queue.clear();
        }
        queuedDatagrams_ = 0;
    }

private:
    std::array<ByteQueue, kLaneCount> lanes_;
    std::size_t queuedDatagrams_{0};
};

} // namespace cytransport::tls::detail
