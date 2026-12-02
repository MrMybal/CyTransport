#include "UdpSession.hpp"
#include "../common/Insight.hpp"

#include "UdpCore.hpp"

#include <algorithm>
#include <cstring>
#include <utility>

namespace cytransport::udp::detail {

namespace {

constexpr std::size_t kDatagramHeaderSize = 1 + 2;

void appendDatagram(std::vector<std::uint8_t> &buffer, std::uint8_t channelId,
                    std::span<const std::uint8_t> payload) {
    const std::size_t offset = buffer.size();
    buffer.resize(offset + kDatagramHeaderSize + payload.size());
    buffer[offset] = channelId;
    putU16(buffer.data() + offset + 1, static_cast<std::uint16_t>(payload.size()));
    if (!payload.empty()) {
        std::memcpy(buffer.data() + offset + kDatagramHeaderSize, payload.data(), payload.size());
    }
}

} // namespace

UdpSession::UdpSession(const SessionParameters &parameters, std::weak_ptr<UdpCore> core,
                       std::shared_ptr<DispatchQueue> queue, std::shared_ptr<Waker> waker)
    : parameters_(parameters), core_(std::move(core)), queue_(std::move(queue)), waker_(std::move(waker)),
      counters_(std::make_shared<SessionCounters>()), nextStreamId_(parameters.initiator ? 1U : 2U) {}

bool UdpSession::isConnected() const noexcept {
    std::lock_guard lock(mutex_);
    return !closed_;
}

bool UdpSession::isClosed() const {
    std::lock_guard lock(mutex_);
    return closed_;
}

TransportError UdpSession::closeReason() const {
    std::lock_guard lock(mutex_);
    return closeReason_;
}

LinkMetrics UdpSession::metrics() const {
    LinkMetrics snapshot;
    snapshot.mode = parameters_.mode;
    TransportStats stats;
    {
        std::lock_guard lock(mutex_);
        stats = stats_;
    }
    snapshot.rttMs = stats.srttMs;
    snapshot.jitterMs = stats.rttVarMs;
    snapshot.estimatedBandwidthBps = stats.bandwidthBps;
    // Packets lost on the network, combined with datagrams dropped before they reached it.
    const std::uint64_t sent = counters_->datagramsSent.load(std::memory_order_relaxed);
    const std::uint64_t dropped = counters_->datagramsLost.load(std::memory_order_relaxed);
    const double queueLoss = sent == 0 ? 0.0 : static_cast<double>(dropped) / static_cast<double>(sent);
    snapshot.packetLossRatio = std::clamp(1.0 - (1.0 - stats.lossRatio) * (1.0 - queueLoss), 0.0, 1.0);
    snapshot.bytesSent = counters_->bytesSent.load(std::memory_order_relaxed);
    snapshot.bytesReceived = counters_->bytesReceived.load(std::memory_order_relaxed);
    return snapshot;
}

void UdpSession::publishMetrics(const TransportStats &stats) {
    std::lock_guard lock(mutex_);
    stats_ = stats;
}

// ---------------------------------------------------------------------------------------------------
// Streams
// ---------------------------------------------------------------------------------------------------

void UdpSession::push(StreamCommand command) {
    commands_.push_back(std::move(command));
}

Result<std::shared_ptr<IStream>> UdpSession::openStream(std::string_view protocolId,
                                                        StreamPriority priority) {
    CYT_INSIGHT_SCOPE("UDP/OpenStream");
    if (!isValidProtocolId(protocolId) ||
        static_cast<std::uint8_t>(priority) > static_cast<std::uint8_t>(StreamPriority::Background)) {
        return TransportError::InvalidArgument;
    }
    std::shared_ptr<UdpStream> stream;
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
        stream = std::make_shared<UdpStream>(id, protocolId, priority, weak_from_this(), queue_, counters_,
                                             parameters_.peerStreamWindow);
        streams_.emplace(id, stream);
        StreamCommand command;
        command.kind = StreamCommand::Kind::Open;
        command.id = id;
        command.code = static_cast<std::uint8_t>(priority);
        command.bytes.assign(protocolId.begin(), protocolId.end());
        push(std::move(command));
    }
    waker_->wake();
    return std::shared_ptr<IStream>(std::move(stream));
}

