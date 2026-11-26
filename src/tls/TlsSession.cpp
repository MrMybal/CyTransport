#include "TlsSession.hpp"

#include "TlsCore.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

namespace cytransport::tls::detail {

namespace {

constexpr std::size_t kDatagramHeaderSize = 1 + sizeof(std::uint32_t);

} // namespace

TlsSession::TlsSession(const PeerId &localId, const PeerId &remoteId, bool initiator, ConnectionMode mode,
                       std::weak_ptr<TlsCore> core, std::shared_ptr<DispatchQueue> queue,
                       std::shared_ptr<Waker> waker, const TlsOptions &options)
    : localId_(localId), remoteId_(remoteId), initiator_(initiator), mode_(mode), core_(std::move(core)),
      queue_(std::move(queue)), waker_(std::move(waker)), options_(options),
      counters_(std::make_shared<SessionCounters>()), nextStreamId_(initiator ? 1U : 2U) {}

bool TlsSession::isConnected() const noexcept {
    std::lock_guard lock(mutex_);
    return !closed_;
}

bool TlsSession::isClosed() const {
    std::lock_guard lock(mutex_);
    return closed_;
}

LinkMetrics TlsSession::metrics() const {
    LinkMetrics snapshot;
    snapshot.mode = mode_;
    {
        std::lock_guard lock(mutex_);
        snapshot.rttMs = rttMs_;
        snapshot.jitterMs = jitterMs_;
    }
    const std::uint64_t sent = counters_->datagramsSent.load(std::memory_order_relaxed);
    const std::uint64_t lost = counters_->datagramsLost.load(std::memory_order_relaxed);
    snapshot.packetLossRatio = sent == 0 ? 0.0 : static_cast<double>(lost) / static_cast<double>(sent);
    snapshot.bytesSent = counters_->bytesSent.load(std::memory_order_relaxed);
    snapshot.bytesReceived = counters_->bytesReceived.load(std::memory_order_relaxed);
    return snapshot; // no bandwidth estimate: estimatedBandwidthBps stays 0
}

void TlsSession::recordRtt(double sampleMs) {
    std::lock_guard lock(mutex_);
    // RFC 6298 smoothing; jitter is the smoothed mean deviation.
    if (!haveRtt_) {
        rttMs_ = sampleMs;
        jitterMs_ = sampleMs / 2.0;
        haveRtt_ = true;
    } else {
        jitterMs_ = 0.75 * jitterMs_ + 0.25 * std::fabs(rttMs_ - sampleMs);
        rttMs_ = 0.875 * rttMs_ + 0.125 * sampleMs;
    }
}

// ---------------------------------------------------------------------------------------------------
// Streams
// ---------------------------------------------------------------------------------------------------

Result<std::shared_ptr<IStream>> TlsSession::openStream(std::string_view protocolId,
                                                        StreamPriority priority) {
    if (!isValidProtocolId(protocolId)) {
        return TransportError::InvalidArgument;
    }
    std::shared_ptr<TlsStream> stream;
    {
        std::lock_guard lock(mutex_);
        if (closed_) {
            return TransportError::Disconnected;
        }
        if (nextStreamId_ > 0xFFFFFFF0U) {
            return TransportError::InternalError; // stream ids exhausted
        }
        const std::uint32_t id = nextStreamId_;
        nextStreamId_ += 2;
        stream = std::make_shared<TlsStream>(id, protocolId, priority, weak_from_this(), queue_, counters_,
                                             peerStreamWindow_);
        streams_.emplace(id, stream);
        const std::uint8_t prio = static_cast<std::uint8_t>(priority);
        lanes_.append(Lane::Control, FrameType::Open, id, std::span<const std::uint8_t>(&prio, 1),
                      std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(protocolId.data()),
                                                    protocolId.size()));
    }
    waker_->wake();
    return std::shared_ptr<IStream>(std::move(stream));
}

Status TlsSession::enqueueData(std::uint32_t streamId, StreamPriority priority,
                               std::span<const std::uint8_t> data) {
    {
        std::lock_guard lock(mutex_);
        if (closed_) {
            return TransportError::Disconnected;
        }
        const Lane lane = laneFor(priority);
        for (std::size_t offset = 0; offset < data.size(); offset += kMaxDataFramePayload) {
            lanes_.append(lane, FrameType::Data, streamId,
                          data.subspan(offset, std::min(kMaxDataFramePayload, data.size() - offset)));
        }
    }
    waker_->wake();
    return {};
}

