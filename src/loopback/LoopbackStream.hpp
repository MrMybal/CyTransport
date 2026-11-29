#pragma once

#include "DispatchQueue.hpp"

#include <CyTransport/IStream.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace cytransport::loopback::detail {

class LoopbackSession;

/// Traffic counters of one session endpoint, shared with its streams.
struct LinkCounters {
    std::atomic<std::uint64_t> bytesSent{0};
    std::atomic<std::uint64_t> bytesReceived{0};
    std::atomic<std::uint64_t> datagramsSent{0};
    std::atomic<std::uint64_t> datagramsLost{0};
};

/// The simulated network a backend sends through (NetworkSimConfig), shared by its sessions and
/// streams. The delay line runs the delayed deliveries.
struct SimLink {
    std::shared_ptr<NetworkSimulator> simulator;
    std::shared_ptr<DelayLine> delay;
};

/// One endpoint of an in-memory stream. Two endpoints are linked to each other; sending on one
/// appends to the inbox of the other.
///
/// Locking: `mutex_` guards the mutable state of this endpoint only. It is a leaf lock: no other
/// mutex is taken and no user code runs while it is held, and the two endpoints of a stream are
/// never locked together. That rules out lock-order inversions between peers.
class LoopbackStream final : public IStream, public std::enable_shared_from_this<LoopbackStream> {
public:
    LoopbackStream(std::string_view protocolId, StreamPriority priority,
                   std::weak_ptr<LoopbackSession> session, std::shared_ptr<DispatchQueue> queue,
                   std::shared_ptr<LinkCounters> counters, std::size_t receiveWindow, SimLink link);

    /// Links two freshly created endpoints. Must be called before either is shared with another
    /// thread; `peer_` is immutable afterwards.
    static void link(const std::shared_ptr<LoopbackStream> &a,
                     const std::shared_ptr<LoopbackStream> &b) noexcept;

    // IStream
    [[nodiscard]] std::string_view protocolId() const noexcept override { return protocolId_; }
    [[nodiscard]] StreamPriority priority() const noexcept override { return priority_; }
    [[nodiscard]] std::shared_ptr<IPeerSession> session() const override;
    [[nodiscard]] bool isOpen() const noexcept override;
    void setCallbacks(StreamCallbacks callbacks) override;
    void setReadEnabled(bool enabled) override;
    Status send(std::span<const std::uint8_t> data) override;
    void close() override;
    void abort() override;

    /// Records the end of the stream when it is caused by the peer or by the session, and schedules
    /// the delivery of onClosed. With `force`, pending inbound data is discarded and onClosed is
    /// delivered even while reading is paused. The first terminal event wins.
    void terminate(TransportError reason, bool force);

    /// Refuses an incoming stream nobody accepted: the opener receives ProtocolNotSupported and
    /// this endpoint is discarded without any callback.
    void reject();

private:
    /// Receiving half of the peer's send(). Runs on the sender's thread.
    Status receive(std::span<const std::uint8_t> data);

    /// Simulated network: the peer's send() books `size` bytes of the window now...
    Status reserve(std::size_t size);
    /// ...and the bytes arrive later, on the delay line.
    void deliverReserved(std::span<const std::uint8_t> data);

    /// Sends through the simulated network. Called with `mutex_` not held.
    Status sendSimulated(const std::shared_ptr<LoopbackStream> &peer, std::span<const std::uint8_t> data);

    /// True when the simulated network still carries traffic of this stream, which later traffic
    /// must not overtake. Requires `mutex_`.
    [[nodiscard]] bool pipelineBusyLocked() const noexcept { return pendingDeliveries_ > 0; }

    /// A delivery this stream scheduled on the delay line has run.
    void deliveryDone();

    /// Next arrival time on the simulated network, after everything this stream has sent.
    /// Requires `mutex_`.
    [[nodiscard]] DelayLine::Clock::time_point nextArrivalLocked(std::size_t size);

    void closeLocal(TransportError reason, bool abortive);

    /// Runs on the dispatch thread: delivers one batch of data, or onClosed.
    void drain();
    void postDrain();

    /// Wakes a writer that was refused with BufferFull. Posted to the writer's dispatch thread.
    void postWritable();
    void fireWritable();

    [[nodiscard]] bool hasDeliverableLocked() const noexcept;
    [[nodiscard]] bool armDrainLocked() noexcept;

    const std::string protocolId_;
    const StreamPriority priority_;
    const std::weak_ptr<LoopbackSession> session_;
    const std::shared_ptr<DispatchQueue> queue_;
    const std::shared_ptr<LinkCounters> counters_;
    const std::size_t receiveWindow_;
    const SimLink link_;
    std::weak_ptr<LoopbackStream> peer_; // set once by link()

    mutable std::mutex mutex_;
    std::shared_ptr<const StreamCallbacks> callbacks_;
    std::vector<std::uint8_t> inbox_; // bytes received, not yet handed to onData
    std::size_t reserved_{0};         // bytes of the peer on the simulated network, booked in the window
    DelayLine::Clock::time_point lastArrival_{}; // of the latest traffic sent through the simulator
    std::size_t pendingDeliveries_{0};           // scheduled on the delay line, not yet run
    bool readEnabled_{true};
    bool writerBlocked_{false};   // the peer's send() hit BufferFull on our inbox
    bool drainScheduled_{false};  // a drain task is queued or running
    bool terminal_{false};        // the end of the stream is recorded
    bool forceTerminal_{false};   // deliver onClosed without waiting for data or resume
    bool localClosed_{false};     // close() or abort() was called on this endpoint
    bool closedDelivered_{false}; // finished: onClosed delivered, or nothing to deliver it to
    TransportError terminalReason_{TransportError::None};

    std::vector<std::uint8_t> scratch_; // dispatch thread only: the batch being delivered
};

} // namespace cytransport::loopback::detail
