#include "TlsCore.hpp"
#include "../common/Insight.hpp"

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <algorithm>
#include <cstring>
#include <utility>

namespace cytransport::tls::detail {

namespace {

constexpr std::size_t kIoBufferSize = 64 * 1024;
constexpr std::size_t kTlsRecordBudget = 16 * 1024;      // plaintext per SSL_write
constexpr std::size_t kNetHighWater = 128 * 1024;        // ciphertext queued before the lanes wait
constexpr std::size_t kReadBudgetPerEvent = 1024 * 1024; // fairness between connections
constexpr auto kClosingGrace = std::chrono::seconds{2};
constexpr int kMaxPollTimeoutMs = 1000;

std::uint64_t steadyNanoseconds(std::chrono::steady_clock::time_point time) {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count());
}

} // namespace

/// One TCP connection and its TLS state. Owned and used by the I/O thread only.
struct TlsCore::Connection {
    enum class State : std::uint8_t {
        Resolving,   ///< initiator: waiting for the resolver thread
        Connecting,  ///< initiator: TCP connect in progress
        Handshaking, ///< TLS handshake in progress
        AwaitHello,  ///< authenticated, waiting for the peer's Hello (or GoAway)
        Established, ///< the session is exposed
        Closing,     ///< flushing a GoAway before closing
        Dead,        ///< to be removed
    };

    Connection(std::uint64_t serialNumber, bool isInitiator) : serial(serialNumber), initiator(isInitiator) {}
    ~Connection() {
        if (ssl != nullptr) {
            SSL_free(ssl);
        }
    }
    Connection(const Connection &) = delete;
    Connection &operator=(const Connection &) = delete;

    const std::uint64_t serial;
    const bool initiator;
    State state{State::Handshaking};
    PeerId expectedPeer; // initiator: the pinned identity
    PeerId remotePeer;   // after the handshake
    Socket socket;
    Endpoint remote;
    std::vector<Endpoint> candidates;
    std::size_t nextCandidate{0};
    SSL *ssl{nullptr};
    std::shared_ptr<TlsSession> session;
    ByteQueue rx;     // decrypted bytes not yet parsed into frames
    ByteQueue netOut; // ciphertext not yet accepted by the socket
    std::vector<std::uint8_t> plain;
    bool shutdownSent{false};
    Clock::time_point deadline{Clock::time_point::max()};
    Clock::time_point lastReceived{};
    Clock::time_point nextPing{};
};

TlsCore::TlsCore(std::shared_ptr<TlsContext> context, const TlsOptions &options)
    : context_(std::move(context)), options_(options), queue_(std::make_shared<DispatchQueue>()),
      waker_(std::make_shared<Waker>()) {}

TlsCore::~TlsCore() {
    shutdown();
}

Status TlsCore::start() {
    net_ = std::make_unique<NetLibrary>();
    if (!net_->ok() || !waker_->open()) {
        return TransportError::InternalError;
    }
    ioBuffer_.resize(kIoBufferSize);
    dispatchThread_ = std::thread([queue = queue_] { queue->run(); });
    ioThread_ = std::thread([this] { ioLoop(); });
    return {};
}

// ---------------------------------------------------------------------------------------------------
// Protocol handlers and observers
// ---------------------------------------------------------------------------------------------------

Status TlsCore::registerProtocolHandler(std::string_view protocolId, ProtocolHandler handler) {
    if (!isValidProtocolId(protocolId) || !handler) {
        return TransportError::InvalidArgument;
    }
    auto shared = std::make_shared<const ProtocolHandler>(std::move(handler));
    std::lock_guard lock(mutex_);
    if (shutdown_) {
        return TransportError::ShuttingDown;
    }
    const bool inserted = handlers_.try_emplace(std::string(protocolId), std::move(shared)).second;
    return inserted ? Status{} : Status{TransportError::AlreadyExists};
}

void TlsCore::unregisterProtocolHandler(std::string_view protocolId) {
    HandlerMap::node_type removed; // destroyed after the lock is released
    std::lock_guard lock(mutex_);
    if (const auto it = handlers_.find(protocolId); it != handlers_.end()) {
        removed = handlers_.extract(it);
    }
}

std::shared_ptr<const ProtocolHandler> TlsCore::findProtocolHandler(std::string_view protocolId) const {
    std::lock_guard lock(mutex_);
    const auto it = handlers_.find(protocolId);
    return it != handlers_.end() ? it->second : nullptr;
}

void TlsCore::addSessionObserver(std::weak_ptr<ISessionObserver> observer) {
    std::lock_guard lock(mutex_);
    if (!shutdown_) {
        observers_.push_back(std::move(observer));
    }
}

