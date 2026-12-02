#include "LoopbackSession.hpp"
#include "../common/Insight.hpp"

#include "BackendCore.hpp"

#include <cstring>
#include <utility>

namespace cytransport::loopback::detail {

namespace {

constexpr std::size_t kDatagramHeaderSize = 1 + sizeof(std::uint32_t);

} // namespace

LoopbackSession::LoopbackSession(const PeerId &localId, const PeerId &remoteId,
                                 std::weak_ptr<BackendCore> backend, std::shared_ptr<DispatchQueue> queue,
                                 const LoopbackOptions &options, SimLink link)
    : localId_(localId), remoteId_(remoteId), backend_(std::move(backend)), queue_(std::move(queue)),
      options_(options), counters_(std::make_shared<LinkCounters>()), link_(std::move(link)) {}

void LoopbackSession::link(const std::shared_ptr<LoopbackSession> &a,
                           const std::shared_ptr<LoopbackSession> &b) noexcept {
    a->peer_ = b;
    b->peer_ = a;
}

bool LoopbackSession::isConnected() const noexcept {
    std::lock_guard lock(mutex_);
    return !closed_;
}

LinkMetrics LoopbackSession::metrics() const {
    LinkMetrics snapshot;
    snapshot.mode = ConnectionMode::Loopback;
    // An in-memory link has no measurable delay and no bandwidth estimate: both stay at 0.
    const std::uint64_t sent = counters_->datagramsSent.load(std::memory_order_relaxed);
    const std::uint64_t lost = counters_->datagramsLost.load(std::memory_order_relaxed);
    snapshot.packetLossRatio = sent == 0 ? 0.0 : static_cast<double>(lost) / static_cast<double>(sent);
    snapshot.bytesSent = counters_->bytesSent.load(std::memory_order_relaxed);
    snapshot.bytesReceived = counters_->bytesReceived.load(std::memory_order_relaxed);
    return snapshot;
}

// ---------------------------------------------------------------------------------------------------
// Streams
// ---------------------------------------------------------------------------------------------------

Result<std::shared_ptr<IStream>> LoopbackSession::openStream(std::string_view protocolId,
                                                             StreamPriority priority) {
    CYT_INSIGHT_SCOPE("Loopback/OpenStream");
    if (!isValidProtocolId(protocolId)) {
        return TransportError::InvalidArgument;
    }
    const std::shared_ptr<LoopbackSession> peer = peer_.lock();
    if (!peer) {
        return TransportError::Disconnected;
    }

    // Both endpoints exist and are linked before either becomes visible to another thread.
    auto local = std::make_shared<LoopbackStream>(protocolId, priority, weak_from_this(), queue_, counters_,
                                                  options_.streamReceiveWindow, link_);
    auto remote = std::make_shared<LoopbackStream>(protocolId, priority, peer, peer->queue_, peer->counters_,
                                                   peer->options_.streamReceiveWindow, peer->link_);
    LoopbackStream::link(local, remote);

    if (!adoptStream(local)) {
        return TransportError::Disconnected;
    }
    if (!peer->adoptStream(remote)) {
        forgetStream(*local);
        return TransportError::Disconnected;
    }

    // Data sent before the peer's handler has run waits in the remote inbox.
    peer->queue_->post(Lane::Control, [peer, remote] { peer->acceptStream(remote); });
    return std::shared_ptr<IStream>(std::move(local));
}

bool LoopbackSession::adoptStream(const std::shared_ptr<LoopbackStream> &stream) {
    std::lock_guard lock(mutex_);
    if (closed_) {
        return false;
    }
    streams_.emplace(stream.get(), stream);
    return true;
}

void LoopbackSession::forgetStream(const LoopbackStream &stream) {
    std::shared_ptr<LoopbackStream> released; // destroyed after the lock is released
    std::lock_guard lock(mutex_);
    if (const auto it = streams_.find(&stream); it != streams_.end()) {
        released = std::move(it->second);
        streams_.erase(it);
    }
}

void LoopbackSession::acceptStream(const std::shared_ptr<LoopbackStream> &stream) {
    std::shared_ptr<const ProtocolHandler> handler;
    if (isConnected()) {
        if (const std::shared_ptr<BackendCore> backend = backend_.lock()) {
            handler = backend->findProtocolHandler(stream->protocolId());
        }
    }
    if (!handler) {
        stream->reject();
        return;
    }
    (*handler)(shared_from_this(), stream);
}

// ---------------------------------------------------------------------------------------------------
// Datagrams
// ---------------------------------------------------------------------------------------------------

Status LoopbackSession::sendDatagram(std::uint8_t channelId, std::span<const std::uint8_t> payload) {
    CYT_INSIGHT_SCOPE("Loopback/DatagramSend");
    if (options_.maxDatagramSize == 0) {
        return TransportError::NotSupported;
    }
    if (payload.size() > options_.maxDatagramSize) {
        return TransportError::MessageTooLarge;
    }
    const std::shared_ptr<LoopbackSession> peer = peer_.lock();
    if (!peer || !isConnected()) {
        return TransportError::Disconnected;
    }
    counters_->datagramsSent.fetch_add(1, std::memory_order_relaxed);
    if (link_.simulator->active()) {
        sendSimulatedDatagram(peer, channelId, payload);
        return {};
    }
    if (peer->enqueueDatagram(channelId, payload)) {
        counters_->bytesSent.fetch_add(payload.size(), std::memory_order_relaxed);
    } else {
        // Dropped on the way, like a packet on a congested link: the sender is not told.
        counters_->datagramsLost.fetch_add(1, std::memory_order_relaxed);
    }
    return {};
}

void LoopbackSession::sendSimulatedDatagram(const std::shared_ptr<LoopbackSession> &peer,
                                            std::uint8_t channelId, std::span<const std::uint8_t> payload) {
    const NetworkSimulator::Plan plan =
        link_.simulator->planDatagram(payload.size() + kDatagramHeaderSize, NetworkSimulator::Clock::now());
    if (plan.copies == 0) {
        counters_->datagramsLost.fetch_add(1, std::memory_order_relaxed); // lost on the simulated link
        return;
    }
    const auto bytes = std::make_shared<const std::vector<std::uint8_t>>(payload.begin(), payload.end());
    for (std::size_t copy = 0; copy < plan.copies; ++copy) {
        const bool counted = copy == 0; // a duplicate is not a datagram the sender sent
        auto deliver = [weak = std::weak_ptr<LoopbackSession>(peer), counters = counters_, bytes, channelId,
                        counted] {
            const std::shared_ptr<LoopbackSession> target = weak.lock();
            if (target && target->enqueueDatagram(channelId, *bytes)) {
                if (counted) {
                    counters->bytesSent.fetch_add(bytes->size(), std::memory_order_relaxed);
                }
            } else if (counted) {
                counters->datagramsLost.fetch_add(1, std::memory_order_relaxed);
            }
        };
        if (!link_.delay->schedule(plan.at[copy], deliver)) {
            deliver(); // the backend is shutting down: no delay any more
        }
    }
}

bool LoopbackSession::enqueueDatagram(std::uint8_t channelId, std::span<const std::uint8_t> payload) {
    bool post = false;
    {
        std::lock_guard lock(mutex_);
        if (closed_ || datagramsPending_ >= options_.datagramQueueCapacity) {
            return false;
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
    return true;
}

void LoopbackSession::drainDatagrams() {
    {
        std::lock_guard lock(mutex_);
        datagramScratch_.swap(datagramInbox_); // the scratch buffer is empty here
        datagramsPending_ = 0;
        datagramDrainScheduled_ = false; // datagrams queued from now on schedule a new drain
    }

    std::size_t offset = 0;
    while (offset + kDatagramHeaderSize <= datagramScratch_.size()) {
        const std::uint8_t channelId = datagramScratch_[offset];
        std::uint32_t size = 0;
        std::memcpy(&size, datagramScratch_.data() + offset + 1, sizeof(size));
        const std::span<const std::uint8_t> payload(datagramScratch_.data() + offset + kDatagramHeaderSize,
                                                    size);
        offset += kDatagramHeaderSize + size;

        // Looked up per datagram: a handler may be replaced, or the session closed, mid-batch.
        std::shared_ptr<const DatagramHandler> handler;
        {
            std::lock_guard lock(mutex_);
            handler = datagramHandlers_[channelId];
        }
        if (handler) {
            (*handler)(channelId, payload);
        }
    }
    datagramScratch_.clear(); // keeps its capacity
}

void LoopbackSession::setDatagramHandler(std::uint8_t channelId, DatagramHandler handler) {
    // `replaced` ends up holding the discarded handler, destroyed after the lock is released.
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

void LoopbackSession::closeBoth(TransportError localReason) {
    if (!closeLocal(localReason)) {
        return;
    }
    if (const std::shared_ptr<LoopbackSession> peer = peer_.lock()) {
        peer->closeLocal(TransportError::Disconnected);
    }
}

bool LoopbackSession::closeLocal(TransportError reason) {
    std::vector<std::shared_ptr<LoopbackStream>> streams;
    HandlerTable handlers{}; // receives the user handlers, destroyed after the lock is released
    {
        std::lock_guard lock(mutex_);
        if (closed_) {
            return false;
        }
        closed_ = true;
        streams.reserve(streams_.size());
        for (auto &entry : streams_) {
            streams.push_back(std::move(entry.second));
        }
        streams_.clear();
        handlers.swap(datagramHandlers_);
        datagramInbox_.clear();
        datagramsPending_ = 0;
    }
    for (const std::shared_ptr<LoopbackStream> &stream : streams) {
        stream->terminate(TransportError::Disconnected, true);
    }
    if (const std::shared_ptr<BackendCore> backend = backend_.lock()) {
        backend->sessionClosed(shared_from_this(), reason);
    }
    return true;
}

} // namespace cytransport::loopback::detail
