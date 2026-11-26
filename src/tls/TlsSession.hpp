#pragma once

#include "Net.hpp"
#include "TlsStream.hpp"
#include "Wire.hpp"

#include <CyTransport/IPeerSession.hpp>
#include <CyTransport/Tls/TlsBackend.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

namespace cytransport::tls::detail {

class TlsCore;

/// Application-facing half of a TLS connection: streams, datagrams, metrics, outgoing frames.
///
/// The other half, the socket and the SSL object, belongs to the I/O thread (TlsCore::Connection).
/// The two meet in the outgoing frame lanes, which application threads fill and the I/O thread
/// empties, and in handleFrame(), through which the I/O thread delivers incoming frames.
///
/// A session exists from the end of the TLS handshake; it is exposed to the application (connect
/// callbacks, observers, protocol handlers) only once the Hello exchange has settled which of two
/// concurrent connections survives.
///
/// Locking: `mutex_` guards everything mutable. It is never held while calling into a stream or
/// into user code.
class TlsSession final : public IPeerSession, public std::enable_shared_from_this<TlsSession> {
public:
    TlsSession(const PeerId &localId, const PeerId &remoteId, bool initiator, ConnectionMode mode,
               std::weak_ptr<TlsCore> core, std::shared_ptr<DispatchQueue> queue,
               std::shared_ptr<Waker> waker, const TlsOptions &options);

    // IPeerSession
    [[nodiscard]] PeerId localPeerId() const noexcept override { return localId_; }
    [[nodiscard]] PeerId remotePeerId() const noexcept override { return remoteId_; }
    [[nodiscard]] bool isConnected() const noexcept override;
    [[nodiscard]] LinkMetrics metrics() const override;
    Result<std::shared_ptr<IStream>> openStream(std::string_view protocolId,
                                                StreamPriority priority) override;
    Status sendDatagram(std::uint8_t channelId, std::span<const std::uint8_t> payload) override;
    [[nodiscard]] std::size_t maxDatagramSize() const noexcept override;
    void setDatagramHandler(std::uint8_t channelId, DatagramHandler handler) override;
    void close() override;

    /// True when this connection was opened by the local side.
    [[nodiscard]] bool initiator() const noexcept { return initiator_; }

    /// True when this connection wins over a concurrent one between the same peers: it was opened
    /// by the peer with the smaller PeerId.
    [[nodiscard]] bool preferred() const noexcept {
        return initiator_ ? localId_ < remoteId_ : remoteId_ < localId_;
    }

    // --- Streams (any thread) ----------------------------------------------------------------------
    Status enqueueData(std::uint32_t streamId, StreamPriority priority, std::span<const std::uint8_t> data);
    void enqueueClose(std::uint32_t streamId, StreamPriority priority);
    void enqueueReset(std::uint32_t streamId, ResetReason reason);
    void enqueueCredit(std::uint32_t streamId, std::size_t bytes);
    void forgetStream(std::uint32_t streamId);

    // --- I/O thread --------------------------------------------------------------------------------
    void enqueueHello();
    void enqueuePing(std::uint64_t token);
    void enqueuePong(std::span<const std::uint8_t> token);
    void enqueueGoAway(GoAwayReason reason);

    /// Moves outgoing frames into `out` (see FrameLanes::take). False when there was nothing.
    bool takeOutbound(std::vector<std::uint8_t> &out, std::size_t budget);
    [[nodiscard]] bool hasOutbound() const;

    /// The parameters announced by the peer's Hello.
    void setPeerParameters(std::size_t streamWindow, std::size_t maxDatagramSize);

    /// The session is now visible to the application: its end will be reported to observers.
    void markExposed();

    /// Delivers a stream or datagram frame. False on a protocol violation.
    bool handleFrame(FrameType type, std::uint32_t id, std::span<const std::uint8_t> payload);

    void recordRtt(double sampleMs);

    /// Ends the session: streams get onClosed(Disconnected), handlers are released and, once the
    /// session was exposed, observers are told `reason`. A local close (None or ShuttingDown) also
    /// queues a GoAway frame for the I/O thread to send before it drops the connection. Returns false
    /// when the session was already closed.
    bool closeLocal(TransportError reason);

    [[nodiscard]] bool isClosed() const;

private:
    using HandlerTable = std::array<std::shared_ptr<const DatagramHandler>, 256>;

    void acceptStream(const std::shared_ptr<TlsStream> &stream);
    void receiveDatagram(std::uint8_t channelId, std::span<const std::uint8_t> payload);
    void drainDatagrams();
    [[nodiscard]] std::shared_ptr<TlsStream> findStream(std::uint32_t streamId) const;
    [[nodiscard]] bool isRemoteStreamId(std::uint32_t streamId) const noexcept {
        // The initiator of the connection opens odd ids, the acceptor even ids.
        return ((streamId & 1U) == 1U) != initiator_;
    }

    const PeerId localId_;
    const PeerId remoteId_;
    const bool initiator_;
    const ConnectionMode mode_;
    const std::weak_ptr<TlsCore> core_;
    const std::shared_ptr<DispatchQueue> queue_;
    const std::shared_ptr<Waker> waker_;
    const TlsOptions options_;
    const std::shared_ptr<SessionCounters> counters_;

    mutable std::mutex mutex_;
    bool closed_{false};
    bool exposed_{false};
    std::size_t peerStreamWindow_{0};
    std::size_t peerMaxDatagram_{0};
    std::uint32_t nextStreamId_;
    std::uint32_t lastRemoteStreamId_{0};
    std::unordered_map<std::uint32_t, std::shared_ptr<TlsStream>> streams_;
    FrameLanes lanes_;
    HandlerTable datagramHandlers_{};
    std::vector<std::uint8_t> datagramInbox_; // packed [channel:1][size:4][payload]
    std::size_t datagramsPending_{0};
    bool datagramDrainScheduled_{false};
    double rttMs_{0.0};
    double jitterMs_{0.0};
    bool haveRtt_{false};

    std::vector<std::uint8_t> datagramScratch_; // dispatch thread only
};

} // namespace cytransport::tls::detail
