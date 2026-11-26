#pragma once

/// @file IPeerSession.hpp
/// An authenticated connection to one remote peer. It multiplexes reliable streams, carries
/// unreliable datagrams and reports link metrics.

#include <CyTransport/IStream.hpp>
#include <CyTransport/Result.hpp>
#include <CyTransport/Types.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string_view>

namespace cytransport {

/// Receives the datagrams of one channel.
///
/// Runs on the backend thread of the session, serialized with every other callback of that session
/// (see StreamCallbacks for the full threading rules, which apply unchanged). `payload` is valid only
/// until the handler returns. Must not block and must not throw.
using DatagramHandler = std::function<void(std::uint8_t channelId, std::span<const std::uint8_t> payload)>;

/// An authenticated, encrypted (TLS 1.3 or equivalent) connection to a remote peer.
///
/// Thread-safety: every method may be called concurrently from any thread, including from inside a
/// callback.
///
/// Ownership: sessions are handed out as std::shared_ptr. The backend keeps a connected session
/// alive; a handle kept after the session has closed stays valid, isConnected() returns false and
/// operations fail with Disconnected.
class IPeerSession {
public:
    virtual ~IPeerSession() = default;

    IPeerSession(const IPeerSession &) = delete;
    IPeerSession &operator=(const IPeerSession &) = delete;

    /// Identity of the local endpoint.
    [[nodiscard]] virtual PeerId localPeerId() const noexcept = 0;

    /// Identity of the remote peer, as verified by the backend during the handshake.
    [[nodiscard]] virtual PeerId remotePeerId() const noexcept = 0;

    /// False once the session is closed or lost. It never becomes true again: reconnecting creates a
    /// new session.
    [[nodiscard]] virtual bool isConnected() const noexcept = 0;

    /// Current link quality. Cheap enough to poll from a UI or from an adaptive bitrate loop. After
    /// the session has closed, returns the last known values.
    [[nodiscard]] virtual LinkMetrics metrics() const = 0;

    // --- Reliable streams ------------------------------------------------------------------------

    /// Opens a multiplexed stream that speaks `protocolId`.
    ///
    /// Returns immediately; the stream is usable at once and may be written to before the peer has
    /// accepted it. On the remote side the stream is handed to the handler registered for
    /// `protocolId` (ITransportBackend::registerProtocolHandler). If there is none, the returned
    /// stream receives onClosed(ProtocolNotSupported).
    ///
    /// @return the stream, or InvalidArgument when `protocolId` is not valid (isValidProtocolId),
    ///         or Disconnected when the session is closed.
    virtual Result<std::shared_ptr<IStream>> openStream(std::string_view protocolId,
                                                        StreamPriority priority = StreamPriority::Normal) = 0;

    // --- Unreliable datagrams --------------------------------------------------------------------

    /// Sends one unreliable, unordered datagram on `channelId`. Datagrams may be lost, duplicated or
    /// reordered and are never retransmitted; message boundaries are preserved. Intended for
    /// real-time payloads (CyRTC media, CyPVPN packets) where a late packet is worthless.
    ///
    /// `channelId` demultiplexes the datagram users of one session. Channel numbers are assigned by
    /// convention between the libraries that share a session.
    ///
    /// `payload` is copied before the call returns. Success means the datagram was handed to the
    /// link, not that it arrived: a datagram dropped by congestion or by a full queue is still
    /// reported as sent, and shows up in LinkMetrics::packetLossRatio.
    ///
    /// @return success, or MessageTooLarge when payload.size() > maxDatagramSize(),
    ///         or NotSupported when the session cannot carry datagrams (maxDatagramSize() == 0),
    ///         or Disconnected when the session is closed.
    virtual Status sendDatagram(std::uint8_t channelId, std::span<const std::uint8_t> payload) = 0;

    /// Largest payload sendDatagram() accepts, in bytes. May change during the session (path MTU).
    /// 0 means the session does not support datagrams.
    [[nodiscard]] virtual std::size_t maxDatagramSize() const noexcept = 0;

    /// Installs, replaces or (with an empty handler) removes the receiver of one datagram channel.
    /// Datagrams that arrive on a channel without a handler are dropped. Each channel has its own
    /// handler, so libraries that share a session do not interfere. Handlers are released when the
    /// session closes; installing one on a closed session has no effect.
    virtual void setDatagramHandler(std::uint8_t channelId, DatagramHandler handler) = 0;

    // --- Teardown --------------------------------------------------------------------------------

    /// Closes the session. Every open stream receives onClosed(Disconnected) on both sides, session
    /// observers are notified (reason None locally, Disconnected remotely) and the datagram handlers
    /// are released. Idempotent.
    ///
    /// The close is abrupt: stream data and datagrams that were sent but not yet delivered to the
    /// application, on either side, are discarded. A protocol that must not lose the end of a
    /// transfer has the receiver acknowledge it, or close the stream, before the session is closed.
    virtual void close() = 0;

protected:
    IPeerSession() = default;
};

} // namespace cytransport
