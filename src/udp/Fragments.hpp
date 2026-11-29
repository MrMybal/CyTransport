#pragma once

/// Reassembly of datagrams that do not fit in one packet. A datagram is cut into up to 255
/// fragments sent back to back, each in a packet of its own; the receiver delivers it once every
/// fragment has arrived. Fragments are never retransmitted: losing one loses the datagram, as UDP
/// fragmentation would, but a lost fragment costs no more than the other datagrams of the session.
///
/// Used by the I/O thread only.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <vector>

namespace cytransport::udp::detail {

class DatagramAssembler {
public:
    using Clock = std::chrono::steady_clock;

    /// Datagrams kept in reassembly at a time; beyond it the oldest is dropped.
    static constexpr std::size_t kMaxPartials = 64;
    /// A datagram whose fragments have not all arrived within this delay is dropped.
    static constexpr Clock::duration kTimeout = std::chrono::seconds{2};

    void setMaxSize(std::size_t bytes) noexcept { maxSize_ = bytes; }

    /// Adds one fragment. Returns true, with the whole datagram in `out`, when it was the last one
    /// missing. Fragments that contradict the first one of their datagram (count, channel) or make
    /// it too large drop the datagram.
    bool add(std::uint8_t channel, std::uint16_t id, std::uint8_t index, std::uint8_t count,
             std::span<const std::uint8_t> data, Clock::time_point now, std::vector<std::uint8_t> &out) {
        expire(now);
        auto it = partials_.find(id);
        if (it == partials_.end()) {
            if (partials_.size() >= kMaxPartials) {
                dropOldest();
            }
            Partial partial;
            partial.channel = channel;
            partial.count = count;
            partial.started = now;
            partial.pieces.resize(count);
            partial.present.assign(count, false);
            it = partials_.emplace(id, std::move(partial)).first;
        }
        Partial &partial = it->second;
        if (partial.count != count || partial.channel != channel || index >= count) {
            partials_.erase(it);
            return false;
        }
        if (partial.present[index]) {
            return false; // duplicated
        }
        partial.bytes += data.size();
        if (partial.bytes > maxSize_) {
            partials_.erase(it);
            return false;
        }
        partial.pieces[index].assign(data.begin(), data.end());
        partial.present[index] = true;
        if (++partial.received < count) {
            return false;
        }
        out.clear();
        out.reserve(partial.bytes);
        for (const std::vector<std::uint8_t> &piece : partial.pieces) {
            out.insert(out.end(), piece.begin(), piece.end());
        }
        partials_.erase(it);
        return true;
    }

    [[nodiscard]] std::size_t pending() const noexcept { return partials_.size(); }

private:
    struct Partial {
        std::uint8_t channel{0};
        std::uint8_t count{0};
        std::size_t received{0};
        std::size_t bytes{0};
        Clock::time_point started{};
        std::vector<std::vector<std::uint8_t>> pieces;
        std::vector<bool> present;
    };

    void expire(Clock::time_point now) {
        std::erase_if(partials_, [now](const auto &entry) { return now - entry.second.started > kTimeout; });
    }

    void dropOldest() {
        auto oldest = partials_.begin();
        for (auto it = partials_.begin(); it != partials_.end(); ++it) {
            if (it->second.started < oldest->second.started) {
                oldest = it;
            }
        }
        partials_.erase(oldest);
    }

    std::map<std::uint16_t, Partial> partials_;
    std::size_t maxSize_{65535};
};

} // namespace cytransport::udp::detail
