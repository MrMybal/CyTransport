#include "TlsStream.hpp"
#include "../common/Insight.hpp"

#include "TlsSession.hpp"

#include <utility>

namespace cytransport::tls::detail {

namespace {

/// A peer may overshoot its window by one send (sends are all-or-nothing). Beyond this margin it
/// is ignoring the credits and the stream is reset.
constexpr std::size_t kMaxInboxOvershoot = 64 * 1024 * 1024;

} // namespace

TlsStream::TlsStream(std::uint32_t id, std::string_view protocolId, StreamPriority priority,
                     std::weak_ptr<TlsSession> session, std::shared_ptr<DispatchQueue> queue,
                     std::shared_ptr<SessionCounters> counters, std::size_t sendWindow)
    : id_(id), protocolId_(protocolId), priority_(priority), session_(std::move(session)),
      queue_(std::move(queue)), counters_(std::move(counters)), sendWindow_(sendWindow) {}

std::shared_ptr<IPeerSession> TlsStream::session() const {
    return session_.lock();
}

bool TlsStream::isOpen() const noexcept {
    std::lock_guard lock(mutex_);
    return !terminal_;
}

// ---------------------------------------------------------------------------------------------------
// Sending
// ---------------------------------------------------------------------------------------------------

Status TlsStream::send(std::span<const std::uint8_t> data) {
    CYT_INSIGHT_SCOPE("TLS/StreamSend");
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
    const std::shared_ptr<TlsSession> session = session_.lock();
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

void TlsStream::addCredit(std::uint32_t bytes) {
    bool wake = false;
    {
        std::lock_guard lock(mutex_);
        inFlight_ -= bytes < inFlight_ ? bytes : inFlight_;
        if (writerBlocked_ && inFlight_ < sendWindow_ && !terminal_) {
            writerBlocked_ = false;
            wake = true;
        }
    }
    if (wake) {
        queue_->post(laneFor(priority_), [self = shared_from_this()] { self->fireWritable(); });
    }
}

void TlsStream::fireWritable() {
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

bool TlsStream::receive(std::span<const std::uint8_t> data) {
    bool post = false;
    {
        std::lock_guard lock(mutex_);
        if (terminal_) {
            return true; // closed locally: the peer has not seen our Close or Reset yet
        }
        if (inbox_.size() > sendWindow_ + kMaxInboxOvershoot) {
            return false;
        }
        inbox_.insert(inbox_.end(), data.begin(), data.end());
        post = armDrainLocked();
    }
    counters_->bytesReceived.fetch_add(data.size(), std::memory_order_relaxed);
    if (post) {
        postDrain();
    }
    return true;
}

void TlsStream::setCallbacks(StreamCallbacks callbacks) {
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

void TlsStream::setReadEnabled(bool enabled) {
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

bool TlsStream::hasDeliverableLocked() const noexcept {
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

bool TlsStream::armDrainLocked() noexcept {
    if (drainScheduled_ || !hasDeliverableLocked()) {
        return false;
    }
    drainScheduled_ = true;
    return true;
}

void TlsStream::postDrain() {
    queue_->post(laneFor(priority_), [self = shared_from_this()] { self->drain(); });
}

void TlsStream::drain() {
    CYT_INSIGHT_SCOPE("TLS/StreamDeliver");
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

    const std::shared_ptr<TlsSession> session = session_.lock();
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

void TlsStream::close() {
    closeLocal(TransportError::None, false);
}

void TlsStream::abort() {
    closeLocal(TransportError::StreamReset, true);
}

void TlsStream::closeLocal(TransportError reason, bool abortive) {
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
    const std::shared_ptr<TlsSession> session = session_.lock();
    if (notifyPeer && session) {
        if (abortive) {
            session->enqueueReset(id_, ResetReason::Aborted);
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

void TlsStream::terminate(TransportError reason, bool force) {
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

void TlsStream::reject() {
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
    if (const std::shared_ptr<TlsSession> session = session_.lock()) {
        session->enqueueReset(id_, ResetReason::ProtocolNotSupported);
        session->forgetStream(id_);
    }
}

} // namespace cytransport::tls::detail
