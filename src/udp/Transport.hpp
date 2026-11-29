#pragma once

/// The reliability layer of one UDP session: packet numbers, acknowledgements, loss recovery,
/// stream reassembly, flow-control credits, priorities, congestion control and pacing.
///
/// It sees decrypted frames in and produces frames out; sockets and keys belong to the caller.
/// Used by the I/O thread only: nothing here is thread-safe, and nothing here locks.
///
/// Loss recovery follows RFC 9002 in a simplified form: a packet is lost once a packet sent 3
/// numbers later is acknowledged, or once it is 9/8 of an RTT older than an acknowledged one; a
/// probe timeout (srtt + 4 * rttvar + max ack delay, RFC 6298 smoothing, exponential backoff)
/// recovers from tail losses. Lost stream bytes are sent again in new packets: a packet number is
/// never reused, so the AEAD nonce never repeats.
///
/// Congestion control estimates the bottleneck bandwidth (windowed maximum of the delivery rate)
/// and the minimum RTT, BBR-style: the window is twice the bandwidth-delay product and stream
/// packets are paced at the estimated bandwidth, probing upwards periodically. Random loss does
/// not shrink the window; persistent loss (repeated probe timeouts) does.

#include "UdpWire.hpp"

#include <CyTransport/Types.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <set>
#include <span>
#include <string_view>
#include <vector>

namespace cytransport::udp::detail {

using Clock = std::chrono::steady_clock;

/// What the transport hands to the layer above, synchronously, from onPacket().
class TransportSink {
public:
    virtual ~TransportSink() = default;
    /// The peer opened a stream; its data follows in streamData().
    virtual void streamOpened(std::uint32_t id, StreamPriority priority, std::string_view protocolId) = 0;
    virtual void streamData(std::uint32_t id, std::span<const std::uint8_t> data) = 0;
    /// The peer ended the stream: None after all of its data, StreamReset or ProtocolNotSupported
    /// abortively.
    virtual void streamEnded(std::uint32_t id, TransportError reason) = 0;
    /// The peer's application consumed `bytes` more bytes of what this side sent on the stream.
    virtual void streamCredit(std::uint32_t id, std::uint64_t bytes) = 0;
    virtual void datagram(std::uint8_t channel, std::span<const std::uint8_t> payload) = 0;
    virtual void closed(CloseReason reason) = 0;
    /// A frame for the session layer (isExtensionFrame): `payload` runs from after the type byte to
    /// the end of the packet. Returns false on a malformed frame, a protocol violation.
    virtual bool extension(FrameType type, std::span<const std::uint8_t> payload) = 0;

protected:
    TransportSink() = default;
};

struct TransportConfig {
    bool initiator{true};
    /// Bytes of frames that fit in one packet.
    std::size_t frameBudget{1200};
    /// The receive window this side announced: the peer may have this much in flight per stream.
    std::size_t localStreamWindow{256 * 1024};
    /// How long a receiver may hold an acknowledgement back.
    Clock::duration maxAckDelay{std::chrono::milliseconds{5}};
};

struct TransportStats {
    bool haveRtt{false};
    double srttMs{0.0};
    double rttVarMs{0.0};
    double minRttMs{0.0};
    double lossRatio{0.0};
    std::uint64_t bandwidthBps{0};
    std::uint64_t packetsSent{0};
    std::uint64_t packetsLost{0};
    std::uint64_t bytesRetransmitted{0};
};

/// A set of disjoint half-open ranges [begin, end).
class RangeSet {
public:
    void add(std::uint64_t begin, std::uint64_t end);
    void remove(std::uint64_t begin, std::uint64_t end);
    [[nodiscard]] bool empty() const noexcept { return ranges_.empty(); }
    /// The first range. Requires !empty().
    [[nodiscard]] std::pair<std::uint64_t, std::uint64_t> front() const noexcept { return *ranges_.begin(); }
    /// End of the range that starts at 0, or 0.
    [[nodiscard]] std::uint64_t prefixEnd() const noexcept;
    void clear() noexcept { ranges_.clear(); }

