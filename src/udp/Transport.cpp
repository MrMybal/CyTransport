#include "Transport.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

namespace cytransport::udp::detail {

namespace {

constexpr std::uint64_t kPacketThreshold = 3;
constexpr Clock::duration kGranularity = std::chrono::milliseconds{1};
constexpr Clock::duration kInitialRtt = std::chrono::milliseconds{100};
/// Without a lower RTT sample for this long, the minimum RTT is measured again (ProbeRTT): the
/// window shrinks to half the bandwidth-delay product for kProbeRttDuration, which empties the
/// bottleneck queue for every flow that shares it, so that all of them agree on the path's real
/// minimum RTT. Flows that measured it with a queue in place would otherwise keep a larger window,
/// and an unfair share, for ever.
constexpr Clock::duration kProbeRttInterval = std::chrono::milliseconds{2500};
constexpr Clock::duration kProbeRttDuration = std::chrono::milliseconds{200};
constexpr std::uint32_t kMaxPtoBackoff = 6;
constexpr std::uint32_t kPersistentCongestionPtos = 3;
/// Remote stream ids skipped by a frame for a higher id: they are opened as soon as their own
/// frames arrive. Only the id is kept meanwhile.
constexpr std::size_t kMaxAwaitedStreams = 65536;
/// A sender may overshoot the window by one send (sends are all-or-nothing); beyond this margin it
/// ignores the credits, which is a protocol violation.
constexpr std::uint64_t kMaxReceiveOvershoot = 64ULL * 1024 * 1024;
constexpr std::uint64_t kMaxPrefix = 2 + 255;
constexpr std::size_t kInitialWindowPackets = 10; // as TCP and QUIC: less queueing at start-up
constexpr std::size_t kMinWindowPackets = 4;
constexpr double kStartupGain = 2.885;
constexpr std::array<double, 8> kProbeGains = {1.25, 0.75, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0};

[[nodiscard]] double seconds(Clock::duration value) noexcept {
    return std::chrono::duration<double>(value).count();
}

[[nodiscard]] double millis(Clock::duration value) noexcept {
    return std::chrono::duration<double, std::milli>(value).count();
}

[[nodiscard]] bool overflows(std::uint64_t offset, std::uint64_t length) noexcept {
    return offset > std::numeric_limits<std::uint64_t>::max() - length;
}

} // namespace

// ---------------------------------------------------------------------------------------------------
// RangeSet
// ---------------------------------------------------------------------------------------------------

void RangeSet::add(std::uint64_t begin, std::uint64_t end) {
    if (begin >= end) {
        return;
    }
    auto it = ranges_.upper_bound(begin);
    if (it != ranges_.begin()) {
        const auto previous = std::prev(it);
        if (previous->second >= begin) {
            begin = previous->first;
            end = std::max(end, previous->second);
            it = ranges_.erase(previous);
        }
    }
    while (it != ranges_.end() && it->first <= end) {
        end = std::max(end, it->second);
        it = ranges_.erase(it);
    }
    ranges_.emplace(begin, end);
}

void RangeSet::remove(std::uint64_t begin, std::uint64_t end) {
    if (begin >= end) {
        return;
    }
    auto it = ranges_.upper_bound(begin);
    if (it != ranges_.begin()) {
        --it;
    }
    while (it != ranges_.end() && it->first < end) {
        const std::uint64_t first = it->first;
        const std::uint64_t last = it->second;
        if (last <= begin) {
            ++it;
            continue;
        }
        it = ranges_.erase(it);
        if (first < begin) {
            ranges_.emplace(first, begin);
        }
        if (last > end) {
            ranges_.emplace(end, last);
            break;
        }
    }
}

std::uint64_t RangeSet::prefixEnd() const noexcept {
    if (ranges_.empty() || ranges_.begin()->first != 0) {
        return 0;
    }
    return ranges_.begin()->second;
}

// ---------------------------------------------------------------------------------------------------
// Construction and commands
// ---------------------------------------------------------------------------------------------------

Transport::Transport(const TransportConfig &config, Clock::time_point now)
    : config_(config), nextRemoteId_(config.initiator ? 2U : 1U), deliveredTime_(now), cycleStamp_(now),
      tokens_(static_cast<double>(16 * (config.frameBudget + kDataHeaderSize + crypto::kTagSize))),
      tokenTime_(now) {}

void Transport::openStream(std::uint32_t id, StreamPriority priority, std::string_view protocolId) {
    StreamState &stream = streams_[id];
    stream.id = id;
    stream.priority = priority;
    stream.local = true;
    stream.opened = true;
    // The stream starts with its prefix: priority (1), protocol id length (1), protocol id.
    std::vector<std::uint8_t> prefix;
    prefix.reserve(2 + protocolId.size());
    prefix.push_back(static_cast<std::uint8_t>(priority));
    prefix.push_back(static_cast<std::uint8_t>(protocolId.size()));
    prefix.insert(prefix.end(), protocolId.begin(), protocolId.end());
    stream.writeEnd = prefix.size();
    stream.chunks.push_back(Chunk{0, std::move(prefix)});
}

void Transport::appendData(std::uint32_t id, std::vector<std::uint8_t> bytes) {
    const auto it = streams_.find(id);
    if (it == streams_.end() || bytes.empty()) {
        return;
    }
    StreamState &stream = it->second;
    if (stream.finQueued || stream.resetQueued || stream.remoteEnded) {
        return; // the stream ended: the bytes cannot be delivered any more
    }
    const std::uint64_t offset = stream.writeEnd;
    stream.writeEnd += bytes.size();
    stream.chunks.push_back(Chunk{offset, std::move(bytes)});
}

void Transport::finishStream(std::uint32_t id) {
    const auto it = streams_.find(id);
    if (it == streams_.end() || it->second.finQueued || it->second.resetQueued) {
        return;
    }
    StreamState &stream = it->second;
    stream.finQueued = true;
    stream.segments.clear(); // a closed stream drops what it has not delivered
    if (!stream.remoteEnded) {
        stream.finPending = true;
    }
    maybeForget(id);
}

void Transport::resetStream(std::uint32_t id, ResetCode code) {
    const auto it = streams_.find(id);
    if (it == streams_.end() || it->second.resetQueued) {
        return;
    }
    StreamState &stream = it->second;
    stream.resetQueued = true;
    stream.resetCode = code;
    stream.segments.clear();
    stream.chunks.clear();
    stream.lost.clear();
    stream.nextNew = stream.writeEnd;
    stream.finPending = false;
    if (!stream.remoteEnded) {
        stream.resetPending = true;
    }
    maybeForget(id);
}

void Transport::addCredit(std::uint32_t id, std::uint64_t bytes) {
    const auto it = streams_.find(id);
    if (it == streams_.end() || bytes == 0) {
        return;
    }
    StreamState &stream = it->second;
    if (stream.remoteEnded || stream.finQueued || stream.resetQueued) {
        return; // the peer will not send any more
    }
    stream.consumed += bytes;
    // Credits ride along with other frames; one gets a packet of its own once it matters.
    const std::uint64_t threshold = std::max<std::uint64_t>(1, config_.localStreamWindow / 8);
    if (stream.consumed - stream.creditSent >= threshold) {
        stream.creditPending = true;
    }
}

void Transport::seedRtt(Clock::duration sample, Clock::time_point now) {
    if (!haveRtt_) {
        // Smoothed RTT only: the sample includes the peer's public-key computations, which must not
        // inflate the minimum RTT the congestion controller relies on.
        updateRtt(sample, Clock::duration::zero(), now, false);
    }
}

// ---------------------------------------------------------------------------------------------------
// Receiving
// ---------------------------------------------------------------------------------------------------

bool Transport::onPacket(std::uint64_t number, std::span<const std::uint8_t> frames, Clock::time_point now,
                         TransportSink &sink) {
    bool eliciting = false;
    std::size_t pos = 0;
    const std::size_t size = frames.size();
    while (pos < size) {
        const auto type = static_cast<FrameType>(frames[pos]);
        ++pos;
        switch (type) {
        case FrameType::Ping:
            eliciting = true;
            break;
        case FrameType::Ack: {
            if (size - pos < kAckFrameSize - 1) {
                return false;
            }
            const std::uint64_t largest = getU64(frames.data() + pos);
            const std::uint64_t delay = getU32(frames.data() + pos + 8);
            const std::uint64_t bitmap = getU64(frames.data() + pos + 12);
            pos += kAckFrameSize - 1;
            if (!onAck(largest, delay, bitmap, now)) {
                return false;
            }
            break;
        }
        case FrameType::Stream:
        case FrameType::StreamFin: {
            if (size - pos < kStreamFrameHeaderSize - 1) {
                return false;
            }
            const std::uint32_t id = getU32(frames.data() + pos);
            const std::uint64_t offset = getU64(frames.data() + pos + 4);
            const std::size_t length = getU16(frames.data() + pos + 12);
            pos += kStreamFrameHeaderSize - 1;
            if (size - pos < length || overflows(offset, length)) {
                return false;
            }
            eliciting = true;
            if (!onStreamFrame(id, offset, frames.subspan(pos, length), type == FrameType::StreamFin, sink)) {
                return false;
            }
            pos += length;
            break;
        }
        case FrameType::Reset: {
            if (size - pos < kResetFrameSize - 1) {
                return false;
            }
            const std::uint32_t id = getU32(frames.data() + pos);
            const std::uint8_t code = frames[pos + 4];
            pos += kResetFrameSize - 1;
            if (code < static_cast<std::uint8_t>(ResetCode::Aborted) ||
                code > static_cast<std::uint8_t>(ResetCode::ProtocolError)) {
                return false;
            }
            eliciting = true;
            if (!onResetFrame(id, static_cast<ResetCode>(code), sink)) {
                return false;
            }
            break;
        }
        case FrameType::Credit: {
            if (size - pos < kCreditFrameSize - 1) {
                return false;
            }
            const std::uint32_t id = getU32(frames.data() + pos);
            const std::uint64_t consumed = getU64(frames.data() + pos + 4);
            pos += kCreditFrameSize - 1;
            eliciting = true;
            onCreditFrame(id, consumed, sink);
            break;
        }
        case FrameType::Datagram: {
            if (size - pos < kDatagramFrameHeaderSize - 1) {
                return false;
            }
            const std::uint8_t channel = frames[pos];
            eliciting = true;
            sink.datagram(channel, frames.subspan(pos + 1));
            pos = size;
            break;
        }
        case FrameType::Fragment:
        case FrameType::Relay:
        case FrameType::Introduce:
        case FrameType::Introduction:
            eliciting = true;
            if (!sink.extension(type, frames.subspan(pos))) {
                return false;
            }
            pos = size;
            break;
        case FrameType::Close: {
            if (size - pos < kCloseFrameSize - 1) {
                return false;
            }
            recordReceived(number, false, now);
            sink.closed(static_cast<CloseReason>(frames[pos]));
            return true;
        }
        default:
            return false;
        }
    }
    recordReceived(number, eliciting, now);
    return true;
}

void Transport::recordReceived(std::uint64_t number, bool ackEliciting, Clock::time_point now) {
    bool outOfOrder = false;
    if (!anyReceived_) {
        anyReceived_ = true;
        largestReceived_ = number;
        receivedBitmap_ = 0;
        largestReceivedTime_ = now;
    } else if (number > largestReceived_) {
        const std::uint64_t shift = number - largestReceived_;
        if (shift > 64) {
            receivedBitmap_ = 0;
        } else if (shift == 64) {
            receivedBitmap_ = std::uint64_t{1} << 63;
        } else {
            receivedBitmap_ = (receivedBitmap_ << shift) | (std::uint64_t{1} << (shift - 1));
        }
        outOfOrder = shift > 1; // a gap: let the sender know at once
        largestReceived_ = number;
        largestReceivedTime_ = now;
    } else if (number < largestReceived_) {
        const std::uint64_t distance = largestReceived_ - 1 - number;
        if (distance < 64) {
            receivedBitmap_ |= std::uint64_t{1} << distance;
        }
        outOfOrder = true;
    }
    ackPending_ = true;
    if (ackEliciting) {
        ++elicitingSinceAck_;
        if (elicitingSinceAck_ == 1) {
            ackDeadline_ = now + config_.maxAckDelay;
        }
        if (elicitingSinceAck_ >= 2 || outOfOrder) {
            ackDeadline_ = now;
        }
    }
}

bool Transport::onAck(std::uint64_t largest, std::uint64_t delayMicros, std::uint64_t bitmap,
                      Clock::time_point now) {
    if (largest >= nextNumber_) {
        return false; // acknowledges a packet never sent
    }
    bool anyNewlyAcked = false;
    bool largestNewlyAcked = false;
    Clock::time_point largestSentTime{};
    const auto ackOne = [&](std::uint64_t number) {
        const auto it = std::lower_bound(
            sent_.begin(), sent_.end(), number,
            [](const SentPacket &packet, std::uint64_t value) { return packet.number < value; });
        if (it == sent_.end() || it->number != number || it->removed) {
            return;
        }
        if (number == largest) {
            largestNewlyAcked = true;
            largestSentTime = it->time;
        }
        onPacketAcked(*it, now);
        anyNewlyAcked = true;
    };
    ackOne(largest);
    for (std::uint64_t i = 0; i < 64 && i < largest; ++i) {
        if (((bitmap >> i) & 1U) != 0) {
            ackOne(largest - 1 - i);
        }
    }
    if (!anyAcked_ || largest > largestAcked_) {
        largestAcked_ = largest;
        anyAcked_ = true;
    }
    if (largestNewlyAcked) {
        updateRtt(now - largestSentTime, std::chrono::microseconds{delayMicros}, now);
    }
    if (anyNewlyAcked) {
        ptoCount_ = 0;
    }
    detectLosses(now);
    compactSent();
    return true;
}

Transport::StreamState *Transport::streamForFrame(std::uint32_t id, bool &violation) {
    violation = false;
    if (const auto it = streams_.find(id); it != streams_.end()) {
        return &it->second;
    }
    if (!isRemoteId(id)) {
        return nullptr; // a local stream that has finished
    }
    if (id < nextRemoteId_) {
        if (awaitedRemote_.erase(id) == 0) {
            return nullptr; // a remote stream that has finished
        }
    } else {
        // The frames of the lower ids the peer opened before this one have not arrived yet: they
        // are awaited, not finished.
        const std::size_t skipped = (id - nextRemoteId_) / 2;
        if (id > 0xFFFFFFF0U || awaitedRemote_.size() + skipped > kMaxAwaitedStreams) {
            violation = true;
            return nullptr;
        }
        for (std::uint32_t n = nextRemoteId_; n < id; n += 2) {
            awaitedRemote_.insert(n);
        }
        nextRemoteId_ = id + 2;
    }
    StreamState &stream = streams_[id];
    stream.id = id;
    stream.local = false;
    return &stream;
}

bool Transport::onStreamFrame(std::uint32_t id, std::uint64_t offset, std::span<const std::uint8_t> data,
                              bool fin, TransportSink &sink) {
    bool violation = false;
    StreamState *found = streamForFrame(id, violation);
    if (found == nullptr) {
        return !violation;
    }
    StreamState &stream = *found;
    if (stream.remoteEnded || stream.finQueued || stream.resetQueued) {
        return true; // ended on this side: the bytes are no longer wanted
    }
    const std::uint64_t end = offset + data.size();
    if (fin) {
        if ((stream.finReceived && stream.finalSize != end) || end < stream.recvNext) {
            return false;
        }
        stream.finReceived = true;
        stream.finalSize = end;
    }
    if (stream.finReceived && end > stream.finalSize) {
        return false;
    }
    // Bounded by what the application consumed, not by what was received: a paused reader
    // returns no credit, and a peer that keeps sending regardless is ignoring the window.
    if (end > stream.consumed + config_.localStreamWindow + kMaxReceiveOvershoot + kMaxPrefix) {
        return false;
    }

    if (end > stream.recvNext) {
        if (offset <= stream.recvNext) {
            // In order: delivered straight from the packet.
            const auto skip = static_cast<std::size_t>(stream.recvNext - offset);
            stream.recvNext = end;
            if (!deliverInOrder(stream, data.subspan(skip), sink)) {
                return false;
            }
        } else {
            auto [it, inserted] = stream.segments.try_emplace(offset);
            if (inserted || it->second.size() < data.size()) {
                it->second.assign(data.begin(), data.end());
            }
        }
        while (!stream.segments.empty()) {
            const auto it = stream.segments.begin();
            if (it->first > stream.recvNext) {
                break;
            }
            const std::uint64_t segmentEnd = it->first + it->second.size();
            if (segmentEnd <= stream.recvNext) {
                stream.segments.erase(it);
                continue;
            }
            const auto skip = static_cast<std::size_t>(stream.recvNext - it->first);
            const std::vector<std::uint8_t> bytes = std::move(it->second);
            stream.segments.erase(it);
            stream.recvNext = segmentEnd;
            if (!deliverInOrder(stream, std::span<const std::uint8_t>(bytes).subspan(skip), sink)) {
                return false;
            }
        }
    }

    if (stream.finReceived && stream.recvNext == stream.finalSize && !stream.remoteEnded) {
        if (!stream.opened) {
            return false; // ended before its prefix was complete
        }
        stream.remoteEnded = true;
        // A graceful close ends both directions: what we still had to send will not be read.
        stream.chunks.clear();
        stream.lost.clear();
        stream.finPending = false;
        stream.creditPending = false;
        sink.streamEnded(id, TransportError::None);
        maybeForget(id);
    }
    return true;
}

bool Transport::deliverInOrder(StreamState &stream, std::span<const std::uint8_t> data, TransportSink &sink) {
    std::size_t used = 0;
    while (!stream.opened && used < data.size()) {
        stream.prefix.push_back(data[used++]);
        if (stream.prefix.size() >= 2 && stream.prefix.size() == 2U + stream.prefix[1]) {
            const std::string_view protocolId(reinterpret_cast<const char *>(stream.prefix.data() + 2),
                                              stream.prefix.size() - 2);
            if (stream.prefix[0] > static_cast<std::uint8_t>(StreamPriority::Background) ||
                !isValidProtocolId(protocolId)) {
                return false;
            }
            stream.priority = static_cast<StreamPriority>(stream.prefix[0]);
            stream.opened = true;
            sink.streamOpened(stream.id, stream.priority, protocolId);
        }
    }
    if (used < data.size()) {
        sink.streamData(stream.id, data.subspan(used));
    }
    return true;
}

bool Transport::onResetFrame(std::uint32_t id, ResetCode code, TransportSink &sink) {
    bool violation = false;
    StreamState *found = streamForFrame(id, violation);
    if (found == nullptr) {
        return !violation;
    }
    StreamState &stream = *found;
    if (stream.remoteEnded) {
        return true;
    }
    stream.remoteEnded = true;
    stream.segments.clear();
    stream.chunks.clear();
    stream.lost.clear();
    stream.finPending = false;
    stream.creditPending = false;
    if (stream.opened) {
        sink.streamEnded(id, code == ResetCode::ProtocolNotSupported ? TransportError::ProtocolNotSupported
                                                                     : TransportError::StreamReset);
    }
    maybeForget(id);
    return true;
}

void Transport::onCreditFrame(std::uint32_t id, std::uint64_t consumed, TransportSink &sink) {
    const auto it = streams_.find(id);
    if (it == streams_.end() || consumed <= it->second.peerConsumed) {
        return; // finished stream, or an old or duplicated credit
    }
    const std::uint64_t delta = consumed - it->second.peerConsumed;
    it->second.peerConsumed = consumed;
    sink.streamCredit(id, delta);
}

// ---------------------------------------------------------------------------------------------------
// Sending
// ---------------------------------------------------------------------------------------------------

void Transport::writeAck(std::vector<std::uint8_t> &frames, Clock::time_point now) {
    const auto delay =
        std::chrono::duration_cast<std::chrono::microseconds>(now - largestReceivedTime_).count();
    const auto delayMicros = static_cast<std::uint32_t>(
        std::clamp<long long>(delay, 0, std::numeric_limits<std::uint32_t>::max()));
    const std::size_t at = frames.size();
    frames.resize(at + kAckFrameSize);
    frames[at] = static_cast<std::uint8_t>(FrameType::Ack);
    putU64(frames.data() + at + 1, largestReceived_);
    putU32(frames.data() + at + 9, delayMicros);
    putU64(frames.data() + at + 13, receivedBitmap_);
    ackPending_ = false;
    elicitingSinceAck_ = 0;
    ackDeadline_ = Clock::time_point::max();
    largestReceivedAcked_ = largestReceived_;
}

void Transport::buildAck(std::vector<std::uint8_t> &frames, std::uint64_t &number, Clock::time_point now) {
    frames.clear();
    writeAck(frames, now);
    number = nextNumber_++;
}

bool Transport::ackDue(Clock::time_point now) const noexcept {
    return ackPending_ && elicitingSinceAck_ > 0 && now >= ackDeadline_;
}

bool Transport::hasControlFrames() const noexcept {
    for (const auto &entry : streams_) {
        if (entry.second.resetPending || entry.second.creditPending) {
            return true;
        }
    }
    return false;
}

bool Transport::hasStreamData() const noexcept {
    for (const auto &entry : streams_) {
        if (entry.second.hasStreamData()) {
            return true;
        }
    }
    return false;
}

bool Transport::canSendStreamData(Clock::time_point now) noexcept {
    if (probesPending_ > 0) {
        return true;
    }
    const std::size_t packetSize = config_.frameBudget + kDataHeaderSize + crypto::kTagSize;
    if (bytesInFlight_ + packetSize > congestionWindow()) {
        return false;
    }
    refillTokens(now);
    return pacingRate() <= 0.0 || tokens_ >= static_cast<double>(packetSize);
}

void Transport::buildDatagram(std::uint8_t channel, std::span<const std::uint8_t> payload,
                              std::vector<std::uint8_t> &frames, std::uint64_t &number,
                              Clock::time_point now) {
    frames.clear();
    if (ackPending_ && kAckFrameSize + kDatagramFrameHeaderSize + payload.size() <= config_.frameBudget) {
        writeAck(frames, now);
    }
    frames.push_back(static_cast<std::uint8_t>(FrameType::Datagram));
    frames.push_back(channel);
    frames.insert(frames.end(), payload.begin(), payload.end());
    number = nextNumber_++;
    SentPacket packet;
    packet.number = number;
    packet.frames.push_back(SentFrame{FrameKind::Datagram, false, 0, 0, 0});
    track(std::move(packet), frames.size() + kDataHeaderSize + crypto::kTagSize, now);
}

void Transport::buildUnreliable(std::span<const std::uint8_t> frame, std::vector<std::uint8_t> &frames,
                                std::uint64_t &number, Clock::time_point now) {
    frames.clear();
    if (ackPending_ && kAckFrameSize + frame.size() <= config_.frameBudget) {
        writeAck(frames, now);
    }
    frames.insert(frames.end(), frame.begin(), frame.end());
    number = nextNumber_++;
    SentPacket packet;
    packet.number = number;
    packet.frames.push_back(SentFrame{FrameKind::Datagram, false, 0, 0, 0});
    track(std::move(packet), frames.size() + kDataHeaderSize + crypto::kTagSize, now);
}

bool Transport::buildPacket(std::vector<std::uint8_t> &frames, std::uint64_t &number, Clock::time_point now) {
    frames.clear();
    const bool control = pingPending_ || hasControlFrames();
    const bool streamData = hasStreamData() && canSendStreamData(now);
    if (!control && !streamData && !ackDue(now)) {
        return false;
    }
    const std::size_t budget = config_.frameBudget;
    SentPacket packet;
    if (ackPending_) {
        writeAck(frames, now);
    }

    // Control frames first: they unblock the peer.
    for (auto &entry : streams_) {
        StreamState &stream = entry.second;
        if (stream.resetPending && frames.size() + kResetFrameSize <= budget) {
            const std::size_t at = frames.size();
            frames.resize(at + kResetFrameSize);
            frames[at] = static_cast<std::uint8_t>(FrameType::Reset);
            putU32(frames.data() + at + 1, stream.id);
            frames[at + 5] = static_cast<std::uint8_t>(stream.resetCode);
            stream.resetPending = false;
            packet.frames.push_back(SentFrame{FrameKind::Reset, false, stream.id, 0, 0});
        }
        // A pending credit, or any newer one while a packet goes out anyway.
        if (stream.consumed > stream.creditSent && (stream.creditPending || control || streamData) &&
            !stream.remoteEnded && frames.size() + kCreditFrameSize <= budget) {
            const std::size_t at = frames.size();
            frames.resize(at + kCreditFrameSize);
            frames[at] = static_cast<std::uint8_t>(FrameType::Credit);
            putU32(frames.data() + at + 1, stream.id);
            putU64(frames.data() + at + 5, stream.consumed);
            stream.creditSent = stream.consumed;
            stream.creditPending = false;
            packet.frames.push_back(SentFrame{FrameKind::Credit, false, stream.id, stream.consumed, 0});
        } else if (stream.creditPending && stream.consumed <= stream.creditSent) {
            stream.creditPending = false;
        }
    }
    if (pingPending_ && frames.size() + 1 <= budget) {
        frames.push_back(static_cast<std::uint8_t>(FrameType::Ping));
        pingPending_ = false;
        packet.frames.push_back(SentFrame{FrameKind::Ping, false, 0, 0, 0});
    }
    if (streamData) {
        (void)writeStreamFrames(frames, packet);
    }
    if (!hasStreamData()) {
        probesPending_ = 0; // nothing left to probe with: the Ping does it
    }
    if (frames.empty()) {
        return false;
    }
    number = nextNumber_++;
    packet.number = number;
    if (!packet.frames.empty()) {
        if (probesPending_ > 0) {
            --probesPending_;
        }
        track(std::move(packet), frames.size() + kDataHeaderSize + crypto::kTagSize, now);
    }
    // Out of data with room in the window: rate samples taken until this flight is acknowledged
    // measure the application, not the network.
    if (!hasStreamData() && bytesInFlight_ < congestionWindow()) {
        appLimitedUntil_ = std::max<std::uint64_t>(delivered_ + bytesInFlight_, 1);
    }
    return true;
}

bool Transport::writeStreamFrames(std::vector<std::uint8_t> &frames, SentPacket &packet) {
    bool wrote = false;
    for (std::size_t priority = 0; priority < roundRobin_.size(); ++priority) {
        while (frames.size() + kStreamFrameHeaderSize < config_.frameBudget) {
            // Round robin within the class: the next stream after the one served last.
            StreamState *chosen = nullptr;
            const std::uint32_t last = roundRobin_[priority];
            for (auto it = streams_.upper_bound(last); it != streams_.end() && chosen == nullptr; ++it) {
                if (static_cast<std::size_t>(it->second.priority) == priority && it->second.hasStreamData()) {
                    chosen = &it->second;
                }
            }
            for (auto it = streams_.begin(); it != streams_.end() && it->first <= last && chosen == nullptr;
                 ++it) {
                if (static_cast<std::size_t>(it->second.priority) == priority && it->second.hasStreamData()) {
                    chosen = &it->second;
                }
            }
            if (chosen == nullptr) {
                break; // nothing more in this class: the next class gets the room
            }
            roundRobin_[priority] = chosen->id;
            if (!writeStreamFrame(*chosen, frames, packet)) {
                break;
            }
            wrote = true;
        }
    }
    return wrote;
}

bool Transport::writeStreamFrame(StreamState &stream, std::vector<std::uint8_t> &frames, SentPacket &packet) {
    const std::size_t room = config_.frameBudget - frames.size() - kStreamFrameHeaderSize;
    std::uint64_t offset = 0;
    std::size_t length = 0;
    if (!stream.lost.empty()) {
        const auto [begin, end] = stream.lost.front();
        offset = begin;
        length = static_cast<std::size_t>(std::min<std::uint64_t>(end - begin, room));
        stream.lost.remove(begin, begin + length);
        bytesRetransmitted_ += length;
    } else if (stream.nextNew < stream.writeEnd) {
        offset = stream.nextNew;
        length = static_cast<std::size_t>(std::min<std::uint64_t>(stream.writeEnd - stream.nextNew, room));
        stream.nextNew += length;
    } else if (stream.finPending) {
        offset = stream.writeEnd;
    } else {
        return false;
    }
    const bool fin = stream.finPending && offset + length == stream.writeEnd;
    if (fin) {
        stream.finPending = false;
    }
    const std::size_t at = frames.size();
    frames.resize(at + kStreamFrameHeaderSize + length);
    frames[at] = static_cast<std::uint8_t>(fin ? FrameType::StreamFin : FrameType::Stream);
    putU32(frames.data() + at + 1, stream.id);
    putU64(frames.data() + at + 5, offset);
    putU16(frames.data() + at + 13, static_cast<std::uint16_t>(length));
    if (length > 0) {
        copyStreamBytes(stream, offset, length, frames.data() + at + kStreamFrameHeaderSize);
    }
    packet.frames.push_back(SentFrame{FrameKind::Stream, fin, stream.id, offset, length});
    return true;
}

void Transport::copyStreamBytes(const StreamState &stream, std::uint64_t offset, std::size_t length,
                                std::uint8_t *out) const {
    auto it = std::upper_bound(stream.chunks.begin(), stream.chunks.end(), offset,
                               [](std::uint64_t value, const Chunk &chunk) { return value < chunk.offset; });
    if (it == stream.chunks.begin()) {
        return; // cannot happen: unacknowledged bytes are always buffered
    }
    --it;
    while (length > 0 && it != stream.chunks.end()) {
        const auto skip = static_cast<std::size_t>(offset - it->offset);
        const std::size_t take = std::min(length, it->bytes.size() - skip);
        std::memcpy(out, it->bytes.data() + skip, take);
        out += take;
        offset += take;
        length -= take;
        ++it;
    }
}

void Transport::buildClose(CloseReason reason, std::vector<std::uint8_t> &frames, std::uint64_t &number) {
    frames.clear();
    frames.push_back(static_cast<std::uint8_t>(FrameType::Close));
    frames.push_back(static_cast<std::uint8_t>(reason));
    number = nextNumber_++;
}

void Transport::track(SentPacket packet, std::size_t size, Clock::time_point now) {
    if (bytesInFlight_ == 0) {
        deliveredTime_ = now; // after an idle period: idle time is not delivery time
    }
    packet.time = now;
    packet.bytes = size;
    packet.delivered = delivered_;
    packet.deliveredTime = deliveredTime_;
    packet.appLimited = appLimitedUntil_ > 0;
    bytesInFlight_ += size;
    lastElicitingSent_ = now;
    ++packetsSent_;
    refillTokens(now);
    const double burst = std::max(16.0 * static_cast<double>(size), pacingRate() * 0.025);
    tokens_ = std::max(tokens_ - static_cast<double>(size), -burst);
    sent_.push_back(std::move(packet));
}

// ---------------------------------------------------------------------------------------------------
// Recovery
// ---------------------------------------------------------------------------------------------------

void Transport::onPacketAcked(SentPacket &packet, Clock::time_point now) {
    packet.removed = true;
    bytesInFlight_ -= std::min(bytesInFlight_, packet.bytes);
    recordOutcome(false);
    std::vector<std::uint32_t> touched;
    for (const SentFrame &frame : packet.frames) {
        const auto it = streams_.find(frame.id);
        if (it == streams_.end()) {
            continue;
        }
        StreamState &stream = it->second;
        switch (frame.kind) {
        case FrameKind::Stream:
            stream.acked.add(frame.offset, frame.offset + frame.length);
            stream.lost.remove(frame.offset, frame.offset + frame.length);
            if (frame.fin) {
                stream.finAcked = true;
            }
            releaseAcked(stream);
            touched.push_back(frame.id);
            break;
        case FrameKind::Reset:
            stream.resetAcked = true;
            touched.push_back(frame.id);
            break;
        case FrameKind::Credit:
            stream.creditAcked = std::max(stream.creditAcked, frame.offset);
            break;
        default:
            break;
        }
    }
    ccOnAck(packet, now);
    packet.frames.clear();
    for (const std::uint32_t id : touched) {
        maybeForget(id);
    }
}

void Transport::onPacketLost(SentPacket &packet, bool congestion) {
    packet.removed = true;
    bytesInFlight_ -= std::min(bytesInFlight_, packet.bytes);
    if (congestion) {
        recordOutcome(true);
        ++packetsLost_;
    }
    for (const SentFrame &frame : packet.frames) {
        const auto it = streams_.find(frame.id);
        if (it == streams_.end()) {
            continue;
        }
        StreamState &stream = it->second;
        switch (frame.kind) {
        case FrameKind::Stream:
            if (!stream.resetQueued && !stream.remoteEnded) {
                // Send again what the peer has not acknowledged through another copy.
                const std::uint64_t from = frame.offset;
                const std::uint64_t to = frame.offset + frame.length;
                stream.lost.add(from, to);
                stream.acked.forEachOverlap(from, to, [&](std::uint64_t begin, std::uint64_t end) {
                    stream.lost.remove(std::max(begin, from), std::min(end, to));
                });
                if (frame.fin && !stream.finAcked) {
                    stream.finPending = true;
                }
            }
            break;
        case FrameKind::Reset:
            if (!stream.resetAcked) {
                stream.resetPending = true;
            }
            break;
        case FrameKind::Credit:
            if (stream.creditAcked < stream.consumed && !stream.remoteEnded) {
                stream.creditSent = std::min(stream.creditSent, stream.creditAcked);
                stream.creditPending = true;
            }
            break;
        default:
            break;
        }
    }
    packet.frames.clear();
}

void Transport::detectLosses(Clock::time_point now) {
    lossTime_ = Clock::time_point::max();
    if (!anyAcked_) {
        return;
    }
    // RFC 9002 uses 9/8 of the RTT; the variance is added so that delay jitter alone, common on
    // the paths this backend targets, is not mistaken for loss.
    const Clock::duration rtt = haveRtt_ ? std::max(latestRtt_, srtt_) : kInitialRtt;
    const Clock::duration lossDelay = std::max<Clock::duration>(rtt * 9 / 8 + rttVar_, kGranularity);
    for (SentPacket &packet : sent_) {
        if (packet.removed) {
            continue;
        }
        if (packet.number > largestAcked_) {
            break;
        }
        if (largestAcked_ - packet.number >= kPacketThreshold || packet.time + lossDelay <= now) {
            onPacketLost(packet, true);
        } else {
            lossTime_ = std::min(lossTime_, packet.time + lossDelay);
        }
    }
}

void Transport::compactSent() {
    while (!sent_.empty() && sent_.front().removed) {
        sent_.pop_front();
    }
}

void Transport::updateRtt(Clock::duration latest, Clock::duration ackDelay, Clock::time_point now,
                          bool minRttSample) {
    if (latest <= Clock::duration::zero()) {
        latest = std::chrono::microseconds{1};
    }
    latestRtt_ = latest;
    if (minRttSample) {
        if (!haveMinRtt_ || latest <= minRtt_) {
            minRtt_ = latest;
            minRttStamp_ = now;
            haveMinRtt_ = true;
        }
        if (mode_ == Mode::ProbeRtt) {
            probeMinRtt_ = std::min(probeMinRtt_, latest);
        }
    }
    if (!haveRtt_) {
        haveRtt_ = true;
        srtt_ = latest;
        rttVar_ = latest / 2;
        return;
    }
    // RFC 6298 smoothing, on a sample corrected by the delay the peer held its acknowledgement.
    const Clock::duration delay = std::min(ackDelay, config_.maxAckDelay * 4);
    const Clock::duration floor = haveMinRtt_ ? minRtt_ : Clock::duration::zero();
    const Clock::duration adjusted = latest > floor + delay ? latest - delay : latest;
    const Clock::duration deviation = srtt_ > adjusted ? srtt_ - adjusted : adjusted - srtt_;
    rttVar_ = (rttVar_ * 3 + deviation) / 4;
    srtt_ = (srtt_ * 7 + adjusted) / 8;
}

Clock::duration Transport::probeTimeout() const noexcept {
    const Clock::duration base =
        haveRtt_ ? srtt_ + std::max(rttVar_ * 4, kGranularity) + config_.maxAckDelay : kInitialRtt * 2;
    return base * (std::int64_t{1} << std::min(ptoCount_, kMaxPtoBackoff));
}

void Transport::releaseAcked(StreamState &stream) {
    const std::uint64_t prefix = stream.acked.prefixEnd();
    while (!stream.chunks.empty() &&
           stream.chunks.front().offset + stream.chunks.front().bytes.size() <= prefix) {
        stream.chunks.pop_front();
    }
}

void Transport::maybeForget(std::uint32_t id) {
    const auto it = streams_.find(id);
    if (it == streams_.end()) {
        return;
    }
    const StreamState &stream = it->second;
    const bool sendDone = stream.remoteEnded || stream.resetAcked ||
                          (stream.finAcked && stream.acked.prefixEnd() >= stream.writeEnd);
    const bool receiveDone = stream.remoteEnded || stream.finQueued || stream.resetQueued;
    if (sendDone && receiveDone) {
        streams_.erase(it);
    }
}

Clock::time_point Transport::nextTimeout(Clock::time_point now) const {
    Clock::time_point next = Clock::time_point::max();
    if (ackPending_ && elicitingSinceAck_ > 0) {
        next = std::min(next, ackDeadline_);
    }
    next = std::min(next, lossTime_);
    if (bytesInFlight_ > 0) {
        next = std::min(next, lastElicitingSent_ + probeTimeout());
    }
    if (pingPending_ || hasControlFrames() || (probesPending_ > 0 && hasStreamData())) {
        return now;
    }
    const std::size_t packetSize = config_.frameBudget + kDataHeaderSize + crypto::kTagSize;
    if (hasStreamData() && bytesInFlight_ + packetSize <= congestionWindow()) {
        const double rate = pacingRate();
        if (rate <= 0.0) {
            return now;
        }
        const double burst = std::max(16.0 * static_cast<double>(packetSize), rate * 0.025);
        const double tokens = std::min(tokens_ + rate * seconds(now - tokenTime_), burst);
        if (tokens >= static_cast<double>(packetSize)) {
            return now;
        }
        const auto wait = std::chrono::duration_cast<Clock::duration>(
            std::chrono::duration<double>((static_cast<double>(packetSize) - tokens) / rate));
        next = std::min(next, now + wait);
    }
    return next;
}

void Transport::onTimeout(Clock::time_point now) {
    if (lossTime_ <= now) {
        detectLosses(now);
        compactSent();
        return;
    }
    if (bytesInFlight_ == 0 || lastElicitingSent_ + probeTimeout() > now) {
        return;
    }
    // Probe timeout: send the oldest outstanding data again, and elicit an acknowledgement.
    ++ptoCount_;
    for (SentPacket &packet : sent_) {
        if (!packet.removed) {
            onPacketLost(packet, false);
            break;
        }
    }
    compactSent();
    probesPending_ = 2;
    pingPending_ = true;
    lastElicitingSent_ = now;
    if (ptoCount_ >= kPersistentCongestionPtos) {
        // Persistent congestion: forget the estimate and restart from the minimum window.
        collapsed_ = true;
        roundMaxBw_.fill(0.0);
        btlBw_ = 0.0;
        fullBw_ = 0.0;
        fullBwCount_ = 0;
        filledPipe_ = false;
        mode_ = Mode::Startup;
        pacingGain_ = kStartupGain;
        cwndGain_ = kStartupGain;
    }
}

// ---------------------------------------------------------------------------------------------------
// Congestion control and pacing
// ---------------------------------------------------------------------------------------------------

void Transport::ccOnAck(const SentPacket &packet, Clock::time_point now) {
    delivered_ += packet.bytes;
    deliveredTime_ = now;
    if (appLimitedUntil_ > 0 && delivered_ > appLimitedUntil_) {
        appLimitedUntil_ = 0;
    }

    bool roundStart = false;
    if (packet.delivered >= nextRoundDelivered_) {
        nextRoundDelivered_ = delivered_;
        ++roundCount_;
        roundStart = true;
        roundMaxBw_[roundCount_ % roundMaxBw_.size()] = 0.0;
    }

    // Delivery rate over the interval since this packet was sent. Shorter than the minimum RTT, the
    // interval only measures how acknowledgements were bunched.
    const Clock::duration interval = now - packet.deliveredTime;
    if (interval > Clock::duration::zero() && (!haveMinRtt_ || interval >= minRtt_)) {
        const double rate = static_cast<double>(delivered_ - packet.delivered) / seconds(interval);
        if (!packet.appLimited || rate > btlBw_) {
            double &slot = roundMaxBw_[roundCount_ % roundMaxBw_.size()];
            slot = std::max(slot, rate);
            btlBw_ = *std::max_element(roundMaxBw_.begin(), roundMaxBw_.end());
            collapsed_ = false;
        }
    }

    if (roundStart && !filledPipe_) {
        if (btlBw_ >= fullBw_ * 1.25) {
            fullBw_ = btlBw_;
            fullBwCount_ = 0;
        } else if (!packet.appLimited && ++fullBwCount_ >= 3) {
            filledPipe_ = true;
            mode_ = Mode::Drain;
            pacingGain_ = 1.0 / kStartupGain;
            cwndGain_ = kStartupGain;
        }
    }
    const double bdp = haveMinRtt_ ? btlBw_ * seconds(minRtt_) : 0.0;
    if (mode_ == Mode::Drain && static_cast<double>(bytesInFlight_) <= bdp) {
        mode_ = Mode::ProbeBw;
        cwndGain_ = 2.0;
        cycleIndex_ = 2;
        pacingGain_ = kProbeGains[cycleIndex_];
        cycleStamp_ = now;
    }
    if (mode_ == Mode::ProbeBw && haveMinRtt_ && now - cycleStamp_ >= minRtt_) {
        cycleIndex_ = (cycleIndex_ + 1) % kProbeGains.size();
        pacingGain_ = kProbeGains[cycleIndex_];
        cycleStamp_ = now;
    }
    updateProbeRtt(now);
}

void Transport::updateProbeRtt(Clock::time_point now) {
    if (!haveMinRtt_) {
        return;
    }
    if (mode_ != Mode::ProbeRtt) {
        if (now - minRttStamp_ > kProbeRttInterval) {
            modeBeforeProbe_ = filledPipe_ ? Mode::ProbeBw : Mode::Startup;
            mode_ = Mode::ProbeRtt;
            pacingGain_ = 1.0;
            probeMinRtt_ = Clock::duration::max();
            probeRttDraining_ = true;
        }
        return;
    }
    const auto packetSize = static_cast<double>(config_.frameBudget + kDataHeaderSize + crypto::kTagSize);
    const double target =
        std::max(0.5 * btlBw_ * seconds(minRtt_), static_cast<double>(kMinWindowPackets) * packetSize);
    if (probeRttDraining_ && static_cast<double>(bytesInFlight_) <= target) {
        probeRttDraining_ = false; // the queue is empty now: measure for a while
        probeRttDone_ = now + std::max(kProbeRttDuration, minRtt_);
    }
    if (!probeRttDraining_ && now >= probeRttDone_) {
        // The minimum RTT measured with no queue, even if it is higher than before (path change).
        if (probeMinRtt_ != Clock::duration::max()) {
            minRtt_ = probeMinRtt_;
        }
        minRttStamp_ = now;
        mode_ = modeBeforeProbe_;
        pacingGain_ = mode_ == Mode::Startup ? kStartupGain : 1.0;
        cwndGain_ = mode_ == Mode::Startup ? kStartupGain : 2.0;
        cycleStamp_ = now;
    }
}

std::size_t Transport::congestionWindow() const noexcept {
    const std::size_t packetSize = config_.frameBudget + kDataHeaderSize + crypto::kTagSize;
    if (collapsed_) {
        return kMinWindowPackets * packetSize;
    }
    if (btlBw_ <= 0.0 || !haveMinRtt_) {
        return kInitialWindowPackets * packetSize;
    }
    const double bdp = btlBw_ * seconds(minRtt_);
    if (mode_ == Mode::ProbeRtt) {
        return std::max(static_cast<std::size_t>(0.5 * bdp), kMinWindowPackets * packetSize);
    }
    auto window = static_cast<std::size_t>(cwndGain_ * bdp) + 3 * packetSize; // room for delayed acks
    if (mode_ == Mode::Startup) {
        window = std::max(window, kInitialWindowPackets * packetSize);
    }
    return std::max(window, kMinWindowPackets * packetSize);
}

double Transport::pacingRate() const noexcept {
    if (btlBw_ > 0.0) {
        return pacingGain_ * btlBw_;
    }
    if (haveRtt_) {
        const double packetSize =
            static_cast<double>(config_.frameBudget + kDataHeaderSize + crypto::kTagSize);
        return pacingGain_ * static_cast<double>(kInitialWindowPackets) * packetSize /
               std::max(seconds(srtt_), 0.001);
    }
    return 0.0; // no estimate yet: the initial window alone limits the first flight
}

void Transport::refillTokens(Clock::time_point now) noexcept {
    const double rate = pacingRate();
    const double packetSize = static_cast<double>(config_.frameBudget + kDataHeaderSize + crypto::kTagSize);
    const double burst = std::max(16.0 * packetSize, rate * 0.025);
    if (rate > 0.0 && now > tokenTime_) {
        tokens_ = std::min(tokens_ + rate * seconds(now - tokenTime_), burst);
    } else if (rate <= 0.0) {
        tokens_ = burst;
    }
    tokenTime_ = std::max(tokenTime_, now);
}

void Transport::recordOutcome(bool lost) noexcept {
    const std::size_t word = outcomeCursor_ / 64;
    const std::uint64_t bit = std::uint64_t{1} << (outcomeCursor_ % 64);
    if (outcomeCount_ == kLossWindow) {
        if ((outcomes_[word] & bit) != 0) {
            --outcomeLost_; // the oldest outcome leaves the window
        }
    } else {
        ++outcomeCount_;
    }
    if (lost) {
        outcomes_[word] |= bit;
        ++outcomeLost_;
    } else {
        outcomes_[word] &= ~bit;
    }
    outcomeCursor_ = (outcomeCursor_ + 1) % kLossWindow;
}

TransportStats Transport::stats() const noexcept {
    TransportStats stats;
    stats.haveRtt = haveRtt_;
    stats.srttMs = haveRtt_ ? millis(srtt_) : 0.0;
    stats.rttVarMs = haveRtt_ ? millis(rttVar_) : 0.0;
    stats.minRttMs = haveMinRtt_ ? millis(minRtt_) : 0.0;
    stats.lossRatio =
        outcomeCount_ == 0 ? 0.0 : static_cast<double>(outcomeLost_) / static_cast<double>(outcomeCount_);
    stats.bandwidthBps = static_cast<std::uint64_t>(btlBw_ * 8.0);
    stats.packetsSent = packetsSent_;
    stats.packetsLost = packetsLost_;
    stats.bytesRetransmitted = bytesRetransmitted_;
    return stats;
}

} // namespace cytransport::udp::detail