void TlsSession::enqueueClose(std::uint32_t streamId, StreamPriority priority) {
    {
        std::lock_guard lock(mutex_);
        if (closed_) {
            return;
        }
        // Same lane as the Data frames: the Close follows the last byte.
        lanes_.append(laneFor(priority), FrameType::Close, streamId, {});
    }
    waker_->wake();
}

void TlsSession::enqueueReset(std::uint32_t streamId, ResetReason reason) {
    {
        std::lock_guard lock(mutex_);
        if (closed_) {
            return;
        }
        const auto code = static_cast<std::uint8_t>(reason);
        lanes_.append(Lane::Control, FrameType::Reset, streamId, std::span<const std::uint8_t>(&code, 1));
    }
    waker_->wake();
}

void TlsSession::enqueueCredit(std::uint32_t streamId, std::size_t bytes) {
    if (bytes == 0) {
        return;
    }
    {
        std::lock_guard lock(mutex_);
        if (closed_) {
            return;
        }
        while (bytes > 0) {
            const std::uint32_t chunk = bytes > 0xFFFFFFFFU ? 0xFFFFFFFFU : static_cast<std::uint32_t>(bytes);
            std::array<std::uint8_t, 4> payload{};
            putU32(payload.data(), chunk);
            lanes_.append(Lane::Control, FrameType::Credit, streamId, payload);
            bytes -= chunk;
        }
    }
    waker_->wake();
}

void TlsSession::forgetStream(std::uint32_t streamId) {
    std::shared_ptr<TlsStream> released; // destroyed after the lock is released
    std::lock_guard lock(mutex_);
    if (const auto it = streams_.find(streamId); it != streams_.end()) {
        released = std::move(it->second);
        streams_.erase(it);
    }
}

std::shared_ptr<TlsStream> TlsSession::findStream(std::uint32_t streamId) const {
    std::lock_guard lock(mutex_);
    const auto it = streams_.find(streamId);
    return it != streams_.end() ? it->second : nullptr;
}

void TlsSession::acceptStream(const std::shared_ptr<TlsStream> &stream) {
    std::shared_ptr<const ProtocolHandler> handler;
    if (isConnected()) {
        if (const std::shared_ptr<TlsCore> core = core_.lock()) {
            handler = core->findProtocolHandler(stream->protocolId());
        }
    }
    if (!handler) {
        stream->reject();
        return;
    }
    (*handler)(shared_from_this(), stream);
}

// ---------------------------------------------------------------------------------------------------
// Frames from the I/O thread
// ---------------------------------------------------------------------------------------------------

void TlsSession::enqueueHello() {
    std::array<std::uint8_t, kHelloPayloadSize> payload{};
    payload[0] = kWireVersion;
    const auto clamp = [](std::size_t value) {
        return value > 0xFFFFFFFFU ? 0xFFFFFFFFU : static_cast<std::uint32_t>(value);
    };
    putU32(payload.data() + 1, clamp(options_.streamReceiveWindow));
    putU32(payload.data() + 5, clamp(std::min<std::size_t>(options_.maxDatagramSize, kMaxFramePayload)));
    std::lock_guard lock(mutex_);
    lanes_.append(Lane::Control, FrameType::Hello, 0, payload);
}

void TlsSession::enqueuePing(std::uint64_t token) {
    std::array<std::uint8_t, 8> payload{};
    putU64(payload.data(), token);
    std::lock_guard lock(mutex_);
    if (!closed_) {
        lanes_.append(Lane::Control, FrameType::Ping, 0, payload);
    }
}

void TlsSession::enqueuePong(std::span<const std::uint8_t> token) {
    std::lock_guard lock(mutex_);
    if (!closed_) {
        lanes_.append(Lane::Control, FrameType::Pong, 0, token);
    }
}

void TlsSession::enqueueGoAway(GoAwayReason reason) {
    const auto code = static_cast<std::uint8_t>(reason);
    std::lock_guard lock(mutex_);
    lanes_.append(Lane::Control, FrameType::GoAway, 0, std::span<const std::uint8_t>(&code, 1));
}

bool TlsSession::takeOutbound(std::vector<std::uint8_t> &out, std::size_t budget) {
    std::lock_guard lock(mutex_);
    lanes_.take(out, budget);
    return !out.empty();
}

