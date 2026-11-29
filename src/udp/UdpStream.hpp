#pragma once

#include "../common/DispatchQueue.hpp"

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

namespace cytransport::udp::detail {

using cytransport::detail::DispatchQueue;
using cytransport::detail::Lane;
using cytransport::detail::laneFor;

class UdpSession;

/// Traffic counters of one session, shared with its streams.
struct SessionCounters {
    std::atomic<std::uint64_t> bytesSent{0};
    std::atomic<std::uint64_t> bytesReceived{0};
    std::atomic<std::uint64_t> datagramsSent{0};
    std::atomic<std::uint64_t> datagramsLost{0};
};

/// One end of a stream carried by a UDP session. The same object as TlsStream: only the session
/// beneath differs.
///
/// Sending: send() is accepted while fewer than `sendWindow` bytes are in flight, that is sent but
/// not yet credited back by the peer's application. The bytes become a command for the I/O thread,
/// which sends them reliably. Credit frames from the peer reopen the window and fire onWritable.
///
/// Receiving: the I/O thread appends the bytes the transport has put in order to the inbox; the
/// dispatch thread hands them to onData and returns the consumed bytes to the peer as credit. While
/// reading is disabled no credit is returned, so the peer is stopped by its window.
///
/// Locking: `mutex_` is a leaf lock except for one nesting, stream then session, used by send() so
/// that a close can never overtake the bytes of an accepted send. The session never locks a stream
/// while holding its own mutex.
class UdpStream final : public IStream, public std::enable_shared_from_this<UdpStream> {
public:
    UdpStream(std::uint32_t id, std::string_view protocolId, StreamPriority priority,
              std::weak_ptr<UdpSession> session, std::shared_ptr<DispatchQueue> queue,
              std::shared_ptr<SessionCounters> counters, std::size_t sendWindow);

    [[nodiscard]] std::uint32_t id() const noexcept { return id_; }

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

    // I/O thread
    /// Bytes the transport delivered in order. The transport bounds them by what this stream's
    /// application consumed, which stops a peer that ignores the window.
    void receive(std::span<const std::uint8_t> data);
    void addCredit(std::uint64_t bytes);

    /// The end of the stream caused by the peer or by the session; see LoopbackStream::terminate.
    void terminate(TransportError reason, bool force);

    /// Refuses an incoming stream nobody accepted: the opener gets ProtocolNotSupported.
    void reject();

private:
    void closeLocal(TransportError reason, bool abortive);
    void drain();
    void postDrain();
    void fireWritable();

    [[nodiscard]] bool hasDeliverableLocked() const noexcept;
    [[nodiscard]] bool armDrainLocked() noexcept;

    const std::uint32_t id_;
    const std::string protocolId_;
    const StreamPriority priority_;
    const std::weak_ptr<UdpSession> session_;
    const std::shared_ptr<DispatchQueue> queue_;
    const std::shared_ptr<SessionCounters> counters_;
    const std::size_t sendWindow_;

    mutable std::mutex mutex_;
    std::shared_ptr<const StreamCallbacks> callbacks_;
    std::vector<std::uint8_t> inbox_;
    std::size_t inFlight_{0}; // sent, not yet credited by the peer
    bool readEnabled_{true};
    bool writerBlocked_{false};
    bool drainScheduled_{false};
    bool terminal_{false};
    bool forceTerminal_{false};
    bool localClosed_{false};
    bool closedDelivered_{false};
    TransportError terminalReason_{TransportError::None};

    std::vector<std::uint8_t> scratch_; // dispatch thread only
};

} // namespace cytransport::udp::detail
