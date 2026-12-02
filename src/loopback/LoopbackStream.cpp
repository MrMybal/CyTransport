#include "LoopbackStream.hpp"
#include "../common/Insight.hpp"

#include "LoopbackSession.hpp"

#include <algorithm>
#include <chrono>
#include <utility>

namespace cytransport::loopback::detail {

LoopbackStream::LoopbackStream(std::string_view protocolId, StreamPriority priority,
                               std::weak_ptr<LoopbackSession> session, std::shared_ptr<DispatchQueue> queue,
                               std::shared_ptr<LinkCounters> counters, std::size_t receiveWindow,
                               SimLink link)
    : protocolId_(protocolId), priority_(priority), session_(std::move(session)), queue_(std::move(queue)),
      counters_(std::move(counters)), receiveWindow_(receiveWindow), link_(std::move(link)) {}

void LoopbackStream::link(const std::shared_ptr<LoopbackStream> &a,
                          const std::shared_ptr<LoopbackStream> &b) noexcept {
    a->peer_ = b;
    b->peer_ = a;
}

std::shared_ptr<IPeerSession> LoopbackStream::session() const {
    return session_.lock();
}

bool LoopbackStream::isOpen() const noexcept {
    std::lock_guard lock(mutex_);
    return !terminal_;
}

// ---------------------------------------------------------------------------------------------------
// Sending
// ---------------------------------------------------------------------------------------------------

Status LoopbackStream::send(std::span<const std::uint8_t> data) {
    CYT_INSIGHT_SCOPE("Loopback/StreamSend");
    bool simulate = false;
    DelayLine::Clock::time_point arrival{};
    {
        std::lock_guard lock(mutex_);
        if (terminal_) {
            return terminalReason_ == TransportError::Disconnected ? TransportError::Disconnected
                                                                   : TransportError::StreamClosed;
        }
        if (data.empty()) {
            return {};
        }
        // Once traffic went through the simulator, later traffic follows it there to stay in order.
        simulate = link_.simulator->active() || pipelineBusyLocked();
        if (simulate) {
            arrival = nextArrivalLocked(data.size()); // booked under the lock: sends keep their order
            ++pendingDeliveries_;
        }
    }
    const std::shared_ptr<LoopbackStream> peer = peer_.lock();
    if (!peer) {
        if (simulate) {
            deliveryDone();
        }
        return TransportError::StreamClosed;
    }
    if (simulate) {
        if (Status reserved = peer->reserve(data.size()); !reserved) {
            deliveryDone();
            return reserved;
        }
        counters_->bytesSent.fetch_add(data.size(), std::memory_order_relaxed);
        std::vector<std::uint8_t> bytes(data.begin(), data.end());
        // The delivery is counted until it has run: until then, later traffic takes the delay line
        // too, even if the simulator was turned off meanwhile.
        const bool scheduled = link_.delay->schedule(
            arrival, [weak = std::weak_ptr<LoopbackStream>(peer), self = weak_from_this(), bytes]() {
                if (const std::shared_ptr<LoopbackStream> target = weak.lock()) {
                    target->deliverReserved(bytes);
                }
                if (const std::shared_ptr<LoopbackStream> sender = self.lock()) {
                    sender->deliveryDone();
                }
            });
        if (!scheduled) {
            peer->deliverReserved(data); // the backend is shutting down: no delay any more
            deliveryDone();
        }
        return {};
    }
    const Status status = peer->receive(data);
    if (status) {
        counters_->bytesSent.fetch_add(data.size(), std::memory_order_relaxed);
    }
    return status;
}

void LoopbackStream::deliveryDone() {
    std::lock_guard lock(mutex_);
    --pendingDeliveries_;
}

DelayLine::Clock::time_point LoopbackStream::nextArrivalLocked(std::size_t size) {
    // Strictly after the previous arrival: the delay line orders by time, whatever the insertion order.
    lastArrival_ = link_.simulator->planReliable(size, DelayLine::Clock::now(),
                                                 lastArrival_ + std::chrono::nanoseconds{1});
    return lastArrival_;
}

Status LoopbackStream::reserve(std::size_t size) {
    std::lock_guard lock(mutex_);
    if (terminal_) {
        return TransportError::StreamClosed;
    }
    if (inbox_.size() + reserved_ >= receiveWindow_) {
        writerBlocked_ = true;
        return TransportError::BufferFull;
    }
    reserved_ += size;
    return {};
}

void LoopbackStream::deliverReserved(std::span<const std::uint8_t> data) {
    bool post = false;
    bool accepted = false;
    {
        std::lock_guard lock(mutex_);
        reserved_ -= std::min(reserved_, data.size());
        if (!terminal_) {
            inbox_.insert(inbox_.end(), data.begin(), data.end());
            post = armDrainLocked();
            accepted = true;
        }
    }
    if (accepted) {
        counters_->bytesReceived.fetch_add(data.size(), std::memory_order_relaxed);
    }
    if (post) {
        postDrain();
    }
}

Status LoopbackStream::receive(std::span<const std::uint8_t> data) {
    bool post = false;
    {
        std::lock_guard lock(mutex_);
        if (terminal_) {
            return TransportError::StreamClosed;
        }
        if (inbox_.size() + reserved_ >= receiveWindow_) {
            writerBlocked_ = true; // remembered so that the next drain wakes the writer
            return TransportError::BufferFull;
        }
        inbox_.insert(inbox_.end(), data.begin(), data.end());
        post = armDrainLocked();
    }
    counters_->bytesReceived.fetch_add(data.size(), std::memory_order_relaxed);
    if (post) {
        postDrain();
    }
    return {};
}

void LoopbackStream::postWritable() {
    queue_->post(laneFor(priority_), [self = shared_from_this()] { self->fireWritable(); });
}

void LoopbackStream::fireWritable() {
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

void LoopbackStream::setCallbacks(StreamCallbacks callbacks) {
    // `previous` ends up holding whichever handlers are discarded, so that their destructors, which
    // are user code, run after the lock is released.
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

void LoopbackStream::setReadEnabled(bool enabled) {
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

bool LoopbackStream::hasDeliverableLocked() const noexcept {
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

bool LoopbackStream::armDrainLocked() noexcept {
    if (drainScheduled_ || !hasDeliverableLocked()) {
        return false;
    }
    drainScheduled_ = true;
    return true;
}

void LoopbackStream::postDrain() {
    queue_->post(laneFor(priority_), [self = shared_from_this()] { self->drain(); });
}

void LoopbackStream::drain() {
    CYT_INSIGHT_SCOPE("Loopback/StreamDeliver");
    std::shared_ptr<const StreamCallbacks> callbacks;
    bool deliverClosed = false;
    bool wakeWriter = false;
    TransportError reason = TransportError::None;
    {
        std::lock_guard lock(mutex_);
        if (!hasDeliverableLocked()) {
            drainScheduled_ = false;
            return;
        }
        callbacks = callbacks_;
        // A forced end preempts buffered data; a graceful one is reported once the inbox is empty.
        deliverClosed = (terminal_ && forceTerminal_) || inbox_.empty();
        if (deliverClosed) {
            closedDelivered_ = true;
            drainScheduled_ = false;
            reason = terminalReason_;
            callbacks_.reset(); // `callbacks` still holds them: destroyed below, outside the lock
            inbox_.clear();
        } else {
            scratch_.swap(inbox_); // scratch_ is empty here, so the inbox is now free again
            wakeWriter = std::exchange(writerBlocked_, false);
        }
    }

    if (deliverClosed) {
        if (callbacks->onClosed) {
            callbacks->onClosed(reason);
        }
        callbacks.reset();
        if (const std::shared_ptr<LoopbackSession> session = session_.lock()) {
            session->forgetStream(*this);
        }
        return;
    }

    if (wakeWriter) {
        if (const std::shared_ptr<LoopbackStream> peer = peer_.lock()) {
            peer->postWritable();
        }
    }
    if (callbacks->onData) {
        callbacks->onData(std::span<const std::uint8_t>(scratch_));
    }
    scratch_.clear(); // keeps its capacity: steady-state delivery does not allocate
    callbacks.reset();

    // One batch per task, so that other streams and lanes get their turn.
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

void LoopbackStream::close() {
    closeLocal(TransportError::None, false);
}

void LoopbackStream::abort() {
    closeLocal(TransportError::StreamReset, true);
}

void LoopbackStream::closeLocal(TransportError reason, bool abortive) {
    bool notifyPeer = false;
    bool post = false;
    bool forget = false;
    bool simulate = false;
    DelayLine::Clock::time_point arrival{};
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
            // The end of the stream travels behind its data.
            simulate = link_.simulator->active() || pipelineBusyLocked();
            if (simulate) {
                arrival = nextArrivalLocked(0);
                ++pendingDeliveries_;
            }
        }
        // The local side is done with the stream: drop what it has not read and report the end now.
        forceTerminal_ = true;
        inbox_.clear();
        if (callbacks_) {
            post = armDrainLocked();
        } else {
            closedDelivered_ = true; // nobody to notify: the stream is finished
            forget = true;
        }
    }
    if (notifyPeer) {
        const std::shared_ptr<LoopbackStream> peer = peer_.lock();
        const bool scheduled = peer && simulate &&
                               link_.delay->schedule(arrival, [weak = std::weak_ptr<LoopbackStream>(peer),
                                                               self = weak_from_this(), reason, abortive] {
                                   if (const std::shared_ptr<LoopbackStream> target = weak.lock()) {
                                       target->terminate(reason, abortive);
                                   }
                                   if (const std::shared_ptr<LoopbackStream> sender = self.lock()) {
                                       sender->deliveryDone();
                                   }
                               });
        if (!scheduled) {
            if (peer) {
                peer->terminate(reason, abortive);
            }
            if (simulate) {
                deliveryDone();
            }
        }
    }
    if (post) {
        postDrain();
    }
    if (forget) {
        if (const std::shared_ptr<LoopbackSession> session = session_.lock()) {
            session->forgetStream(*this);
        }
    }
}

void LoopbackStream::terminate(TransportError reason, bool force) {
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

void LoopbackStream::reject() {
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
    if (const std::shared_ptr<LoopbackStream> peer = peer_.lock()) {
        peer->terminate(TransportError::ProtocolNotSupported, true);
    }
    if (const std::shared_ptr<LoopbackSession> session = session_.lock()) {
        session->forgetStream(*this);
    }
}

} // namespace cytransport::loopback::detail