std::vector<std::shared_ptr<ISessionObserver>> TlsCore::lockObservers() {
    std::vector<std::shared_ptr<ISessionObserver>> alive;
    std::lock_guard lock(mutex_);
    std::erase_if(observers_, [&alive](const std::weak_ptr<ISessionObserver> &weak) {
        if (std::shared_ptr<ISessionObserver> strong = weak.lock()) {
            alive.push_back(std::move(strong));
            return false;
        }
        return true;
    });
    return alive;
}

void TlsCore::notifySessionOpened(const std::shared_ptr<TlsSession> &session) {
    const std::shared_ptr<IPeerSession> handle = session;
    for (const std::shared_ptr<ISessionObserver> &observer : lockObservers()) {
        observer->onSessionOpened(handle);
    }
}

void TlsCore::notifySessionClosed(const std::shared_ptr<TlsSession> &session, TransportError reason) {
    const std::shared_ptr<IPeerSession> handle = session;
    for (const std::shared_ptr<ISessionObserver> &observer : lockObservers()) {
        observer->onSessionClosed(handle, reason);
    }
}

// ---------------------------------------------------------------------------------------------------
// Listening and connecting (application threads)
// ---------------------------------------------------------------------------------------------------

Status TlsCore::listen(std::string_view address) {
    const std::string requested(address.empty() ? std::string_view("0.0.0.0:0") : address);
    const std::optional<HostPort> hostPort = splitHostPort(requested);
    if (!hostPort) {
        return TransportError::InvalidArgument;
    }
    {
        std::lock_guard lock(mutex_);
        if (shutdown_) {
            return TransportError::ShuttingDown;
        }
        if (!listenRequest_.empty() && listenRequest_ == requested) {
            return {}; // already listening there
        }
    }
    const std::vector<Endpoint> endpoints = numericEndpoints(*hostPort);
    if (endpoints.empty()) {
        return TransportError::InvalidArgument; // listen() takes a numeric address
    }
    Result<Socket> socket = openListener(endpoints.front());
    if (!socket) {
        return socket.error();
    }
    const std::optional<Endpoint> bound = localEndpoint(socket->get());
    {
        std::lock_guard lock(mutex_);
        if (shutdown_) {
            return TransportError::ShuttingDown;
        }
        pendingListener_ = std::move(*socket);
        closeListener_ = false;
        listenRequest_ = requested;
        listeningAddress_ = bound ? formatEndpoint(*bound) : requested;
    }
    waker_->wake();
    return {};
}

void TlsCore::stopListening() {
    Socket discarded; // closed after the lock is released
    {
        std::lock_guard lock(mutex_);
        discarded = std::move(pendingListener_);
        closeListener_ = true;
        listenRequest_.clear();
        listeningAddress_.clear();
    }
    waker_->wake();
}

std::string TlsCore::listeningAddress() const {
    std::lock_guard lock(mutex_);
    return listeningAddress_;
}

Status TlsCore::connect(const ConnectOptions &options, ConnectCallback callback) {
    CYT_INSIGHT_SCOPE("TLS/Connect");
    if (!callback || options.peer.isNull() || options.peer == localPeerId()) {
        return TransportError::InvalidArgument;
    }
    const std::optional<HostPort> hostPort = splitHostPort(options.address);
    const Clock::time_point deadline = Clock::now() + options.timeout;
    {
        std::lock_guard lock(mutex_);
        if (shutdown_) {
            return TransportError::ShuttingDown;
        }
        if (const auto it = sessions_.find(options.peer);
            it != sessions_.end() && it->second->isConnected()) {
            // Already connected: connect() is idempotent, the address is not needed.
            queue_->post(Lane::Control, [callback = std::move(callback), session = it->second] {
                callback(std::shared_ptr<IPeerSession>(session));
            });
            return {};
        }
        if (!hostPort) {
            return TransportError::InvalidArgument;
        }
        const auto [it, created] = attempts_.try_emplace(options.peer);
        it->second.waiters.push_back(Waiter{std::move(callback), deadline});
        if (created) {
            it->second.connection = nextSerial_.fetch_add(1);
            connectRequests_.push_back(ConnectRequest{options.peer, *hostPort, it->second.connection});
        }
    }
    waker_->wake();
    return {};
}

std::shared_ptr<IPeerSession> TlsCore::findSession(const PeerId &peer) const {
    std::lock_guard lock(mutex_);
    const auto it = sessions_.find(peer);
    if (it == sessions_.end() || !it->second->isConnected()) {
        return nullptr;
    }
    return it->second;
}