    /// Calls fn(begin, end) for each range that overlaps [begin, end).
    template <class Fn>
    void forEachOverlap(std::uint64_t begin, std::uint64_t end, Fn &&fn) const {
        auto it = ranges_.upper_bound(begin);
        if (it != ranges_.begin()) {
            --it;
        }
        for (; it != ranges_.end() && it->first < end; ++it) {
            if (it->second > begin) {
                fn(it->first, it->second);
            }
        }
    }

private:
    std::map<std::uint64_t, std::uint64_t> ranges_;
};

class Transport {
public:
    Transport(const TransportConfig &config, Clock::time_point now);

    // --- Commands of the session (applied in order) ------------------------------------------------
    void openStream(std::uint32_t id, StreamPriority priority, std::string_view protocolId);
    void appendData(std::uint32_t id, std::vector<std::uint8_t> bytes);
    void finishStream(std::uint32_t id);
    void resetStream(std::uint32_t id, ResetCode code);
    void addCredit(std::uint32_t id, std::uint64_t bytes);
    void queuePing() noexcept { pingPending_ = true; }
    /// An RTT measured outside the transport, by the handshake.
    void seedRtt(Clock::duration sample, Clock::time_point now);

    // --- Receiving ---------------------------------------------------------------------------------
    /// Processes the frames of packet `number`, which the caller has authenticated and checked
    /// against replays. False on a protocol violation: the session must be closed.
    [[nodiscard]] bool onPacket(std::uint64_t number, std::span<const std::uint8_t> frames,
                                Clock::time_point now, TransportSink &sink);

    // --- Sending -----------------------------------------------------------------------------------
    /// A packet carrying one datagram, and an acknowledgement when one fits. Datagrams are not held
    /// back by the congestion window or the pacer, so a datagram never waits behind stream data.
    void buildDatagram(std::uint8_t channel, std::span<const std::uint8_t> payload,
                       std::vector<std::uint8_t> &frames, std::uint64_t &number, Clock::time_point now);

    /// The same for any frame that runs to the end of the packet (`frame` starts with its type):
    /// sent at once, never retransmitted, outside the congestion window.
    void buildUnreliable(std::span<const std::uint8_t> frame, std::vector<std::uint8_t> &frames,
                         std::uint64_t &number, Clock::time_point now);

    /// Bytes of frames one packet carries.
    [[nodiscard]] std::size_t frameBudget() const noexcept { return config_.frameBudget; }

    /// The next packet: acknowledgements, control frames, then stream data by priority, as far as
    /// the congestion window and the pacer allow. False when there is nothing to send now.
    [[nodiscard]] bool buildPacket(std::vector<std::uint8_t> &frames, std::uint64_t &number,
                                   Clock::time_point now);

    /// True when an acknowledgement must go out before more packets are read: the bitmap of the
    /// next one could no longer cover everything received since the last one.
    [[nodiscard]] bool ackUrgent() const noexcept {
        return ackPending_ && (elicitingSinceAck_ >= kUrgentAckPackets ||
                               largestReceived_ - largestReceivedAcked_ >= kUrgentAckPackets);
    }

    /// A packet carrying an acknowledgement only. Not tracked.
    void buildAck(std::vector<std::uint8_t> &frames, std::uint64_t &number, Clock::time_point now);

    /// A packet carrying a Close frame. Not tracked: a close is never retransmitted.
    void buildClose(CloseReason reason, std::vector<std::uint8_t> &frames, std::uint64_t &number);

    /// When onTimeout() or buildPacket() has something to do next.
    [[nodiscard]] Clock::time_point nextTimeout(Clock::time_point now) const;
    void onTimeout(Clock::time_point now);

    [[nodiscard]] TransportStats stats() const noexcept;

    /// Largest datagram payload a packet can carry.
    [[nodiscard]] std::size_t maxDatagramPayload() const noexcept {
        return config_.frameBudget - kDatagramFrameHeaderSize;
    }

private:
    /// Half the acknowledgement bitmap.
    static constexpr std::uint64_t kUrgentAckPackets = 32;

    struct Chunk {
        std::uint64_t offset;
        std::vector<std::uint8_t> bytes;
    };

    struct StreamState {
        std::uint32_t id{0};
        StreamPriority priority{StreamPriority::Normal};
        bool local{false};