bool TlsSession::hasOutbound() const {
    std::lock_guard lock(mutex_);
    return !lanes_.empty();
}

void TlsSession::setPeerParameters(std::size_t streamWindow, std::size_t maxDatagramSize) {
    std::lock_guard lock(mutex_);
    peerStreamWindow_ = std::max<std::size_t>(streamWindow, 1);
    peerMaxDatagram_ = maxDatagramSize;
}

void TlsSession::markExposed() {
    std::lock_guard lock(mutex_);
    exposed_ = true;
}

bool TlsSession::handleFrame(FrameType type, std::uint32_t id, std::span<const std::uint8_t> payload) {
    switch (type) {
    case FrameType::Open: {
        if (payload.size() < 2 || payload[0] > static_cast<std::uint8_t>(StreamPriority::Background)) {
            return false;
        }
        const std::string_view protocolId(reinterpret_cast<const char *>(payload.data() + 1),
                                          payload.size() - 1);
        if (!isValidProtocolId(protocolId) || !isRemoteStreamId(id)) {
            return false;
        }
        std::shared_ptr<TlsStream> stream;
        {
            std::lock_guard lock(mutex_);
            if (id <= lastRemoteStreamId_) {
                return false; // ids are never reused
            }
            lastRemoteStreamId_ = id;
            if (closed_) {
                return true;
            }
            stream = std::make_shared<TlsStream>(id, protocolId, static_cast<StreamPriority>(payload[0]),
                                                 weak_from_this(), queue_, counters_, peerStreamWindow_);
            streams_.emplace(id, stream);
        }
        // Data that follows the Open waits in the stream's inbox until the handler has run.
        queue_->post(Lane::Control, [self = shared_from_this(), stream] { self->acceptStream(stream); });
        return true;
    }
    case FrameType::Data: {
        const std::shared_ptr<TlsStream> stream = findStream(id);
        if (!stream) {
            std::lock_guard lock(mutex_);
            return !(isRemoteStreamId(id) && id > lastRemoteStreamId_); // data before its Open
        }
        return stream->receive(payload);
    }
    case FrameType::Credit: {
        if (payload.size() != 4) {
            return false;
        }
        if (const std::shared_ptr<TlsStream> stream = findStream(id)) {
            stream->addCredit(getU32(payload.data()));
        }
        return true;
    }
    case FrameType::Close:
        if (const std::shared_ptr<TlsStream> stream = findStream(id)) {
            stream->terminate(TransportError::None, false);
        }
        return true;
    case FrameType::Reset: {
        if (payload.size() != 1) {
            return false;
        }
        if (const std::shared_ptr<TlsStream> stream = findStream(id)) {
            const bool unsupported =
                payload[0] == static_cast<std::uint8_t>(ResetReason::ProtocolNotSupported);
            stream->terminate(
                unsupported ? TransportError::ProtocolNotSupported : TransportError::StreamReset, true);
        }
        return true;
    }
    case FrameType::Datagram:
        if (id > 0xFF) {
            return false;
        }
        if (payload.size() <= options_.maxDatagramSize) {
            receiveDatagram(static_cast<std::uint8_t>(id), payload);
        }
        return true;
    default:
        return false;
    }
}

// ---------------------------------------------------------------------------------------------------
// Datagrams
// ---------------------------------------------------------------------------------------------------

std::size_t TlsSession::maxDatagramSize() const noexcept {
    std::lock_guard lock(mutex_);
    return std::min(options_.maxDatagramSize, peerMaxDatagram_);
}

Status TlsSession::sendDatagram(std::uint8_t channelId, std::span<const std::uint8_t> payload) {
    const std::size_t limit = maxDatagramSize();
    if (limit == 0) {
        return TransportError::NotSupported;
    }
    if (payload.size() > limit) {
        return TransportError::MessageTooLarge;
    }
    {
        std::lock_guard lock(mutex_);
        if (closed_) {
            return TransportError::Disconnected;
        }
        counters_->datagramsSent.fetch_add(1, std::memory_order_relaxed);
        if (lanes_.queuedDatagrams() >= options_.datagramQueueCapacity) {
            // Dropped on the way, like a packet on a congested link: the sender is not told.
            counters_->datagramsLost.fetch_add(1, std::memory_order_relaxed);
            return {};
        }
        lanes_.append(Lane::Realtime, FrameType::Datagram, channelId, payload);
    }
    counters_->bytesSent.fetch_add(payload.size(), std::memory_order_relaxed);
    waker_->wake();
    return {};
}

