#pragma once

/// @file IStream.hpp
/// A reliable, ordered, bidirectional byte stream multiplexed inside a peer session: the equivalent
/// of a QUIC stream, or of one logical channel of a TLS 1.3/TCP connection.

#include <CyTransport/Result.hpp>
#include <CyTransport/Types.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string_view>

namespace cytransport {

class IPeerSession;

/// Event handlers of a stream. Any member may be left empty.
///
/// Threading (applies to the three callbacks):
/// - They run on a thread owned by the backend, never on the thread that calls into the stream and
///   never re-entrantly from inside send(), close() or any other IStream method.
/// - Callbacks of one session, including those of all its streams, are serialized: at most one runs
///   at a time. Callbacks of different sessions may run concurrently.
/// - They must return quickly and must not throw. A callback that blocks stalls every stream of its
///   session.
/// - Every IStream, IPeerSession and ITransportBackend method may be called from inside a callback.
///
/// Lifetime:
/// - The backend destroys the callbacks after onClosed has returned, or when they are replaced. That
///   destruction happens on a backend thread or inside setCallbacks().
/// - Capture a std::weak_ptr to the stream (or to the object that owns it), not a std::shared_ptr:
///   the stream owns its callbacks, so a strong capture forms a cycle that only the closing of the
///   stream breaks.
struct StreamCallbacks {
    /// Bytes received from the peer, in the order they were sent. Chunk boundaries carry no meaning:
    /// one send() may arrive split across several calls and several sends may arrive merged. The span
    /// is valid only until the callback returns; copy what must outlive it.
    std::function<void(std::span<const std::uint8_t> data)> onData;

    /// The stream accepts data again after a send() returned TransportError::BufferFull. Invoked once
    /// per BufferFull episode. Not invoked if the stream closes first: onClosed is delivered instead.
    std::function<void()> onWritable;

    /// The stream is closed. Always the last callback of a stream, delivered at most once.
    ///
    /// `reason` is None after a graceful close() by either side, StreamReset after an abort() by
    /// either side, Disconnected when the session was closed or lost, and ProtocolNotSupported when
    /// the remote peer has no handler for the protocol id.
    std::function<void(TransportError reason)> onClosed;
};

/// A reliable, ordered, bidirectional byte stream.
///
/// Thread-safety: every method may be called concurrently from any thread, including from inside a
/// callback.
///
/// Ownership: streams are handed out as std::shared_ptr. The session keeps an open stream alive, so
/// dropping every handle does not close it: a stream ends through close(), abort(), the peer, or the
/// end of its session. A handle kept after the stream has closed stays valid and its methods fail
/// with StreamClosed or Disconnected.
///
/// A stream must be given callbacks or be closed: one that is ignored keeps holding its buffered
/// data until its session ends.
class IStream {
public:
    virtual ~IStream() = default;

    IStream(const IStream &) = delete;
    IStream &operator=(const IStream &) = delete;

    /// Protocol id the stream was opened with, for example "cypsend/1.0". The view is valid for the
    /// lifetime of the stream object.
    [[nodiscard]] virtual std::string_view protocolId() const noexcept = 0;

    /// QoS class chosen by the side that opened the stream. Both ends report the same value.
    [[nodiscard]] virtual StreamPriority priority() const noexcept = 0;

    /// The session the stream belongs to, or nullptr once that session has been destroyed.
    [[nodiscard]] virtual std::shared_ptr<IPeerSession> session() const = 0;

    /// False once the stream is closing or closed, for any reason. A send() on a stream that is not
    /// open fails.
    [[nodiscard]] virtual bool isOpen() const noexcept = 0;

    /// Installs or replaces the event handlers.
    ///
    /// Data that arrived before any handler was installed has been buffered and is delivered now, in
    /// order, followed by onClosed if the peer already closed the stream. Nothing is lost between the
    /// moment a stream is opened or accepted and the moment its callbacks are set.
    ///
    /// A callback already running on the backend thread completes with the previous handlers. Once
    /// onClosed has been delivered, or after a local close() or abort() made with no handler
    /// installed, the stream is finished and new handlers are discarded.
    virtual void setCallbacks(StreamCallbacks callbacks) = 0;

    /// Receive-side backpressure. While disabled, onData is not invoked and incoming bytes accumulate
    /// in the receive buffer; once it is full the peer's send() returns BufferFull. Enabled by default.
    ///
    /// Disabling does not interrupt an onData call already in progress. A graceful close by the peer
    /// is reported only after the data that precedes it has been read; an abort or the loss of the
    /// session is reported immediately.
    virtual void setReadEnabled(bool enabled) = 0;

    /// Queues bytes for ordered, reliable delivery. All-or-nothing: either every byte is accepted or
    /// none is.
    ///
    /// The bytes are copied into the stream's send buffer before send() returns, so `data` needs to
    /// stay valid only for the duration of the call. This copy is the only one the contract requires.
    ///
    /// @return success when all of `data` was accepted (an empty span always is);
    ///         BufferFull when the send buffer is full: nothing was accepted, retry after onWritable;
    ///         StreamClosed when the stream is closing or closed;
    ///         Disconnected when the session is gone.
    ///
    /// The send buffer is bounded by a high-water mark, not by the size of one call: a send is
    /// accepted whole whenever the buffer is below the mark. Callers that hold large payloads should
    /// send them in chunks (tens of kilobytes) to keep memory bounded.
    virtual Status send(std::span<const std::uint8_t> data) = 0;

    /// Graceful close of both directions. Bytes already accepted by send() are still delivered to the
    /// peer, as long as the session stays up, and the peer then receives onClosed(None). Locally,
    /// received data that was not yet delivered is dropped and onClosed(None) is delivered
    /// asynchronously; an onData call already under way on the backend thread still completes.
    /// Idempotent.
    virtual void close() = 0;

    /// Abortive close. Bytes not yet delivered are discarded in both directions and both sides
    /// receive onClosed(StreamReset). Use it to cancel a transfer. Idempotent.
    virtual void abort() = 0;

protected:
    IStream() = default;
};

} // namespace cytransport