        // Send side. Offsets count every byte of the stream, its opening prefix included.
        std::deque<Chunk> chunks; // unacknowledged bytes, from the acknowledged prefix up
        std::uint64_t writeEnd{0};
        std::uint64_t nextNew{0}; // first byte never sent
        RangeSet acked;
        RangeSet lost; // sent, declared lost, to send again
        bool finQueued{false};
        bool finPending{false};
        bool finAcked{false};
        bool resetQueued{false};
        bool resetPending{false};
        bool resetAcked{false};
        ResetCode resetCode{ResetCode::Aborted};

        // Receive side.
        std::uint64_t recvNext{0};
        std::map<std::uint64_t, std::vector<std::uint8_t>> segments; // out of order
        bool finReceived{false};
        std::uint64_t finalSize{0};
        bool remoteEnded{false};
        bool opened{false}; // the prefix was parsed (always true for local streams)
        std::vector<std::uint8_t> prefix;

        // Credits: what the local application consumed, reported to the peer.
        std::uint64_t consumed{0};
        std::uint64_t creditSent{0};
        std::uint64_t creditAcked{0};
        bool creditPending{false};
        // What the peer's application consumed of what we sent.
        std::uint64_t peerConsumed{0};

        [[nodiscard]] bool hasStreamData() const noexcept {
            return !resetQueued && (!lost.empty() || nextNew < writeEnd || finPending);
        }
    };

    enum class FrameKind : std::uint8_t { Stream, Reset, Credit, Datagram, Ping };

    struct SentFrame {
        FrameKind kind;
        bool fin;
        std::uint32_t id;
        std::uint64_t offset; // Stream: offset; Credit: the value sent
        std::uint64_t length;
    };

    struct SentPacket {
        std::uint64_t number{0};
        Clock::time_point time{};
        std::size_t bytes{0};
        bool removed{false};
        bool appLimited{false};
        std::uint64_t delivered{0};
        Clock::time_point deliveredTime{};
        std::vector<SentFrame> frames;
    };

    enum class Mode : std::uint8_t { Startup, Drain, ProbeBw, ProbeRtt };

    // Receiving
    [[nodiscard]] bool onAck(std::uint64_t largest, std::uint64_t delayMicros, std::uint64_t bitmap,
                             Clock::time_point now);
    [[nodiscard]] bool onStreamFrame(std::uint32_t id, std::uint64_t offset,
                                     std::span<const std::uint8_t> data, bool fin, TransportSink &sink);
    [[nodiscard]] bool onResetFrame(std::uint32_t id, ResetCode code, TransportSink &sink);
    void onCreditFrame(std::uint32_t id, std::uint64_t consumed, TransportSink &sink);
    [[nodiscard]] bool deliverInOrder(StreamState &stream, std::span<const std::uint8_t> data,
                                      TransportSink &sink);
    void recordReceived(std::uint64_t number, bool ackEliciting, Clock::time_point now);
    /// The state of a stream a frame refers to: existing, or newly opened by the peer (with the
    /// lower ids it skipped). nullptr for a finished stream; `violation` for an impossible id.
    StreamState *streamForFrame(std::uint32_t id, bool &violation);
    [[nodiscard]] bool isRemoteId(std::uint32_t id) const noexcept {
        return ((id & 1U) == 1U) != config_.initiator;
    }

    // Sending
    void writeAck(std::vector<std::uint8_t> &frames, Clock::time_point now);
    [[nodiscard]] bool writeStreamFrames(std::vector<std::uint8_t> &frames, SentPacket &packet);
    [[nodiscard]] bool writeStreamFrame(StreamState &stream, std::vector<std::uint8_t> &frames,
                                        SentPacket &packet);
    void copyStreamBytes(const StreamState &stream, std::uint64_t offset, std::size_t length,
                         std::uint8_t *out) const;
    void track(SentPacket packet, std::size_t size, Clock::time_point now);
    [[nodiscard]] bool ackDue(Clock::time_point now) const noexcept;
    [[nodiscard]] bool canSendStreamData(Clock::time_point now) noexcept;
    [[nodiscard]] bool hasControlFrames() const noexcept;
    [[nodiscard]] bool hasStreamData() const noexcept;

