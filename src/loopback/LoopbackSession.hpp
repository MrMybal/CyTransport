#pragma once

#include "DispatchQueue.hpp"
#include "LoopbackStream.hpp"

#include <CyTransport/IPeerSession.hpp>
#include <CyTransport/Loopback/LoopbackBackend.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace cytransport::loopback::detail {

class BackendCore;

/// One endpoint of an in-memory session. Two endpoints, one per backend, are linked to each other.
///
/// Locking: `mutex_` guards the mutable state of this endpoint only. No user code runs while it is
/// held, and it is never held while calling into a stream, the peer endpoint or the backend.
class LoopbackSession final : public IPeerSession, public std::enable_shared_from_this<LoopbackSession> {
public:
    LoopbackSession(const PeerId &localId, const PeerId &remoteId, std::weak_ptr<BackendCore> backend,
                    std::shared_ptr<DispatchQueue> queue, const LoopbackOptions &options, SimLink link);

    /// Links two freshly created endpoints. Must be called before either is shared with another
    /// thread; `peer_` is immutable afterwards.
    static void link(const std::shared_ptr<LoopbackSession> &a,
                     const std::shared_ptr<LoopbackSession> &b) noexcept;

    // IPeerSession
    [[nodiscard]] PeerId localPeerId() const noexcept override { return localId_; }
    [[nodiscard]] PeerId remotePeerId() const noexcept override { return remoteId_; }
    [[nodiscard]] bool isConnected() const noexcept override;
    [[nodiscard]] LinkMetrics metrics() const override;
    Result<std::shared_ptr<IStream>> openStream(std::string_view protocolId,
                                                StreamPriority priority) override;
    Status sendDatagram(std::uint8_t channelId, std::span<const std::uint8_t> payload) override;
    [[nodiscard]] std::size_t maxDatagramSize() const noexcept override { return options_.maxDatagramSize; }
    void setDatagramHandler(std::uint8_t channelId, DatagramHandler handler) override;
    void close() override { closeBoth(TransportError::None); }

    /// Closes this endpoint with `localReason`, then the peer endpoint with Disconnected.
    void closeBoth(TransportError localReason);

    /// Removes a finished stream from the set this session keeps alive.
    void forgetStream(const LoopbackStream &stream);

private:
    using HandlerTable = std::array<std::shared_ptr<const DatagramHandler>, 256>;

    /// Closes this endpoint only. Returns false when it was already closed.
    bool closeLocal(TransportError reason);

    /// Starts keeping `stream` alive. Returns false when the session is closed.
    bool adoptStream(const std::shared_ptr<LoopbackStream> &stream);

    /// Runs on the dispatch thread: hands an incoming stream to its protocol handler.
    void acceptStream(const std::shared_ptr<LoopbackStream> &stream);

    /// Sends a datagram through the simulated network.
    void sendSimulatedDatagram(const std::shared_ptr<LoopbackSession> &peer, std::uint8_t channelId,
                               std::span<const std::uint8_t> payload);

    /// Receiving half of the peer's sendDatagram(). Returns false when the datagram was dropped.
    bool enqueueDatagram(std::uint8_t channelId, std::span<const std::uint8_t> payload);

    /// Runs on the dispatch thread: delivers the queued datagrams.
    void drainDatagrams();

    const PeerId localId_;
    const PeerId remoteId_;
    const std::weak_ptr<BackendCore> backend_;
    const std::shared_ptr<DispatchQueue> queue_;
    const LoopbackOptions options_;
    const std::shared_ptr<LinkCounters> counters_;
    const SimLink link_;
    std::weak_ptr<LoopbackSession> peer_; // set once by link()

    mutable std::mutex mutex_;
    bool closed_{false};
    std::unordered_map<const LoopbackStream *, std::shared_ptr<LoopbackStream>> streams_;
    HandlerTable datagramHandlers_{};

    // Queued datagrams, packed back to back as [channel:1][size:4][payload]. One growing buffer
    // instead of one allocation per datagram.
    std::vector<std::uint8_t> datagramInbox_;
    std::size_t datagramsPending_{0};
    bool datagramDrainScheduled_{false};

    std::vector<std::uint8_t> datagramScratch_; // dispatch thread only: the batch being delivered
};

} // namespace cytransport::loopback::detail