void TlsCore::sessionClosed(const std::shared_ptr<TlsSession> &session, TransportError reason) {
    std::lock_guard lock(mutex_);
    if (const auto it = sessions_.find(session->remotePeerId());
        it != sessions_.end() && it->second == session) {
        sessions_.erase(it);
    }
    queue_->post(Lane::Control, [weak = weak_from_this(), session, reason] {
        if (const std::shared_ptr<TlsCore> self = weak.lock()) {
            self->notifySessionClosed(session, reason);
        }
    });
}

void TlsCore::failAttempt(const PeerId &peer, std::uint64_t serial, TransportError error) {
    std::lock_guard lock(mutex_);
    const auto it = attempts_.find(peer);
    if (it == attempts_.end() || it->second.connection != serial) {
        return; // the attempt was satisfied, cancelled or superseded meanwhile
    }
    for (Waiter &waiter : it->second.waiters) {
        queue_->post(Lane::Control, [callback = std::move(waiter.callback), error] { callback(error); });
    }
    attempts_.erase(it);
}

void TlsCore::supersedeAttempt(const PeerId &peer, std::uint64_t serial) {
    std::lock_guard lock(mutex_);
    const auto it = attempts_.find(peer);
    if (it == attempts_.end() || it->second.connection != serial) {
        return;
    }
    if (const auto existing = sessions_.find(peer);
        existing != sessions_.end() && existing->second->isConnected()) {
        for (Waiter &waiter : it->second.waiters) {
            queue_->post(Lane::Control, [callback = std::move(waiter.callback), session = existing->second] {
                callback(std::shared_ptr<IPeerSession>(session));
            });
        }
        attempts_.erase(it);
        return;
    }
    // The peer keeps the connection it opens itself: the waiters get that session when it is
    // established, or time out.
    it->second.connection = 0;
}

// ---------------------------------------------------------------------------------------------------
// Shutdown
// ---------------------------------------------------------------------------------------------------

void TlsCore::shutdown() {
    if (shutdownStarted_.exchange(true)) {
        return;
    }
    std::vector<std::shared_ptr<TlsSession>> sessions;
    {
        std::lock_guard lock(mutex_);
        shutdown_ = true;
        for (const auto &entry : sessions_) {
            sessions.push_back(entry.second);
        }
        for (auto &entry : attempts_) {
            for (Waiter &waiter : entry.second.waiters) {
                queue_->post(Lane::Control, [callback = std::move(waiter.callback)] {
                    callback(TransportError::ShuttingDown);
                });
            }
        }
        attempts_.clear();
        connectRequests_.clear();
    }
    // Queues the GoAways, the onClosed of every stream and the observer notifications.
    for (const std::shared_ptr<TlsSession> &session : sessions) {
        session->closeLocal(TransportError::ShuttingDown);
    }
    sessions.clear();

    {
        std::lock_guard lock(mutex_);
        stopIo_ = true;
    }
    waker_->wake();
    if (ioThread_.joinable()) {
        ioThread_.join(); // the I/O thread runs no user code, so it never calls shutdown() itself
    }
    {
        std::lock_guard lock(resolverMutex_);
        resolverStop_ = true;
    }
    resolverWake_.notify_all();
    if (resolverThread_.joinable()) {
        resolverThread_.join(); // waits for a getaddrinfo() call in progress, if any
    }
    waker_->close();

    queue_->requestStop();
    if (dispatchThread_.joinable()) {
        if (dispatchThread_.get_id() == std::this_thread::get_id()) {
            dispatchThread_.detach(); // called from a callback: the thread cannot wait for itself
        } else {
            dispatchThread_.join();
        }
    }

    HandlerMap handlers;
    std::vector<std::weak_ptr<ISessionObserver>> observers;
    Socket listener;
    {
        std::lock_guard lock(mutex_);
        handlers.swap(handlers_);
        observers.swap(observers_);
        listener = std::move(pendingListener_);
        listenRequest_.clear();
        listeningAddress_.clear();
    }
}

// ---------------------------------------------------------------------------------------------------
// I/O thread: main loop
// ---------------------------------------------------------------------------------------------------