    // Recovery
    void onPacketAcked(SentPacket &packet, Clock::time_point now);
    void onPacketLost(SentPacket &packet, bool congestion);
    void detectLosses(Clock::time_point now);
    void compactSent();
    void updateRtt(Clock::duration latest, Clock::duration ackDelay, Clock::time_point now,
                   bool minRttSample = true);
    void updateProbeRtt(Clock::time_point now);
    [[nodiscard]] Clock::duration probeTimeout() const noexcept;
    void releaseAcked(StreamState &stream);
    void maybeForget(std::uint32_t id);

    // Congestion control and pacing
    void ccOnAck(const SentPacket &packet, Clock::time_point now);
    [[nodiscard]] std::size_t congestionWindow() const noexcept;
    [[nodiscard]] double pacingRate() const noexcept;
    void refillTokens(Clock::time_point now) noexcept;

    TransportConfig config_;
    std::map<std::uint32_t, StreamState> streams_;
    std::uint32_t nextRemoteId_;                // lowest remote id never seen
    std::set<std::uint32_t> awaitedRemote_;     // remote ids below it whose first frame is still due
    std::array<std::uint32_t, 4> roundRobin_{}; // last stream id served, per priority

    // Packet numbers and acknowledgements we send
    std::uint64_t nextNumber_{0};
    bool anyReceived_{false};
    std::uint64_t largestReceived_{0};
    std::uint64_t receivedBitmap_{0}; // bit i: largestReceived_ - 1 - i was received
    Clock::time_point largestReceivedTime_{};
    bool ackPending_{false};
    std::uint64_t largestReceivedAcked_{0}; // largestReceived_ when the last acknowledgement was sent
    std::uint32_t elicitingSinceAck_{0};
    Clock::time_point ackDeadline_{Clock::time_point::max()};
    bool pingPending_{false};

    // Packets we sent
    std::deque<SentPacket> sent_;
    std::size_t bytesInFlight_{0};
    bool anyAcked_{false};
    std::uint64_t largestAcked_{0};
    Clock::time_point lossTime_{Clock::time_point::max()};
    Clock::time_point lastElicitingSent_{};
    std::uint32_t ptoCount_{0};
    std::uint32_t probesPending_{0};

    // RTT
    bool haveRtt_{false};
    Clock::duration srtt_{};
    Clock::duration rttVar_{};
    Clock::duration minRtt_{};
    Clock::duration latestRtt_{};
    Clock::time_point minRttStamp_{};
    bool haveMinRtt_{false}; // measured on acknowledgements, never on the handshake
    Clock::duration probeMinRtt_{};
    Clock::time_point probeRttDone_{};
    bool probeRttDraining_{false};
    Mode modeBeforeProbe_{Mode::ProbeBw};

    // Delivery rate and bandwidth estimate
    std::uint64_t delivered_{0};
    Clock::time_point deliveredTime_{};
    std::uint64_t appLimitedUntil_{0};
    std::uint64_t nextRoundDelivered_{0};
    std::uint64_t roundCount_{0};
    std::array<double, 10> roundMaxBw_{};
    double btlBw_{0.0}; // bytes per second
    double fullBw_{0.0};
    int fullBwCount_{0};
    bool filledPipe_{false};
    Mode mode_{Mode::Startup};
    double pacingGain_{2.885};
    double cwndGain_{2.885};
    std::size_t cycleIndex_{0};
    Clock::time_point cycleStamp_{};
    bool collapsed_{false}; // persistent congestion: minimum window until a new estimate

    // Pacer
    double tokens_{0.0};
    Clock::time_point tokenTime_{};

    // Statistics. The loss ratio is measured over the outcomes of the last kLossWindow packets.
    static constexpr std::size_t kLossWindow = 256;
    void recordOutcome(bool lost) noexcept;
    std::array<std::uint64_t, kLossWindow / 64> outcomes_{}; // bit set: that packet was lost
    std::size_t outcomeCursor_{0};
    std::size_t outcomeCount_{0};
    std::size_t outcomeLost_{0};
    std::uint64_t packetsSent_{0};
    std::uint64_t packetsLost_{0};
    std::uint64_t bytesRetransmitted_{0};
};

} // namespace cytransport::udp::detail
