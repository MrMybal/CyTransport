#include "UdpStream.hpp"
#include "../common/Insight.hpp"

#include "UdpSession.hpp"

#include <utility>

namespace cytransport::udp::detail {

UdpStream::UdpStream(std::uint32_t id, std::string_view protocolId, StreamPriority priority,
                     std::weak_ptr<UdpSession> session, std::shared_ptr<DispatchQueue> queue,
                     std::shared_ptr<SessionCounters> counters, std::size_t sendWindow)
    : id_(id), protocolId_(protocolId), priority_(priority), session_(std::move(session)),
      queue_(std::move(queue)), counters_(std::move(counters)), sendWindow_(sendWindow) {}

std::shared_ptr<IPeerSession> UdpStream::session() const {
    return session_.lock();
}

bool UdpStream::isOpen() const noexcept {
    std::lock_guard lock(mutex_);
    return !terminal_;
}

// ---------------------------------------------------------------------------------------------------
// Sending
// ---------------------------------------------------------------------------------------------------

Status UdpStream::send(std::span<const std::uint8_t> data) {
    CYT_INSIGHT_SCOPE("UDP/StreamSend");
    std::lock_guard lock(mutex_);
    if (terminal_) {
        return terminalReason_ == TransportError::Disconnected ? TransportError::Disconnected
                                                               : TransportError::StreamClosed;
    }
    if (data.empty()) {
        return {};
    }
    if (inFlight_ >= sendWindow_) {
        writerBlocked_ = true; // the next credit wakes the writer
        return TransportError::BufferFull;
    }
    const std::shared_ptr<UdpSession> session = session_.lock();
    if (!session) {
        return TransportError::Disconnected;
    }
    // Under the stream lock: a concurrent close() cannot queue its Close frame before these bytes.
    if (Status queued = session->enqueueData(id_, priority_, data); !queued) {
        return queued;
    }
    inFlight_ += data.size();
    counters_->bytesSent.fetch_add(data.size(), std::memory_order_relaxed);
    return {};
}

void UdpStream::addCredit(std::uint64_t bytes) {
    bool wake = false;
    {
        std::lock_guard lock(mutex_);
        inFlight_ -= bytes < inFlight_ ? static_cast<std::size_t>(bytes) : inFlight_;
        if (writerBlocked_ && inFlight_ < sendWindow_ && !terminal_) {
            writerBlocked_ = false;
            wake = true;
        }
    }
    if (wake) {
        queue_->post(laneFor(priority_), [self = shared_from_this()] { self->fireWritable(); });
    }
}

void UdpStream::fireWritable() {
    std::shared_ptr<const StreamCallbacks> callbacks;
    {
        std::lock_guard lock(mutex_);
        if (terminal_) {
            return; // onClosed supersedes onWritable
        }
        callbacks = callbacks_;
    }
    if (callbacks && callbacks->onWritable) {
        callbacks->onWritable();
    }
}

// ---------------------------------------------------------------------------------------------------
// Receiving
// ---------------------------------------------------------------------------------------------------

void UdpStream::receive(std::span<const std::uint8_t> data) {
    bool post = false;
    {
        std::lock_guard lock(mutex_);
        if (terminal_) {
            return; // closed locally: the peer has not seen our close or reset yet
        }
        inbox_.insert(inbox_.end(), data.begin(), data.end());
        post = armDrainLocked();
    }
    counters_->bytesReceived.fetch_add(data.size(), std::memory_order_relaxed);
    if (post) {
        postDrain();
    }
}

void UdpStream::setCallbacks(StreamCallbacks callbacks) {
    // `previous` ends up holding whichever handlers are discarded, destroyed after the lock.
    auto previous = std::make_shared<const StreamCallbacks>(std::move(callbacks));
    bool post = false;
    {
        std::lock_guard lock(mutex_);
        if (closedDelivered_) {
            return;
        }
        callbacks_.swap(previous);
        post = armDrainLocked();
    }
    if (post) {
        postDrain();
    }
}

void UdpStream::setReadEnabled(bool enabled) {
    bool post = false;
    {
        std::lock_guard lock(mutex_);
        readEnabled_ = enabled;
        post = armDrainLocked();
    }
    if (post) {
        postDrain();
    }
}

bool UdpStream::hasDeliverableLocked() const noexcept {
    if (closedDelivered_ || !callbacks_) {
        return false;
    }
    if (terminal_ && forceTerminal_) {
        return true;
    }
    if (!readEnabled_) {
        return false;
    }
    return !inbox_.empty() || terminal_;
}

bool UdpStream::armDrainLocked() noexcept {
    if (drainScheduled_ || !hasDeliverableLocked()) {
        return false;
    }
    drainScheduled_ = true;
    return true;
}

void UdpStream::postDrain() {
    queue_->post(laneFor(priority_), [self = shared_from_this()] { self->drain(); });
}

void UdpStream::drain() {
    CYT_INSIGHT_SCOPE("UDP/StreamDeliver");
    std::shared_ptr<const StreamCallbacks> callbacks;
    bool deliverClosed = false;
    bool returnCredit = false;
    TransportError reason = TransportError::None;
    {
        std::lock_guard lock(mutex_);
        if (!hasDeliverableLocked()) {
            drainScheduled_ = false;
            return;
        }
        callbacks = callbacks_;
        deliverClosed = (terminal_ && forceTerminal_) || inbox_.empty();
        if (deliverClosed) {
            closedDelivered_ = true;
            drainScheduled_ = false;
            reason = terminalReason_;
            callbacks_.reset();
            inbox_.clear();
        } else {
            scratch_.swap(inbox_);
            returnCredit = !terminal_; // after the peer's Close nothing more will be sent
        }
    }

    const std::shared_ptr<UdpSession> session = session_.lock();
    if (deliverClosed) {
        if (callbacks->onClosed) {
            callbacks->onClosed(reason);
        }
        callbacks.reset();
        if (session) {
            session->forgetStream(id_);
        }
        return;
    }

    // The inbox is free again: give the peer its window back before the application reads.
    if (returnCredit && session) {
        session->enqueueCredit(id_, scratch_.size());
    }
    if (callbacks->onData) {
        callbacks->onData(std::span<const std::uint8_t>(scratch_));
    }
    scratch_.clear(); // keeps its capacity
    callbacks.reset();

    {
        std::lock_guard lock(mutex_);
        if (!hasDeliverableLocked()) {
            drainScheduled_ = false;
            return;
        }
    }
    postDrain();
}

// ---------------------------------------------------------------------------------------------------
// Closing
// ---------------------------------------------------------------------------------------------------

void UdpStream::close() {
    closeLocal(TransportError::None, false);
}

void UdpStream::abort() {
    closeLocal(TransportError::StreamReset, true);
}

void UdpStream::closeLocal(TransportError reason, bool abortive) {
    bool notifyPeer = false;
    bool post = false;
    bool forget = false;
    {
        std::lock_guard lock(mutex_);
        if (closedDelivered_ || localClosed_) {
            return;
        }
        localClosed_ = true;
        if (!terminal_) {
            terminal_ = true;
            terminalReason_ = reason;
            notifyPeer = true;
        }
        forceTerminal_ = true;
        inbox_.clear();
        if (callbacks_) {
            post = armDrainLocked();
        } else {
            closedDelivered_ = true;
            forget = true;
        }
    }
    const std::shared_ptr<UdpSession> session = session_.lock();
    if (notifyPeer && session) {
        if (abortive) {
            session->enqueueReset(id_, ResetCode::Aborted);
        } else {
            session->enqueueClose(id_, priority_);
        }
    }
    if (post) {
        postDrain();
    }
    if (forget && session) {
        session->forgetStream(id_);
    }
}

void UdpStream::terminate(TransportError reason, bool force) {
    bool post = false;
    {
        std::lock_guard lock(mutex_);
        if (terminal_) {
            return;
        }
        terminal_ = true;
        terminalReason_ = reason;
        if (force) {
            forceTerminal_ = true;
            inbox_.clear();
        }
        post = armDrainLocked();
    }
    if (post) {
        postDrain();
    }
}

void UdpStream::reject() {
    {
        std::lock_guard lock(mutex_);
        if (!terminal_) {
            terminal_ = true;
            terminalReason_ = TransportError::ProtocolNotSupported;
        }
        localClosed_ = true;
        closedDelivered_ = true;
        inbox_.clear();
    }
    if (const std::shared_ptr<UdpSession> session = session_.lock()) {
        session->enqueueReset(id_, ResetCode::ProtocolNotSupported);
        session->forgetStream(id_);
    }
}

} // namespace cytransport::udp::detail