void TlsCore::ioLoop() {
    for (;;) {
        if (!processRequests()) {
            break;
        }
        processResolved();
        Clock::time_point now = Clock::now();
        processTimers(now);
        for (const std::unique_ptr<Connection> &connection : connections_) {
            pump(*connection, now);
        }
        reap();

        pollItems_.clear();
        polled_.clear();
        pollItems_.push_back(PollItem{waker_->fd(), true, false});
        if (listener_.valid()) {
            pollItems_.push_back(PollItem{listener_.get(), true, false});
        }
        const std::size_t firstConnection = pollItems_.size();
        for (const std::unique_ptr<Connection> &connection : connections_) {
            if (connection->state == Connection::State::Resolving || !connection->socket.valid()) {
                continue;
            }
            const bool connecting = connection->state == Connection::State::Connecting;
            pollItems_.push_back(
                PollItem{connection->socket.get(), !connecting, connecting || !connection->netOut.empty()});
            polled_.push_back(connection.get());
        }

        if (!pollSockets(pollItems_, pollTimeout(now))) {
            continue;
        }
        now = Clock::now();
        if (pollItems_[0].readable) {
            waker_->drain();
        }
        if (listener_.valid() && pollItems_[1].readable) {
            acceptIncoming(now);
        }
        for (std::size_t i = 0; i < polled_.size(); ++i) {
            const PollItem &item = pollItems_[firstConnection + i];
            if (item.readable || item.writable || item.failed) {
                handleEvents(*polled_[i], item, now);
            }
        }
        reap();
    }

    // Stopping: send what is queued (the GoAways of the sessions shutdown() closed), once, without
    // waiting for slow peers.
    const Clock::time_point now = Clock::now();
    for (const std::unique_ptr<Connection> &connection : connections_) {
        if (connection->state == Connection::State::Established ||
            connection->state == Connection::State::Closing) {
            connection->state = Connection::State::Closing;
            pump(*connection, now);
            flushNet(*connection);
        }
        if (connection->session) {
            connection->session->closeLocal(TransportError::ShuttingDown);
        }
    }
    connections_.clear();
    listener_.close();
}

bool TlsCore::processRequests() {
    std::vector<ConnectRequest> requests;
    std::vector<std::uint64_t> cancelled;
    Socket newListener;
    bool closeListener = false;
    {
        std::lock_guard lock(mutex_);
        if (stopIo_) {
            return false;
        }
        requests.swap(connectRequests_);
        cancelled.swap(cancelledConnections_);
        newListener = std::move(pendingListener_);
        closeListener = std::exchange(closeListener_, false);
    }
    if (closeListener) {
        listener_.close();
    }
    if (newListener.valid()) {
        listener_ = std::move(newListener);
    }
    for (const std::uint64_t serial : cancelled) {
        if (Connection *connection = findConnection(serial);
            connection != nullptr && connection->state != Connection::State::Established) {
            connection->state = Connection::State::Dead;
        }
    }
    for (const ConnectRequest &request : requests) {
        startOutgoing(request);
    }
    return true;
}

void TlsCore::processResolved() {
    std::vector<ResolveResult> results;
    {
        std::lock_guard lock(resolverMutex_);
        results.swap(resolved_);
    }
    for (ResolveResult &result : results) {
        Connection *connection = findConnection(result.serial);
        if (connection == nullptr || connection->state != Connection::State::Resolving) {
            continue;
        }
        connection->candidates = std::move(result.endpoints);
        tryNextCandidate(*connection);
    }
}

