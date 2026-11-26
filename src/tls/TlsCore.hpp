#pragma once

#include "Net.hpp"
#include "TlsContext.hpp"
#include "TlsSession.hpp"
#include "Wire.hpp"

#include <CyTransport/ITransportBackend.hpp>
#include <CyTransport/Tls/TlsBackend.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace cytransport::tls::detail {

/// The shared core of a TLS backend, owned by the TlsBackend facade.
///
/// Threads:
/// - the I/O thread owns the sockets, the SSL objects and every Connection; it runs no user code;
/// - the dispatch thread runs every callback (DispatchQueue);
/// - the resolver thread, started on first use, runs getaddrinfo() for host names.
///
/// Locking: `mutex_` guards the registries (handlers, observers, sessions, connection attempts) and
/// the requests for the I/O thread. It may be held while taking a session mutex, never the reverse.
class TlsCore final : public std::enable_shared_from_this<TlsCore> {
public:
    TlsCore(std::shared_ptr<TlsContext> context, const TlsOptions &options);
    ~TlsCore();
    TlsCore(const TlsCore &) = delete;
    TlsCore &operator=(const TlsCore &) = delete;

    /// Initializes the socket library and starts the threads.
    Status start();

    [[nodiscard]] PeerId localPeerId() const noexcept { return context_->localId(); }

    Status registerProtocolHandler(std::string_view protocolId, ProtocolHandler handler);
    void unregisterProtocolHandler(std::string_view protocolId);
    [[nodiscard]] std::shared_ptr<const ProtocolHandler>
    findProtocolHandler(std::string_view protocolId) const;
    void addSessionObserver(std::weak_ptr<ISessionObserver> observer);

    Status listen(std::string_view address);
    void stopListening();
    [[nodiscard]] std::string listeningAddress() const;

    Status connect(const ConnectOptions &options, ConnectCallback callback);
    [[nodiscard]] std::shared_ptr<IPeerSession> findSession(const PeerId &peer) const;

    void shutdown();

    /// Called by a session that was exposed, once, when it ends.
    void sessionClosed(const std::shared_ptr<TlsSession> &session, TransportError reason);

private:
    using Clock = std::chrono::steady_clock;
    using HandlerMap = std::map<std::string, std::shared_ptr<const ProtocolHandler>, std::less<>>;

    struct Connection;

    struct Waiter {
        ConnectCallback callback;
        Clock::time_point deadline;
    };

    /// The pending connect() calls for one peer and the outgoing connection that serves them.
    struct Attempt {
        std::vector<Waiter> waiters;
        std::uint64_t connection{0}; // serial of the outgoing Connection; 0 once it was superseded
    };

    struct ConnectRequest {
        PeerId peer;
        HostPort hostPort;
        std::uint64_t serial;
    };

    struct ResolveResult {
        std::uint64_t serial;
        std::vector<Endpoint> endpoints;
    };

    // --- Observers ---------------------------------------------------------------------------------
    std::vector<std::shared_ptr<ISessionObserver>> lockObservers();
    void notifySessionOpened(const std::shared_ptr<TlsSession> &session);
    void notifySessionClosed(const std::shared_ptr<TlsSession> &session, TransportError reason);

    // --- I/O thread --------------------------------------------------------------------------------
    void ioLoop();
    bool processRequests();
    void processResolved();
    void processTimers(Clock::time_point now);
    int pollTimeout(Clock::time_point now);
    void acceptIncoming(Clock::time_point now);
    void handleEvents(Connection &connection, const PollItem &item, Clock::time_point now);
    void startOutgoing(const ConnectRequest &request);
    void tryNextCandidate(Connection &connection);
    void startTls(Connection &connection);
    void continueHandshake(Connection &connection);
    void finishHandshake(Connection &connection);
    void readTransport(Connection &connection, Clock::time_point now);
    void readTls(Connection &connection, Clock::time_point now);
    void parseFrames(Connection &connection, Clock::time_point now);
    bool handleFrame(Connection &connection, FrameType type, std::uint32_t id,
                     std::span<const std::uint8_t> payload, Clock::time_point now);
    void registerConnection(Connection &connection, Clock::time_point now);
    void pump(Connection &connection, Clock::time_point now);
    void flushTls(Connection &connection);
    void flushNet(Connection &connection);
    void beginClosing(Connection &connection, Clock::time_point now);
    void failConnection(Connection &connection, TransportError error);
    void loseConnection(Connection &connection, TransportError reason);
    void reap();
    Connection *findConnection(std::uint64_t serial);
    void resolverLoop();

    // --- Attempts (take mutex_) ----------------------------------------------------------------------
    void failAttempt(const PeerId &peer, std::uint64_t serial, TransportError error);
    void supersedeAttempt(const PeerId &peer, std::uint64_t serial);

    const std::shared_ptr<TlsContext> context_;
    const TlsOptions options_;
    const std::shared_ptr<DispatchQueue> queue_;
    const std::shared_ptr<Waker> waker_;
    std::unique_ptr<NetLibrary> net_;

    mutable std::mutex mutex_;
    HandlerMap handlers_;
    std::vector<std::weak_ptr<ISessionObserver>> observers_;
    std::unordered_map<PeerId, std::shared_ptr<TlsSession>> sessions_;
    std::unordered_map<PeerId, Attempt> attempts_;
    std::vector<ConnectRequest> connectRequests_;
    std::vector<std::uint64_t> cancelledConnections_;
    Socket pendingListener_;
    bool closeListener_{false};
    std::string listenRequest_;
    std::string listeningAddress_;
    bool shutdown_{false};
    bool stopIo_{false};

    std::atomic<std::uint64_t> nextSerial_{1};
    std::atomic<bool> shutdownStarted_{false};
    std::thread ioThread_;
    std::thread dispatchThread_;

    // Resolver thread
    std::mutex resolverMutex_;
    std::condition_variable resolverWake_;
    std::deque<std::pair<std::uint64_t, HostPort>> resolveJobs_;
    std::vector<ResolveResult> resolved_;
    bool resolverStop_{false};
    std::thread resolverThread_;

    // I/O thread only
    Socket listener_;
    std::vector<std::unique_ptr<Connection>> connections_;
    std::vector<std::uint8_t> ioBuffer_;
    std::vector<PollItem> pollItems_;
    std::vector<Connection *> polled_;
};

} // namespace cytransport::tls::detail