Status UdpSession::enqueueData(std::uint32_t streamId, StreamPriority /*priority*/,
                               std::span<const std::uint8_t> data) {
    {
        std::lock_guard lock(mutex_);
        if (closed_) {
            return TransportError::Disconnected;
        }
        StreamCommand command;
        command.kind = StreamCommand::Kind::Data;
        command.id = streamId;
        command.bytes.assign(data.begin(), data.end()); // the one copy the contract allows
        push(std::move(command));
    }
    waker_->wake();
    return {};
}

void UdpSession::enqueueClose(std::uint32_t streamId, StreamPriority /*priority*/) {
    {
        std::lock_guard lock(mutex_);
        if (closed_) {
            return;
        }
        StreamCommand command;
        command.kind = StreamCommand::Kind::Close;
        command.id = streamId;
        push(std::move(command));
    }
    waker_->wake();
}

void UdpSession::enqueueReset(std::uint32_t streamId, ResetCode code) {
    {
        std::lock_guard lock(mutex_);
        if (closed_) {
            return;
        }
        StreamCommand command;
        command.kind = StreamCommand::Kind::Reset;
        command.id = streamId;
        command.code = static_cast<std::uint8_t>(code);
        push(std::move(command));
    }
    waker_->wake();
}

void UdpSession::enqueueCredit(std::uint32_t streamId, std::size_t bytes) {
    if (bytes == 0) {
        return;
    }
    {
        std::lock_guard lock(mutex_);
        if (closed_) {
            return;
        }
        // Consecutive credits for one stream merge into one command.
        if (!commands_.empty() && commands_.back().kind == StreamCommand::Kind::Credit &&
            commands_.back().id == streamId) {
            commands_.back().amount += bytes;
        } else {
            StreamCommand command;
            command.kind = StreamCommand::Kind::Credit;
            command.id = streamId;
            command.amount = bytes;
            push(std::move(command));
        }
    }
    waker_->wake();
}

void UdpSession::forgetStream(std::uint32_t streamId) {
    std::shared_ptr<UdpStream> released; // destroyed after the lock is released
    std::lock_guard lock(mutex_);
    if (const auto it = streams_.find(streamId); it != streams_.end()) {
        released = std::move(it->second);
        streams_.erase(it);
    }
}

std::shared_ptr<UdpStream> UdpSession::findStream(std::uint32_t streamId) const {
    std::lock_guard lock(mutex_);
    const auto it = streams_.find(streamId);
    return it != streams_.end() ? it->second : nullptr;
}

