#pragma once

/// @file ITransportBackend.hpp
/// The entry point of a network stack: register protocol handlers, listen for peers, connect to
/// peers. One implementation exists per stack (QUIC, TLS 1.3 over TCP, Syncthing tunnels, in-memory
/// loopback); the libraries built on CyTransport only ever see this interface.

#include <CyTransport/IPeerSession.hpp>
#include <CyTransport/IStream.hpp>
#include <CyTransport/Result.hpp>
#include <CyTransport/Types.hpp>

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace cytransport {

/// Accepts the streams a remote peer opens with a given protocol id.
///
/// Runs on the backend thread of `session`, serialized with every other callback of that session.
/// It must install the stream's callbacks (IStream::setCallbacks) or close the stream; data received
/// in the meantime is buffered, so the callbacks may also be installed later from another thread.
/// Must not block and must not throw.
///
/// The handler is owned by the backend and may run concurrently for different sessions. Capture a
/// std::weak_ptr to the object it serves: unregisterProtocolHandler() does not wait for an
/// invocation that is already in progress.
using ProtocolHandler =
    std::function<void(const std::shared_ptr<IPeerSession> &session, const std::shared_ptr<IStream> &stream)>;

/// Receives the outcome of ITransportBackend::connect(): the session, or the reason of the failure.
/// Runs once, on a backend thread. Must not block and must not throw.
using ConnectCallback = std::function<void(Result<std::shared_ptr<IPeerSession>> result)>;

/// Where and how to reach a peer.
struct ConnectOptions {
    /// Identity the remote peer must prove during the handshake. A backend must fail the connection
    /// with AuthenticationFailed when the authenticated identity differs. The null id disables
    /// pinning and leaves the decision to the backend's own trust policy (for example a client that
    /// validates a server certificate against a CA); backends without such a policy reject it with
    /// InvalidArgument.
    PeerId peer;

    /// Backend-specific locator, for example "203.0.113.7:4433" for a QUIC or TCP backend. May stay
    /// empty when the backend finds the peer from its id alone (Syncthing discovery, loopback).
    std::string address;

    /// Upper bound on the whole connection attempt, handshake included.
    std::chrono::milliseconds timeout{std::chrono::seconds{15}};
};

/// Notified when sessions of a backend open and close, whichever side initiated them.
///
/// Observers are registered as std::weak_ptr: an observer unsubscribes by being destroyed, and the
/// backend holds a strong reference only for the duration of a notification. Several observers may
/// be registered, which lets independent libraries follow the same backend.
///
/// Both methods run on a backend thread, serialized with the other callbacks of `session`. They must
/// not block and must not throw. The order between onSessionClosed and the onClosed callbacks of the
/// session's streams is unspecified.
class ISessionObserver {
public:
    virtual ~ISessionObserver() = default;

    /// A session is established and authenticated. Invoked before any protocol handler runs for it.
    virtual void onSessionOpened(const std::shared_ptr<IPeerSession> &session) = 0;

    /// A session ended. `reason` is None after a local IPeerSession::close(), ShuttingDown after a
    /// local ITransportBackend::shutdown(), Disconnected when the peer closed it or the link was
    /// lost, and Timeout when the peer stopped responding.
    virtual void onSessionClosed(const std::shared_ptr<IPeerSession> &session, TransportError reason) = 0;
};

/// A network stack behind the transport contract.
///
/// Thread-safety: every method may be called concurrently from any thread, including from inside a
/// callback, with the one restriction documented on shutdown().
///
/// Typical use by an application:
/// @code
/// std::shared_ptr<ITransportBackend> backend = makeSomeBackend(...);
/// backend->registerProtocolHandler("cyptchat/1.0", chat.makeHandler());
/// backend->listen();
/// backend->connect({.peer = friendId, .address = "203.0.113.7:4433"}, onConnected);
/// @endcode
class ITransportBackend {
public:
    /// Destroying a backend shuts it down first (see shutdown()).
    virtual ~ITransportBackend() = default;

    ITransportBackend(const ITransportBackend &) = delete;
    ITransportBackend &operator=(const ITransportBackend &) = delete;

    /// Short name of the stack for logs and diagnostics, for example "loopback" or "msquic".
    [[nodiscard]] virtual std::string_view name() const noexcept = 0;

    /// Identity this backend presents to its peers.
    [[nodiscard]] virtual PeerId localPeerId() const noexcept = 0;

    // --- Protocol handlers -----------------------------------------------------------------------

    /// Registers the handler for the streams remote peers open with `protocolId`. The registration
    /// applies to every current and future session of the backend.
    ///
    /// @return success, or InvalidArgument when the id is not valid or the handler is empty,
    ///         or AlreadyExists when the id already has a handler, or ShuttingDown.
    virtual Status registerProtocolHandler(std::string_view protocolId, ProtocolHandler handler) = 0;

    /// Removes a handler. Streams opened afterwards with that id are refused with
    /// ProtocolNotSupported; streams already accepted are unaffected. Does not wait for an invocation
    /// in progress. No effect when the id has no handler.
    virtual void unregisterProtocolHandler(std::string_view protocolId) = 0;

    // --- Session events --------------------------------------------------------------------------

    /// Subscribes an observer to the opening and closing of sessions. Sessions that are already open
    /// are not replayed. There is no removal call: destroy the observer to unsubscribe.
    virtual void addSessionObserver(std::weak_ptr<ISessionObserver> observer) = 0;

    // --- Connections -----------------------------------------------------------------------------

    /// Starts accepting incoming sessions. `address` is backend-specific (for example
    /// "0.0.0.0:4433"); an empty string selects the backend's default.
    ///
    /// @return success (also when already listening on that address), or AlreadyExists when the
    ///         address or identity is taken, or InvalidArgument, NotSupported, ShuttingDown.
    virtual Status listen(std::string_view address = {}) = 0;

    /// Stops accepting incoming sessions. Established sessions stay open.
    virtual void stopListening() = 0;

    /// Establishes an authenticated session with a peer, asynchronously.
    ///
    /// If a session with that peer is already established, the callback receives it: connect() is
    /// the idempotent way to "get a session with this peer".
    ///
    /// @return success when the attempt was started: `callback` is then invoked exactly once, with
    ///         the session or with the failure (PeerUnreachable, Timeout, AuthenticationFailed,
    ///         ShuttingDown, ...). On InvalidArgument or ShuttingDown the attempt was not started and
    ///         `callback` is never invoked.
    virtual Status connect(const ConnectOptions &options, ConnectCallback callback) = 0;

    /// The established session with `peer`, or nullptr.
    [[nodiscard]] virtual std::shared_ptr<IPeerSession> findSession(const PeerId &peer) const = 0;

    // --- Teardown --------------------------------------------------------------------------------

    /// Stops listening, closes every session, completes pending connects with ShuttingDown and
    /// releases all registered handlers and observers. Idempotent; the backend cannot be restarted.
    /// Sessions are closed as by IPeerSession::close(): data not yet delivered is discarded.
    ///
    /// Called from an application thread, shutdown() returns only after every callback has returned:
    /// from then on the backend invokes nothing and it is safe to destroy whatever the callbacks
    /// referred to. Called from inside a callback it cannot wait for itself: it returns at once and
    /// the remaining notifications are delivered after the current callback returns.
    virtual void shutdown() = 0;

protected:
    ITransportBackend() = default;
};

} // namespace cytransport