void TlsSession::receiveDatagram(std::uint8_t channelId, std::span<const std::uint8_t> payload) {
    bool post = false;
    {
        std::lock_guard lock(mutex_);
        if (closed_ || datagramsPending_ >= options_.datagramQueueCapacity) {
            return;
        }
        const auto size = static_cast<std::uint32_t>(payload.size());
        const std::size_t offset = datagramInbox_.size();
        datagramInbox_.resize(offset + kDatagramHeaderSize + payload.size());
        datagramInbox_[offset] = channelId;
        std::memcpy(datagramInbox_.data() + offset + 1, &size, sizeof(size));
        if (!payload.empty()) {
            std::memcpy(datagramInbox_.data() + offset + kDatagramHeaderSize, payload.data(), payload.size());
        }
        ++datagramsPending_;
        post = !std::exchange(datagramDrainScheduled_, true);
    }
    counters_->bytesReceived.fetch_add(payload.size(), std::memory_order_relaxed);
    if (post) {
        queue_->post(Lane::Realtime, [self = shared_from_this()] { self->drainDatagrams(); });
    }
}

void TlsSession::drainDatagrams() {
    {
        std::lock_guard lock(mutex_);
        datagramScratch_.swap(datagramInbox_);
        datagramsPending_ = 0;
        datagramDrainScheduled_ = false;
    }
    std::size_t offset = 0;
    while (offset + kDatagramHeaderSize <= datagramScratch_.size()) {
        const std::uint8_t channelId = datagramScratch_[offset];
        std::uint32_t size = 0;
        std::memcpy(&size, datagramScratch_.data() + offset + 1, sizeof(size));
        const std::span<const std::uint8_t> payload(datagramScratch_.data() + offset + kDatagramHeaderSize,
                                                    size);
        offset += kDatagramHeaderSize + size;

        std::shared_ptr<const DatagramHandler> handler;
        {
            std::lock_guard lock(mutex_);
            handler = datagramHandlers_[channelId];
        }
        if (handler) {
            (*handler)(channelId, payload);
        }
    }
    datagramScratch_.clear();
}

void TlsSession::setDatagramHandler(std::uint8_t channelId, DatagramHandler handler) {
    std::shared_ptr<const DatagramHandler> replaced;
    if (handler) {
        replaced = std::make_shared<const DatagramHandler>(std::move(handler));
    }
    std::lock_guard lock(mutex_);
    if (closed_) {
        return;
    }
    datagramHandlers_[channelId].swap(replaced);
}

// ---------------------------------------------------------------------------------------------------
// Closing
// ---------------------------------------------------------------------------------------------------

void TlsSession::close() {
    closeLocal(TransportError::None);
}

bool TlsSession::closeLocal(TransportError reason) {
    std::vector<std::shared_ptr<TlsStream>> streams;
    HandlerTable handlers{};
    bool exposed = false;
    {
        std::lock_guard lock(mutex_);
        if (closed_) {
            return false;
        }
        closed_ = true;
        exposed = exposed_;
        streams.reserve(streams_.size());
        for (auto &entry : streams_) {
            streams.push_back(std::move(entry.second));
        }
        streams_.clear();
        handlers.swap(datagramHandlers_);
        datagramInbox_.clear();
        datagramsPending_ = 0;
        // The close is abrupt: what is still queued is dropped, the peer only gets the GoAway.
        lanes_.clear();
        if (reason == TransportError::None || reason == TransportError::ShuttingDown) {
            const auto code = static_cast<std::uint8_t>(
                reason == TransportError::None ? GoAwayReason::Closed : GoAwayReason::ShuttingDown);
            lanes_.append(Lane::Control, FrameType::GoAway, 0, std::span<const std::uint8_t>(&code, 1));
        }
    }
    for (const std::shared_ptr<TlsStream> &stream : streams) {
        stream->terminate(TransportError::Disconnected, true);
    }
    if (exposed) {
        if (const std::shared_ptr<TlsCore> core = core_.lock()) {
            core->sessionClosed(shared_from_this(), reason);
        }
    }
    waker_->wake(); // the I/O thread sends the GoAway and drops the connection
    return true;
}

} // namespace cytransport::tls::detail