void UdpSession::acceptStream(const std::shared_ptr<UdpStream> &stream) {
    std::shared_ptr<const ProtocolHandler> handler;
    if (isConnected()) {
        if (const std::shared_ptr<UdpCore> core = core_.lock()) {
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
// I/O thread
// ---------------------------------------------------------------------------------------------------

void UdpSession::takeCommands(std::vector<StreamCommand> &out) {
    out.clear();
    std::lock_guard lock(mutex_);
    out.swap(commands_);
}

void UdpSession::takeDatagrams(std::vector<std::uint8_t> &out) {
    out.clear();
    std::lock_guard lock(mutex_);
    out.swap(datagramOutbox_);
    datagramsQueued_ = 0;
}

bool UdpSession::hasOutbound() const {
    std::lock_guard lock(mutex_);
    return !commands_.empty() || datagramsQueued_ > 0;
}

void UdpSession::remoteStreamOpened(std::uint32_t streamId, StreamPriority priority,
                                    std::string_view protocolId) {
    std::shared_ptr<UdpStream> stream;
    {
        std::lock_guard lock(mutex_);
        if (closed_) {
            return;
        }
        stream = std::make_shared<UdpStream>(streamId, protocolId, priority, weak_from_this(), queue_,
                                             counters_, parameters_.peerStreamWindow);
        streams_.emplace(streamId, stream);
    }
    // The data that follows waits in the stream's inbox until the handler has run.
    queue_->post(Lane::Control, [self = shared_from_this(), stream] { self->acceptStream(stream); });
}

void UdpSession::remoteStreamData(std::uint32_t streamId, std::span<const std::uint8_t> data) {
    if (const std::shared_ptr<UdpStream> stream = findStream(streamId)) {
        stream->receive(data);
    }
}

void UdpSession::remoteStreamEnded(std::uint32_t streamId, TransportError reason) {
    if (const std::shared_ptr<UdpStream> stream = findStream(streamId)) {
        stream->terminate(reason, reason != TransportError::None);
    }
}

void UdpSession::remoteStreamCredit(std::uint32_t streamId, std::uint64_t bytes) {
    if (const std::shared_ptr<UdpStream> stream = findStream(streamId)) {
        stream->addCredit(bytes);
    }
}

void UdpSession::markExposed() {
    std::lock_guard lock(mutex_);
    exposed_ = true;
}

// ---------------------------------------------------------------------------------------------------
// Datagrams
// ---------------------------------------------------------------------------------------------------

Status UdpSession::sendDatagram(std::uint8_t channelId, std::span<const std::uint8_t> payload) {
    CYT_INSIGHT_SCOPE("UDP/DatagramSend");
    const std::size_t limit = parameters_.maxDatagramSize;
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
        if (datagramsQueued_ >= parameters_.datagramQueueCapacity) {
            // Dropped on the way, like a packet on a congested link: the sender is not told.
            counters_->datagramsLost.fetch_add(1, std::memory_order_relaxed);
            return {};
        }
        appendDatagram(datagramOutbox_, channelId, payload);
        ++datagramsQueued_;
    }
    counters_->bytesSent.fetch_add(payload.size(), std::memory_order_relaxed);
    waker_->wake();
    return {};
}

void UdpSession::receiveDatagram(std::uint8_t channelId, std::span<const std::uint8_t> payload) {
    if (payload.size() > parameters_.maxDatagramSize) {
        return;
    }
    bool post = false;
    {
        std::lock_guard lock(mutex_);
        if (closed_ || datagramsPending_ >= parameters_.datagramQueueCapacity) {
            return;
        }
        appendDatagram(datagramInbox_, channelId, payload);
        ++datagramsPending_;
        post = !std::exchange(datagramDrainScheduled_, true);
    }
    counters_->bytesReceived.fetch_add(payload.size(), std::memory_order_relaxed);
    if (post) {
        queue_->post(Lane::Realtime, [self = shared_from_this()] { self->drainDatagrams(); });
    }
}

void UdpSession::drainDatagrams() {
    {
        std::lock_guard lock(mutex_);
        datagramScratch_.swap(datagramInbox_);
        datagramsPending_ = 0;
        datagramDrainScheduled_ = false;
    }
    std::size_t offset = 0;
    while (offset + kDatagramHeaderSize <= datagramScratch_.size()) {
        const std::uint8_t channelId = datagramScratch_[offset];
        const std::size_t size = getU16(datagramScratch_.data() + offset + 1);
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
    datagramScratch_.clear();
}

void UdpSession::setDatagramHandler(std::uint8_t channelId, DatagramHandler handler) {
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

void UdpSession::close() {
    closeLocal(TransportError::None);
}

bool UdpSession::closeLocal(TransportError reason) {
    std::vector<std::shared_ptr<UdpStream>> streams;
    HandlerTable handlers{};
    bool exposed = false;
    {
        std::lock_guard lock(mutex_);
        if (closed_) {
            return false;
        }
        closed_ = true;
        closeReason_ = reason;
        exposed = exposed_;
        streams.reserve(streams_.size());
        for (auto &entry : streams_) {
            streams.push_back(std::move(entry.second));
        }
        streams_.clear();
        handlers.swap(datagramHandlers_);
        datagramInbox_.clear();
        datagramsPending_ = 0;
        // The close is abrupt: what is still queued is dropped, the peer only gets a Close frame.
        commands_.clear();
        datagramOutbox_.clear();
        datagramsQueued_ = 0;
    }
    for (const std::shared_ptr<UdpStream> &stream : streams) {
        stream->terminate(TransportError::Disconnected, true);
    }
    if (exposed) {
        if (const std::shared_ptr<UdpCore> core = core_.lock()) {
            core->sessionClosed(shared_from_this(), reason);
        }
    }
    waker_->wake(); // the I/O thread sends the Close frame and drops the connection
    return true;
}

} // namespace cytransport::udp::detail