void TlsCore::processTimers(Clock::time_point now) {
    // Connect calls whose own timeout expired. An attempt nobody waits for any more is cancelled.
    std::vector<std::uint64_t> abandoned;
    {
        std::lock_guard lock(mutex_);
        for (auto it = attempts_.begin(); it != attempts_.end();) {
            std::vector<Waiter> &waiters = it->second.waiters;
            for (auto waiter = waiters.begin(); waiter != waiters.end();) {
                if (waiter->deadline <= now) {
                    queue_->post(Lane::Control, [callback = std::move(waiter->callback)] {
                        callback(TransportError::Timeout);
                    });
                    waiter = waiters.erase(waiter);
                } else {
                    ++waiter;
                }
            }
            if (waiters.empty()) {
                abandoned.push_back(it->second.connection);
                it = attempts_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (const std::uint64_t serial : abandoned) {
        if (Connection *connection = findConnection(serial);
            connection != nullptr && connection->state != Connection::State::Established) {
            connection->state = Connection::State::Dead;
        }
    }

    for (const std::unique_ptr<Connection> &connection : connections_) {
        Connection &c = *connection;
        switch (c.state) {
        case Connection::State::Established:
            if (now - c.lastReceived > options_.idleTimeout) {
                loseConnection(c, TransportError::Timeout);
            } else if (now >= c.nextPing) {
                c.session->enqueuePing(steadyNanoseconds(now));
                c.nextPing = now + options_.keepAliveInterval;
            }
            break;
        case Connection::State::Dead:
            break;
        default:
            if (now >= c.deadline) {
                failConnection(c, c.state == Connection::State::Closing ? TransportError::None
                                                                        : TransportError::Timeout);
            }
            break;
        }
    }
}

int TlsCore::pollTimeout(Clock::time_point now) {
    Clock::time_point next = now + std::chrono::milliseconds{kMaxPollTimeoutMs};
    {
        std::lock_guard lock(mutex_);
        for (const auto &entry : attempts_) {
            for (const Waiter &waiter : entry.second.waiters) {
                next = std::min(next, waiter.deadline);
            }
        }
    }
    for (const std::unique_ptr<Connection> &connection : connections_) {
        if (connection->state == Connection::State::Established) {
            next = std::min(next, connection->nextPing);
            next = std::min(next, connection->lastReceived + options_.idleTimeout);
        } else {
            next = std::min(next, connection->deadline);
        }
    }
    if (next <= now) {
        return 0;
    }
    const auto wait = std::chrono::duration_cast<std::chrono::milliseconds>(next - now).count() + 1;
    return static_cast<int>(std::min<long long>(wait, kMaxPollTimeoutMs));
}

TlsCore::Connection *TlsCore::findConnection(std::uint64_t serial) {
    for (const std::unique_ptr<Connection> &connection : connections_) {
        if (connection->serial == serial) {
            return connection.get();
        }
    }
    return nullptr;
}

void TlsCore::reap() {
    std::vector<std::shared_ptr<TlsSession>> orphans;
    std::erase_if(connections_, [&orphans](const std::unique_ptr<Connection> &connection) {
        if (connection->state != Connection::State::Dead) {
            return false;
        }
        if (connection->session) {
            orphans.push_back(connection->session);
        }
        return true;
    });
    // A session whose connection is gone ends now; one that was never exposed ends silently.
    for (const std::shared_ptr<TlsSession> &session : orphans) {
        session->closeLocal(TransportError::Disconnected);
    }
}

// ---------------------------------------------------------------------------------------------------
// I/O thread: connection setup
// ---------------------------------------------------------------------------------------------------

void TlsCore::startOutgoing(const ConnectRequest &request) {
    auto connection = std::make_unique<Connection>(request.serial, true);
    connection->expectedPeer = request.peer;
    Connection &c = *connection;
    connections_.push_back(std::move(connection));

    c.candidates = numericEndpoints(request.hostPort);
    if (!c.candidates.empty()) {
        tryNextCandidate(c);
        return;
    }
    c.state = Connection::State::Resolving;
    {
        std::lock_guard lock(resolverMutex_);
        resolveJobs_.emplace_back(c.serial, request.hostPort);
    }
    if (!resolverThread_.joinable()) {
        resolverThread_ = std::thread([this] { resolverLoop(); });
    }
    resolverWake_.notify_one();
}

void TlsCore::resolverLoop() {
    for (;;) {
        std::pair<std::uint64_t, HostPort> job;
        {
            std::unique_lock lock(resolverMutex_);
            resolverWake_.wait(lock, [this] { return resolverStop_ || !resolveJobs_.empty(); });
            if (resolverStop_) {
                return;
            }
            job = std::move(resolveJobs_.front());
            resolveJobs_.pop_front();
        }
        std::vector<Endpoint> endpoints = resolveEndpoints(job.second);
        {
            std::lock_guard lock(resolverMutex_);
            resolved_.push_back(ResolveResult{job.first, std::move(endpoints)});
        }
        waker_->wake();
    }
}

void TlsCore::tryNextCandidate(Connection &connection) {
    while (connection.nextCandidate < connection.candidates.size()) {
        const Endpoint &endpoint = connection.candidates[connection.nextCandidate++];
        Socket socket = startConnect(endpoint);
        if (socket.valid()) {
            connection.socket = std::move(socket);
            connection.remote = endpoint;
            connection.state = Connection::State::Connecting;
            return;
        }
    }
    failConnection(connection, TransportError::PeerUnreachable);
}

void TlsCore::acceptIncoming(Clock::time_point now) {
    for (;;) {
        Endpoint peer;
        Socket socket = acceptConnection(listener_.get(), peer);
        if (!socket.valid()) {
            return;
        }
        auto connection = std::make_unique<Connection>(nextSerial_.fetch_add(1), false);
        connection->socket = std::move(socket);
        connection->remote = peer;
        connection->deadline = now + options_.handshakeTimeout;
        Connection &c = *connection;
        connections_.push_back(std::move(connection));
        startTls(c);
    }
}

void TlsCore::startTls(Connection &connection) {
    connection.ssl = context_->newConnection(connection.initiator);
    if (connection.ssl == nullptr) {
        failConnection(connection, TransportError::InternalError);
        return;
    }
    connection.state = Connection::State::Handshaking;
    continueHandshake(connection);
}

void TlsCore::continueHandshake(Connection &connection) {
    ERR_clear_error();
    const int result = SSL_do_handshake(connection.ssl);
    flushTls(connection);
    if (result == 1) {
        finishHandshake(connection);
        return;
    }
    const int error = SSL_get_error(connection.ssl, result);
    if (error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE) {
        ERR_clear_error();
        flushNet(connection); // lets the peer see our alert
        failConnection(connection, TransportError::AuthenticationFailed);
    }
}

void TlsCore::finishHandshake(Connection &connection) {
    CYT_INSIGHT_SCOPE("TLS/Handshake");
    const unsigned char *alpn = nullptr;
    unsigned int alpnLength = 0;
    SSL_get0_alpn_selected(connection.ssl, &alpn, &alpnLength);
    if (alpn == nullptr || alpnLength != sizeof(kAlpn) - 1 || std::memcmp(alpn, kAlpn, alpnLength) != 0) {
        failConnection(connection, TransportError::AuthenticationFailed);
        return;
    }
    X509 *certificate = SSL_get1_peer_certificate(connection.ssl);
    Result<PeerId> peer = peerIdOfCertificate(certificate);
    X509_free(certificate);
    if (!peer || *peer == localPeerId() || (connection.initiator && *peer != connection.expectedPeer)) {
        failConnection(connection, TransportError::AuthenticationFailed);
        return;
    }
    connection.remotePeer = *peer;
    connection.session = std::make_shared<TlsSession>(localPeerId(), *peer, connection.initiator,
                                                      classifyEndpoint(connection.remote), weak_from_this(),
                                                      queue_, waker_, options_);
    connection.state = Connection::State::AwaitHello;
    if (connection.initiator) {
        connection.session->enqueueHello(); // the acceptor answers once it has decided
    }
}

void TlsCore::registerConnection(Connection &connection, Clock::time_point now) {
    const std::shared_ptr<TlsSession> &session = connection.session;
    const PeerId &peer = connection.remotePeer;
    std::shared_ptr<TlsSession> replaced;
    std::uint64_t cancel = 0;
    GoAwayReason refusal = GoAwayReason::Duplicate;
    bool accepted = false;
    {
        std::lock_guard lock(mutex_);
        const auto attempt = attempts_.find(peer);
        const auto existing = sessions_.find(peer);
        if (shutdown_) {
            refusal = GoAwayReason::ShuttingDown;
        } else if (!connection.initiator && attempt != attempts_.end() && attempt->second.connection != 0 &&
                   localPeerId() < peer) {
            // Both sides are connecting: ours, opened by the smaller id, is the one both keep.
        } else if (existing != sessions_.end() && existing->second->isConnected() &&
                   existing->second->preferred() && !session->preferred()) {
            // A concurrent connection already won. If this was our own attempt, its callers get the
            // winner instead.
            if (connection.initiator && attempt != attempts_.end() &&
                attempt->second.connection == connection.serial) {
                for (Waiter &waiter : attempt->second.waiters) {
                    queue_->post(Lane::Control,
                                 [callback = std::move(waiter.callback), winner = existing->second] {
                                     callback(std::shared_ptr<IPeerSession>(winner));
                                 });
                }
                attempts_.erase(attempt);
            }
        } else {
            accepted = true;
            if (!connection.initiator) {
                session->enqueueHello(); // before the session is reachable, so it goes out first
            }
            if (existing != sessions_.end()) {
                replaced = std::move(existing->second);
                existing->second = session;
            } else {
                sessions_.emplace(peer, session);
            }
            session->markExposed();
            // Observers first, then the connect callbacks: both before any protocol handler.
            queue_->post(Lane::Control, [weak = weak_from_this(), session] {
                if (const std::shared_ptr<TlsCore> self = weak.lock()) {
                    self->notifySessionOpened(session);
                }
            });
            if (attempt != attempts_.end()) {
                for (Waiter &waiter : attempt->second.waiters) {
                    queue_->post(Lane::Control, [callback = std::move(waiter.callback), session] {
                        callback(std::shared_ptr<IPeerSession>(session));
                    });
                }
                if (attempt->second.connection != connection.serial) {
                    cancel = attempt->second.connection;
                }
                attempts_.erase(attempt);
            }
        }
    }

    if (!accepted) {
        session->enqueueGoAway(refusal);
        beginClosing(connection, now);
        return;
    }
    connection.state = Connection::State::Established;
    connection.deadline = Clock::time_point::max();
    connection.lastReceived = now;
    connection.nextPing = now; // a first ping right away measures the RTT
    if (replaced) {
        replaced->closeLocal(TransportError::Disconnected); // a reconnection replaces a stale session
    }
    if (cancel != 0) {
        if (Connection *other = findConnection(cancel);
            other != nullptr && other->state != Connection::State::Established) {
            other->state = Connection::State::Dead; // our own attempt became pointless
        }
    }
}

void TlsCore::failConnection(Connection &connection, TransportError error) {
    if (connection.state == Connection::State::Dead) {
        return;
    }
    if (connection.state == Connection::State::Established) {
        loseConnection(connection, error == TransportError::None ? TransportError::Disconnected : error);
        return;
    }
    if (connection.initiator && error != TransportError::None) {
        // A connection lost before it was established never reached the peer, as far as the caller
        // is concerned.
        failAttempt(connection.expectedPeer, connection.serial,
                    error == TransportError::Disconnected ? TransportError::PeerUnreachable : error);
    }
    connection.state = Connection::State::Dead;
}

void TlsCore::loseConnection(Connection &connection, TransportError reason) {
    if (connection.session) {
        connection.session->closeLocal(reason);
    }
    connection.state = Connection::State::Dead;
}

void TlsCore::beginClosing(Connection &connection, Clock::time_point now) {
    connection.state = Connection::State::Closing;
    connection.deadline = now + kClosingGrace;
}

// ---------------------------------------------------------------------------------------------------
// I/O thread: data
// ---------------------------------------------------------------------------------------------------

void TlsCore::handleEvents(Connection &connection, const PollItem &item, Clock::time_point now) {
    if (connection.state == Connection::State::Connecting) {
        if (item.writable || item.failed) {
            if (pendingError(connection.socket.get()) == 0 && item.writable) {
                startTls(connection);
            } else {
                connection.socket.close();
                tryNextCandidate(connection);
            }
        }
        return;
    }
    if (item.writable) {
        flushNet(connection);
    }
    if ((item.readable || item.failed) && connection.state != Connection::State::Dead) {
        readTransport(connection, now);
    }
}

void TlsCore::readTransport(Connection &connection, Clock::time_point now) {
    bool ended = false;
    std::size_t budget = kReadBudgetPerEvent;
    BIO *input = SSL_get_rbio(connection.ssl);
    while (budget > 0) {
        const IoResult result = receiveSome(connection.socket.get(), ioBuffer_.data(), ioBuffer_.size());
        if (result.status == IoStatus::Ok) {
            BIO_write(input, ioBuffer_.data(), static_cast<int>(result.bytes));
            connection.lastReceived = now;
            budget -= std::min(budget, result.bytes);
            continue;
        }
        ended = result.status != IoStatus::WouldBlock;
        break;
    }
    if (connection.state == Connection::State::Handshaking) {
        continueHandshake(connection);
    }
    if (connection.state == Connection::State::AwaitHello ||
        connection.state == Connection::State::Established ||
        connection.state == Connection::State::Closing) {
        readTls(connection, now);
    }
    if (ended && connection.state != Connection::State::Dead) {
        failConnection(connection, connection.state == Connection::State::Closing
                                       ? TransportError::None
                                       : TransportError::Disconnected);
    }
}

void TlsCore::readTls(Connection &connection, Clock::time_point now) {
    for (;;) {
        ERR_clear_error();
        const int read = SSL_read(connection.ssl, ioBuffer_.data(), static_cast<int>(ioBuffer_.size()));
        if (read > 0) {
            connection.rx.append(
                std::span<const std::uint8_t>(ioBuffer_.data(), static_cast<std::size_t>(read)));
            continue;
        }
        const int error = SSL_get_error(connection.ssl, read);
        if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
            break;
        }
        ERR_clear_error();
        parseFrames(connection, now); // what arrived before the close_notify still counts
        failConnection(connection, connection.state == Connection::State::Closing
                                       ? TransportError::None
                                       : TransportError::Disconnected);
        return;
    }
    flushTls(connection); // SSL_read may have produced handshake or key-update records
    parseFrames(connection, now);
}

void TlsCore::parseFrames(Connection &connection, Clock::time_point now) {
    while (connection.rx.size() >= kFrameHeaderSize) {
        if (connection.state == Connection::State::Dead || connection.state == Connection::State::Closing) {
            connection.rx.clear();
            return;
        }
        const std::uint8_t *header = connection.rx.data();
        const auto type = static_cast<FrameType>(header[0]);
        const std::uint32_t id = getU32(header + 1);
        const std::uint32_t length = getU32(header + 5);
        if (length > kMaxFramePayload) {
            failConnection(connection, TransportError::Disconnected);
            return;
        }
        if (connection.rx.size() < kFrameHeaderSize + length) {
            return;
        }
        const std::span<const std::uint8_t> payload(header + kFrameHeaderSize, length);
        const bool ok = handleFrame(connection, type, id, payload, now);
        connection.rx.consume(kFrameHeaderSize + length);
        if (!ok) {
            if (connection.session && connection.state == Connection::State::Established) {
                connection.session->closeLocal(TransportError::Disconnected);
            }
            failConnection(connection, TransportError::Disconnected);
            return;
        }
    }
}

bool TlsCore::handleFrame(Connection &connection, FrameType type, std::uint32_t id,
                          std::span<const std::uint8_t> payload, Clock::time_point now) {
    if (connection.state == Connection::State::AwaitHello) {
        if (type == FrameType::Hello) {
            if (payload.size() < kHelloPayloadSize || payload[0] != kWireVersion) {
                return false;
            }
            connection.session->setPeerParameters(getU32(payload.data() + 1), getU32(payload.data() + 5));
            registerConnection(connection, now);
            return true;
        }
        if (type == FrameType::GoAway) {
            const bool duplicate =
                payload.size() == 1 && payload[0] == static_cast<std::uint8_t>(GoAwayReason::Duplicate);
            if (connection.initiator && duplicate) {
                supersedeAttempt(connection.expectedPeer, connection.serial);
                connection.state = Connection::State::Dead;
            } else {
                failConnection(connection, TransportError::PeerUnreachable);
            }
            return true;
        }
        return false;
    }

    switch (type) {
    case FrameType::Hello:
        return false;
    case FrameType::Ping:
        if (payload.size() != 8) {
            return false;
        }
        connection.session->enqueuePong(payload);
        return true;
    case FrameType::Pong: {
        if (payload.size() != 8) {
            return false;
        }
        const std::uint64_t sent = getU64(payload.data());
        const std::uint64_t received = steadyNanoseconds(now);
        if (received >= sent) {
            connection.session->recordRtt(static_cast<double>(received - sent) / 1e6);
        }
        return true;
    }
    case FrameType::GoAway:
        loseConnection(connection, TransportError::Disconnected);
        return true;
    default:
        return connection.session->handleFrame(type, id, payload);
    }
}

void TlsCore::pump(Connection &connection, Clock::time_point now) {
    if (connection.state != Connection::State::AwaitHello &&
        connection.state != Connection::State::Established &&
        connection.state != Connection::State::Closing) {
        flushNet(connection);
        return;
    }
    if (connection.state == Connection::State::Established && connection.session->isClosed()) {
        beginClosing(connection, now); // closed locally: send the GoAway, then drop the connection
    }
    while (connection.netOut.size() < kNetHighWater &&
           connection.session->takeOutbound(connection.plain, kTlsRecordBudget)) {
        ERR_clear_error();
        const int written =
            SSL_write(connection.ssl, connection.plain.data(), static_cast<int>(connection.plain.size()));
        connection.plain.clear();
        if (written <= 0) {
            ERR_clear_error();
            failConnection(connection, TransportError::Disconnected);
            return;
        }
        flushTls(connection);
    }
    if (connection.state == Connection::State::Closing && !connection.session->hasOutbound()) {
        if (!connection.shutdownSent) {
            ERR_clear_error();
            SSL_shutdown(connection.ssl);
            ERR_clear_error();
            flushTls(connection);
            connection.shutdownSent = true;
        }
        flushNet(connection);
        if (connection.netOut.empty()) {
            connection.state = Connection::State::Dead;
        }
        return;
    }
    flushNet(connection);
}

void TlsCore::flushTls(Connection &connection) {
    BIO *output = SSL_get_wbio(connection.ssl);
    for (;;) {
        const std::size_t pending = BIO_ctrl_pending(output);
        if (pending == 0) {
            return;
        }
        const int chunk = static_cast<int>(std::min(pending, ioBuffer_.size()));
        const int read = BIO_read(output, ioBuffer_.data(), chunk);
        if (read <= 0) {
            return;
        }
        connection.netOut.append(
            std::span<const std::uint8_t>(ioBuffer_.data(), static_cast<std::size_t>(read)));
    }
}

void TlsCore::flushNet(Connection &connection) {
    while (!connection.netOut.empty() && connection.socket.valid() &&
           connection.state != Connection::State::Dead) {
        const IoResult result =
            sendSome(connection.socket.get(), connection.netOut.data(), connection.netOut.size());
        if (result.status == IoStatus::Ok) {
            connection.netOut.consume(result.bytes);
            continue;
        }
        if (result.status != IoStatus::WouldBlock) {
            connection.netOut.clear();
            failConnection(connection, connection.state == Connection::State::Closing
                                           ? TransportError::None
                                           : TransportError::Disconnected);
        }
        return;
    }
}

} // namespace cytransport::tls::detail
