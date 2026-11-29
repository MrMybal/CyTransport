#pragma once

#include "Transport.hpp"
#include "UdpNet.hpp"
#include "UdpStream.hpp"
#include "UdpWire.hpp"

#include <CyTransport/IPeerSession.hpp>
#include <CyTransport/Udp/UdpBackend.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace cytransport::udp::detail {

class UdpCore;

/// A request from an application thread to the I/O thread, applied to the session's Transport.
struct StreamCommand {
    enum class Kind : std::uint8_t { Open, Data, Close, Reset, Credit };
    Kind kind{Kind::Data};
    std::uint8_t code{0}; // Open: StreamPriority; Reset: ResetCode
    std::uint32_t id{0};
    std::uint64_t amount{0};         // Credit
    std::vector<std::uint8_t> bytes; // Open: protocol id; Data: the stream bytes
};

/// What the handshake settled about a session.
struct SessionParameters {
    PeerId localId;
    PeerId remoteId;
    bool initiator{true};
    ConnectionMode mode{ConnectionMode::Unknown};
    std::size_t peerStreamWindow{0};
    std::size_t localStreamWindow{0};
    std::size_t maxDatagramSize{0};
    std::size_t datagramQueueCapacity{0};
    /// The wall-clock timestamp of the peer's handshake message (its initiation, or its response).
    std::uint64_t peerTimestamp{0};
};

/// Application-facing half of a UDP session: streams, datagrams, metrics.
///
/// The other half (keys, packet numbers, the reliability layer, the socket) belongs to the I/O
/// thread (UdpCore::Connection). The two meet in the command and datagram queues, which
/// application threads fill and the I/O thread empties, and in the remote*() methods, through
/// which the I/O thread delivers what the peer sent.
///
/// Locking: `mutex_` guards everything mutable. It is never held while calling into a stream or
/// into user code.
class UdpSession final : public IPeerSession, public std::enable_shared_from_this<UdpSession> {
public:
    UdpSession(const SessionParameters &parameters, std::weak_ptr<UdpCore> core,
               std::shared_ptr<DispatchQueue> queue, std::shared_ptr<Waker> waker);

    // IPeerSession
    [[nodiscard]] PeerId localPeerId() const noexcept override { return parameters_.localId; }
    [[nodiscard]] PeerId remotePeerId() const noexcept override { return parameters_.remoteId; }
    [[nodiscard]] bool isConnected() const noexcept override;
    [[nodiscard]] LinkMetrics metrics() const override;
    Result<std::shared_ptr<IStream>> openStream(std::string_view protocolId,
                                                StreamPriority priority) override;
    Status sendDatagram(std::uint8_t channelId, std::span<const std::uint8_t> payload) override;
    [[nodiscard]] std::size_t maxDatagramSize() const noexcept override {
        return parameters_.maxDatagramSize;
    }
    void setDatagramHandler(std::uint8_t channelId, DatagramHandler handler) override;
    void close() override;

    [[nodiscard]] bool initiator() const noexcept { return parameters_.initiator; }

    /// True when this session wins over a concurrent one between the same peers: it was initiated
    /// by the peer with the smaller PeerId.
    /// The timestamp of the peer's handshake message for this session. An initiation from the
    /// peer with a later timestamp was made after the peer had this session: it lost it.
    [[nodiscard]] std::uint64_t peerTimestamp() const noexcept { return parameters_.peerTimestamp; }

    [[nodiscard]] bool preferred() const noexcept {
        return parameters_.initiator ? parameters_.localId < parameters_.remoteId
                                     : parameters_.remoteId < parameters_.localId;
    }

    // --- Streams (any thread) ----------------------------------------------------------------------
    Status enqueueData(std::uint32_t streamId, StreamPriority priority, std::span<const std::uint8_t> data);
    void enqueueClose(std::uint32_t streamId, StreamPriority priority);
    void enqueueReset(std::uint32_t streamId, ResetCode code);
    void enqueueCredit(std::uint32_t streamId, std::size_t bytes);
    void forgetStream(std::uint32_t streamId);

    // --- I/O thread --------------------------------------------------------------------------------
    /// Moves the pending commands into `out` (cleared first), in the order they were made.
    void takeCommands(std::vector<StreamCommand> &out);
    /// Moves the queued datagrams into `out` (cleared first), packed as [channel (1)][size (2)][payload].
    void takeDatagrams(std::vector<std::uint8_t> &out);
    [[nodiscard]] bool hasOutbound() const;

    void remoteStreamOpened(std::uint32_t streamId, StreamPriority priority, std::string_view protocolId);
    void remoteStreamData(std::uint32_t streamId, std::span<const std::uint8_t> data);
    void remoteStreamEnded(std::uint32_t streamId, TransportError reason);
    void remoteStreamCredit(std::uint32_t streamId, std::uint64_t bytes);
    void receiveDatagram(std::uint8_t channelId, std::span<const std::uint8_t> payload);
    void publishMetrics(const TransportStats &stats);

    /// The session is now visible to the application: its end will be reported to observers.
    void markExposed();

    /// Ends the session: streams get onClosed(Disconnected), handlers are released and, once the
    /// session was exposed, observers are told `reason`. Returns false when it was already closed.
    bool closeLocal(TransportError reason);

    [[nodiscard]] bool isClosed() const;
    /// The reason passed to the closeLocal() that closed the session.
    [[nodiscard]] TransportError closeReason() const;

private:
    using HandlerTable = std::array<std::shared_ptr<const DatagramHandler>, 256>;

    void acceptStream(const std::shared_ptr<UdpStream> &stream);
    void drainDatagrams();
    [[nodiscard]] std::shared_ptr<UdpStream> findStream(std::uint32_t streamId) const;
    void push(StreamCommand command);

    const SessionParameters parameters_;
    const std::weak_ptr<UdpCore> core_;
    const std::shared_ptr<DispatchQueue> queue_;
    const std::shared_ptr<Waker> waker_;
    const std::shared_ptr<SessionCounters> counters_;

    mutable std::mutex mutex_;
    bool closed_{false};
    bool exposed_{false};
    TransportError closeReason_{TransportError::None};
    std::uint32_t nextStreamId_;
    std::unordered_map<std::uint32_t, std::shared_ptr<UdpStream>> streams_;
    std::vector<StreamCommand> commands_;
    std::vector<std::uint8_t> datagramOutbox_; // packed [channel:1][size:2][payload]
    std::size_t datagramsQueued_{0};
    HandlerTable datagramHandlers_{};
    std::vector<std::uint8_t> datagramInbox_; // packed [channel:1][size:2][payload]
    std::size_t datagramsPending_{0};
    bool datagramDrainScheduled_{false};
    TransportStats stats_{};

    std::vector<std::uint8_t> datagramScratch_; // dispatch thread only
};

} // namespace cytransport::udp::detail
