#include "UdpCore.hpp"
#include "../common/Insight.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <optional>
#include <utility>

namespace cytransport::udp::detail {

namespace {

constexpr std::size_t kReceiveBufferSize = 64 * 1024;
constexpr std::size_t kReceiveBudget = 512;    // datagrams per socket and wake-up: fairness
constexpr std::size_t kMaxPacketsPerPump = 64; // per connection and loop iteration
constexpr Clock::duration kClosingGrace = std::chrono::seconds{1};
constexpr Clock::duration kInitialRetry = std::chrono::milliseconds{250};
constexpr Clock::duration kMaxRetry = std::chrono::seconds{2};
constexpr Clock::duration kDuplicateRetry = std::chrono::milliseconds{500};
constexpr Clock::duration kIntroduceRetry = std::chrono::milliseconds{500};
constexpr Clock::duration kIntroductionLifetime = std::chrono::seconds{30};
constexpr int kPunchPackets = 3;
constexpr Clock::duration kCookieRotation = std::chrono::minutes{2};
constexpr Clock::duration kCookieLifetime = std::chrono::seconds{100};
constexpr Clock::duration kMetricsInterval = std::chrono::milliseconds{10};
constexpr Clock::duration kCloseRepeatInterval = std::chrono::milliseconds{100};
constexpr int kMaxPollTimeoutMs = 1000;
constexpr std::size_t kSimulatedHeaderOverhead = 28; // IPv4 and UDP headers, for the bandwidth cap

crypto::Key keyOf(const PeerId &peer) noexcept {
    crypto::Key key{};
    std::memcpy(key.data(), peer.bytes().data(), key.size());
    return key;
}

PeerId peerOf(const crypto::Key &key) noexcept {
    PeerId::Bytes bytes{};
    std::memcpy(bytes.data(), key.data(), bytes.size());
    return PeerId{bytes};
}

template <class T>
T clampTo(std::size_t value) noexcept {
    return value > std::numeric_limits<T>::max() ? std::numeric_limits<T>::max() : static_cast<T>(value);
}

CloseReason wireReason(TransportError reason) noexcept {
    switch (reason) {
    case TransportError::ShuttingDown:
        return CloseReason::ShuttingDown;
    case TransportError::Timeout:
        return CloseReason::Timeout;
    default:
        return CloseReason::Closed;
    }
}

} // namespace

/// One peer association: the handshake, then the keys and the reliability layer. Owned and used by
/// the I/O thread only.
struct UdpCore::Connection {
    enum class State : std::uint8_t {
        Resolving,   ///< initiator: waiting for the resolver thread
        Introducing, ///< initiator: waiting for the rendezvous server to introduce the peer
        Handshaking, ///< initiator: initiation sent, waiting for the response
        Established, ///< the session is exposed
        Closing,     ///< a Close was sent; late packets are answered with another Close
        Dead,        ///< to be removed
    };

    Connection(std::uint64_t serialNumber, bool isInitiator) : serial(serialNumber), initiator(isInitiator) {}
    ~Connection() { crypto::secureZero(&keys, sizeof(keys)); }
    Connection(const Connection &) = delete;
    Connection &operator=(const Connection &) = delete;

    const std::uint64_t serial;
    const bool initiator;
    State state{State::Resolving};
    PeerId expectedPeer; // initiator: the pinned identity
    PeerId remotePeer;
    std::uint32_t localIndex{0};
    std::uint32_t remoteIndex{0};
    Path path;
    std::vector<Endpoint> candidates;
    std::size_t nextCandidate{0};
    SocketEntry *preferredSocket{nullptr}; // hole punching: the socket the server saw us on
    std::size_t localMaxPacket{0};         // the largest packet this side announces
    Clock::time_point relayDeadline{Clock::time_point::max()};

    // Initiator handshake
    std::unique_ptr<noise::Initiator> noise;
    std::vector<std::uint8_t> initiation;
    crypto::Mac mac1{};
    bool haveCookie{false};
    crypto::Mac cookie{};
    Clock::time_point cookieTime{};
    Clock::time_point lastInitiationSent{};
    Clock::time_point nextRetry{};
    Clock::duration retryInterval{kInitialRetry};

    // Established
    noise::TransportKeys keys{};
    ReplayWindow replay;
    std::uint64_t largestNumber{0}; // highest authenticated packet number received
    std::unique_ptr<Transport> transport;
    std::shared_ptr<UdpSession> session;
    Clock::time_point lastReceived{};
    Clock::time_point nextKeepAlive{};
    Clock::time_point lastMetrics{};
    Clock::time_point lastCloseSent{};
    // Responder: when the response was last sent. The initiator answers it at once, which gives the
    // responder its first RTT sample.
    Clock::time_point responseSent{};
    bool awaitingFirstPacket{false};
    Clock::time_point deadline{Clock::time_point::max()};
    std::uint16_t nextFragmentId{0};
    DatagramAssembler assembler;
};

/// Forwards what the transport delivers to the session.
class UdpCore::Sink final : public TransportSink {
public:
    Sink(UdpCore &core, Connection &connection, Clock::time_point now)
        : core_(core), connection_(connection), session_(*connection.session), now_(now) {}

    void streamOpened(std::uint32_t id, StreamPriority priority, std::string_view protocolId) override {
        session_.remoteStreamOpened(id, priority, protocolId);
    }
    void streamData(std::uint32_t id, std::span<const std::uint8_t> data) override {
        session_.remoteStreamData(id, data);
    }
    void streamEnded(std::uint32_t id, TransportError reason) override {
        session_.remoteStreamEnded(id, reason);
    }
    void streamCredit(std::uint32_t id, std::uint64_t bytes) override {
        session_.remoteStreamCredit(id, bytes);
    }
    void datagram(std::uint8_t channel, std::span<const std::uint8_t> payload) override {
        session_.receiveDatagram(channel, payload);
    }
    void closed(CloseReason /*reason*/) override { peerClosed = true; }
    bool extension(FrameType type, std::span<const std::uint8_t> payload) override {
        if (type == FrameType::Fragment) {
            return core_.onFragment(connection_, payload, now_);
        }
        // Rendezvous and relay frames may send through this very transport: handled once it returns.
        core_.pending_.push_back(PendingFrame{connection_.serial, type,
                                              std::vector<std::uint8_t>(payload.begin(), payload.end())});
        return true;
    }

    bool peerClosed{false};

private:
    UdpCore &core_;
    Connection &connection_;
    UdpSession &session_;
    Clock::time_point now_;
};

UdpCore::UdpCore(const UdpOptions &options, const noise::KeyPair &identity)
    : options_(options), identity_(identity), localId_(peerOf(identity.publicKey)),
      encrypted_(options.security == UdpSecurity::Encrypted), ownMac1Key_(mac1Key(identity.publicKey)),
      ownCookieKey_(cookieKey(identity.publicKey)), queue_(std::make_shared<DispatchQueue>()),
      waker_(std::make_shared<Waker>()), simulator_(options.networkSim) {}

UdpCore::~UdpCore() {
    shutdown();
}

Status UdpCore::start() {
    net_ = std::make_unique<NetLibrary>();
    if (!net_->ok() || !waker_->open()) {
        return TransportError::InternalError;
    }
    if (!crypto::randomBytes(cookieSecrets_[0]) || !crypto::randomBytes(cookieSecrets_[1])) {
        return TransportError::InternalError;
    }
    cookieRotation_ = Clock::now() + kCookieRotation;
    receiveBuffer_.resize(kReceiveBufferSize);
    dispatchThread_ = std::thread([queue = queue_] { queue->run(); });
    ioThread_ = std::thread([this] { ioLoop(); });
    if (!options_.rendezvousAddress.empty()) {
        // Registering is having a session with the server: peers can be introduced to us from now on.
        ConnectOptions server;
        server.peer = options_.rendezvousPeer;
        server.address = options_.rendezvousAddress;
        (void)connect(server, [](const Result<std::shared_ptr<IPeerSession>> &) {});
    }
    return {};
}

// ---------------------------------------------------------------------------------------------------
// Protocol handlers and observers
// ---------------------------------------------------------------------------------------------------

Status UdpCore::registerProtocolHandler(std::string_view protocolId, ProtocolHandler handler) {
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

void UdpCore::unregisterProtocolHandler(std::string_view protocolId) {
    HandlerMap::node_type removed; // destroyed after the lock is released
    std::lock_guard lock(mutex_);
    if (const auto it = handlers_.find(protocolId); it != handlers_.end()) {
        removed = handlers_.extract(it);
    }
}

std::shared_ptr<const ProtocolHandler> UdpCore::findProtocolHandler(std::string_view protocolId) const {
    std::lock_guard lock(mutex_);
    const auto it = handlers_.find(protocolId);
    return it != handlers_.end() ? it->second : nullptr;
}

void UdpCore::addSessionObserver(std::weak_ptr<ISessionObserver> observer) {
    std::lock_guard lock(mutex_);
    if (!shutdown_) {
        observers_.push_back(std::move(observer));
    }
}

std::vector<std::shared_ptr<ISessionObserver>> UdpCore::lockObservers() {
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

void UdpCore::notifySessionOpened(const std::shared_ptr<UdpSession> &session) {
    const std::shared_ptr<IPeerSession> handle = session;
    for (const std::shared_ptr<ISessionObserver> &observer : lockObservers()) {
        observer->onSessionOpened(handle);
    }
}

void UdpCore::notifySessionClosed(const std::shared_ptr<UdpSession> &session, TransportError reason) {
    const std::shared_ptr<IPeerSession> handle = session;
    for (const std::shared_ptr<ISessionObserver> &observer : lockObservers()) {
        observer->onSessionClosed(handle, reason);
    }
}

// ---------------------------------------------------------------------------------------------------
// Listening and connecting (application threads)
// ---------------------------------------------------------------------------------------------------

Status UdpCore::listen(std::string_view address) {
    const bool byDefault = address.empty();
    const std::string requested(byDefault ? std::string_view("[::]:0") : address);
    {
        std::lock_guard lock(mutex_);
        if (shutdown_) {
            return TransportError::ShuttingDown;
        }
        if (!listenRequest_.empty() && listenRequest_ == requested) {
            return {}; // already listening there
        }
    }
    const auto open = [this](std::string_view text) -> Result<Socket> {
        const std::optional<HostPort> hostPort = splitHostPort(text);
        if (!hostPort) {
            return TransportError::InvalidArgument;
        }
        const std::vector<Endpoint> endpoints = numericEndpoints(*hostPort);
        if (endpoints.empty()) {
            return TransportError::InvalidArgument; // listen() takes a numeric address
        }
        return openUdpSocket(endpoints.front(), options_.socketBufferSize);
    };
    Result<Socket> socket = open(requested);
    if (!socket && byDefault) {
        socket = open("0.0.0.0:0"); // no IPv6 on this host
    }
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

void UdpCore::stopListening() {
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

std::string UdpCore::listeningAddress() const {
    std::lock_guard lock(mutex_);
    return listeningAddress_;
}

Status UdpCore::connect(const ConnectOptions &options, ConnectCallback callback) {
    CYT_INSIGHT_SCOPE("UDP/Connect");
    if (!callback || options.peer.isNull() || options.peer == localId_) {
        return TransportError::InvalidArgument;
    }
    const std::optional<HostPort> hostPort = splitHostPort(options.address);
    if (!encrypted_ && hostPort) {
        // Without encryption, only peers on this host or a private network.
        for (const Endpoint &endpoint : numericEndpoints(*hostPort)) {
            if (classifyEndpoint(endpoint) == ConnectionMode::DirectWAN_P2P) {
                return TransportError::InvalidArgument;
            }
        }
    }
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
        const bool viaServer = options.address.empty() && !options_.rendezvousAddress.empty();
        std::optional<HostPort> target = hostPort;
        if (viaServer && options.peer == options_.rendezvousPeer) {
            target = splitHostPort(options_.rendezvousAddress); // the server itself
        }
        const bool introduced = viaServer && options.peer != options_.rendezvousPeer;
        if (!target && !introduced) {
            return TransportError::InvalidArgument;
        }
        const auto [it, created] = attempts_.try_emplace(options.peer);
        it->second.waiters.push_back(Waiter{std::move(callback), deadline});
        if (created) {
            it->second.connection = nextSerial_.fetch_add(1);
            connectRequests_.push_back(
                ConnectRequest{options.peer, target.value_or(HostPort{}), it->second.connection, introduced});
        }
        if (introduced) {
            // The introduction needs the session with the server: (re)establish it if it is gone.
            const auto server = sessions_.find(options_.rendezvousPeer);
            const bool connected = server != sessions_.end() && server->second->isConnected();
            if (const std::optional<HostPort> serverAddress = splitHostPort(options_.rendezvousAddress);
                !connected && serverAddress) {
                const auto [serverAttempt, fresh] = attempts_.try_emplace(options_.rendezvousPeer);
                serverAttempt->second.waiters.push_back(
                    Waiter{[](const Result<std::shared_ptr<IPeerSession>> &) {}, deadline});
                if (fresh) {
                    serverAttempt->second.connection = nextSerial_.fetch_add(1);
                    connectRequests_.push_back(ConnectRequest{options_.rendezvousPeer, *serverAddress,
                                                              serverAttempt->second.connection, false});
                }
            }
        }
    }
    waker_->wake();
    return {};
}

std::shared_ptr<IPeerSession> UdpCore::findSession(const PeerId &peer) const {
    std::lock_guard lock(mutex_);
    const auto it = sessions_.find(peer);
    if (it == sessions_.end() || !it->second->isConnected()) {
        return nullptr;
    }
    return it->second;
}

void UdpCore::setNetworkSim(const NetworkSimConfig &config) {
    simulator_.configure(config);
    waker_->wake();
}

NetworkSimConfig UdpCore::networkSim() const {
    return simulator_.config();
}

void UdpCore::sessionClosed(const std::shared_ptr<UdpSession> &session, TransportError reason) {
    std::lock_guard lock(mutex_);
    if (const auto it = sessions_.find(session->remotePeerId());
        it != sessions_.end() && it->second == session) {
        sessions_.erase(it);
    }
    queue_->post(Lane::Control, [weak = weak_from_this(), session, reason] {
        if (const std::shared_ptr<UdpCore> self = weak.lock()) {
            self->notifySessionClosed(session, reason);
        }
    });
}

void UdpCore::failAttempt(const PeerId &peer, std::uint64_t serial, TransportError error) {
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

bool UdpCore::supersedeAttempt(const PeerId &peer, std::uint64_t serial) {
    std::lock_guard lock(mutex_);
    const auto it = attempts_.find(peer);
    if (it == attempts_.end() || it->second.connection != serial) {
        return true; // satisfied, cancelled or superseded meanwhile
    }
    if (const auto existing = sessions_.find(peer);
        existing != sessions_.end() && existing->second->isConnected()) {
        for (Waiter &waiter : it->second.waiters) {
            queue_->post(Lane::Control, [callback = std::move(waiter.callback), session = existing->second] {
                callback(std::shared_ptr<IPeerSession>(session));
            });
        }
        attempts_.erase(it);
        return true;
    }
    // The peer is establishing the session it initiated itself. That attempt may fail (we do not
    // listen, or it has a wrong address for us): keep ours and try again shortly. Once the peer's
    // session is established, accepting it cancels this attempt.
    return false;
}

// ---------------------------------------------------------------------------------------------------
// Shutdown
// ---------------------------------------------------------------------------------------------------

void UdpCore::shutdown() {
    if (shutdownStarted_.exchange(true)) {
        return;
    }
    std::vector<std::shared_ptr<UdpSession>> sessions;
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
    // Queues the onClosed of every stream and the observer notifications.
    for (const std::shared_ptr<UdpSession> &session : sessions) {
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

void UdpCore::ioLoop() {
    for (;;) {
        Clock::time_point now = Clock::now();
        if (!processRequests(now)) {
            break;
        }
        processResolved(now);
        now = Clock::now();
        processTimers(now);
        for (const std::unique_ptr<Connection> &connection : connections_) {
            pump(*connection, now);
        }
        flushDelayed(now);
        reap();

        pollItems_.clear();
        pollItems_.push_back(PollItem{waker_->fd()});
        for (const std::unique_ptr<SocketEntry> &socket : sockets_) {
            pollItems_.push_back(PollItem{socket->socket.get()});
        }
        if (!pollReadable(pollItems_, pollTimeout(Clock::now()))) {
            std::this_thread::sleep_for(std::chrono::milliseconds{1}); // an unexpected error: do not spin
            continue;
        }
        now = Clock::now();
        if (pollItems_[0].readable) {
            waker_->drain();
        }
        const std::size_t polledSockets = pollItems_.size() - 1;
        for (std::size_t i = 0; i < polledSockets && i < sockets_.size(); ++i) {
            if (pollItems_[i + 1].readable) {
                readSocket(*sockets_[i], now);
            }
        }
        reap();
    }

    // Stopping: tell the peers, once and without delay, then drop everything.
    const Clock::time_point now = Clock::now();
    for (const std::unique_ptr<Connection> &connection : connections_) {
        if ((connection->state == Connection::State::Established ||
             connection->state == Connection::State::Closing) &&
            connection->transport && connection->path.usable()) {
            sendClose(*connection, CloseReason::ShuttingDown, now, true);
            sendClose(*connection, CloseReason::ShuttingDown, now, true);
        }
        if (connection->session) {
            connection->session->closeLocal(TransportError::ShuttingDown);
        }
    }
    connections_.clear();
    byIndex_.clear();
    delayed_.clear();
    sockets_.clear();
}

bool UdpCore::processRequests(Clock::time_point now) {
    std::vector<ConnectRequest> requests;
    Socket newListener;
    bool closeListener = false;
    {
        std::lock_guard lock(mutex_);
        if (stopIo_) {
            return false;
        }
        requests.swap(connectRequests_);
        newListener = std::move(pendingListener_);
        closeListener = std::exchange(closeListener_, false);
    }
    if (closeListener || newListener.valid()) {
        // The previous listening socket stops accepting; it lives on while sessions use it.
        if (SocketEntry *previous = listeningSocket()) {
            previous->listening = false;
        }
    }
    if (newListener.valid()) {
        auto entry = std::make_unique<SocketEntry>();
        entry->id = nextSocketId_++;
        if (const std::optional<Endpoint> bound = localEndpoint(newListener.get())) {
            entry->ipv6 = isIpv6(*bound);
            entry->unspecified = isUnspecified(*bound);
            entry->localMode = classifyEndpoint(*bound);
        }
        entry->socket = std::move(newListener);
        entry->listening = true;
        sockets_.push_back(std::move(entry));
    }
    for (const ConnectRequest &request : requests) {
        startOutgoing(request, now);
    }
    return true;
}

void UdpCore::processResolved(Clock::time_point now) {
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
        if (!encrypted_) {
            std::erase_if(connection->candidates, [](const Endpoint &endpoint) {
                return classifyEndpoint(endpoint) == ConnectionMode::DirectWAN_P2P;
            });
        }
        beginHandshake(*connection, now);
    }
}

void UdpCore::processTimers(Clock::time_point now) {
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

    std::erase_if(introduced_, [now](const auto &entry) { return entry.second <= now; });

    if (now >= cookieRotation_) {
        cookieSecrets_[1] = cookieSecrets_[0];
        if (!crypto::randomBytes(cookieSecrets_[0])) {
            cookieSecrets_[0] = crypto::hash(cookieSecrets_[1]); // still unpredictable to a peer
        }
        cookieRotation_ = now + kCookieRotation;
    }

    for (const std::unique_ptr<Connection> &connection : connections_) {
        Connection &c = *connection;
        switch (c.state) {
        case Connection::State::Introducing:
            if (now >= c.nextRetry) {
                if (Connection *server = rendezvousConnection()) {
                    std::array<std::uint8_t, 1 + 32> introduce{};
                    introduce[0] = static_cast<std::uint8_t>(FrameType::Introduce);
                    std::memcpy(introduce.data() + 1, c.expectedPeer.bytes().data(), 32);
                    sendFrame(*server, introduce, now);
                }
                c.nextRetry = now + kIntroduceRetry;
            }
            break;
        case Connection::State::Handshaking:
            if (!c.path.relayed() && now >= c.relayDeadline) {
                beginRelayedHandshake(c, now); // hole punching did not work in time
                break;
            }
            if (now >= c.nextRetry) {
                if (c.candidates.size() > 1 && !c.path.relayed()) {
                    ++c.nextCandidate;
                    selectCandidate(c);
                    if (c.state == Connection::State::Dead) {
                        break;
                    }
                }
                sendInitiation(c, now);
                c.retryInterval = std::min(c.retryInterval * 2, kMaxRetry);
                c.nextRetry = now + c.retryInterval;
            }
            break;
        case Connection::State::Established:
            if (now - c.lastReceived > options_.idleTimeout) {
                c.session->closeLocal(TransportError::Timeout);
                sendClose(c, CloseReason::Timeout, now);
                c.state = Connection::State::Dead;
                break;
            }
            if (now - c.lastReceived >= options_.keepAliveInterval && now >= c.nextKeepAlive) {
                c.transport->queuePing();
                c.nextKeepAlive = now + options_.keepAliveInterval;
            }
            c.transport->onTimeout(now);
            break;
        case Connection::State::Closing:
            if (now >= c.deadline) {
                c.state = Connection::State::Dead;
            }
            break;
        default:
            break;
        }
    }
}

int UdpCore::pollTimeout(Clock::time_point now) {
    Clock::time_point next = now + std::chrono::milliseconds{kMaxPollTimeoutMs};
    {
        std::lock_guard lock(mutex_);
        for (const auto &entry : attempts_) {
            for (const Waiter &waiter : entry.second.waiters) {
                next = std::min(next, waiter.deadline);
            }
        }
    }
    next = std::min(next, cookieRotation_);
    for (const std::unique_ptr<Connection> &connection : connections_) {
        const Connection &c = *connection;
        switch (c.state) {
        case Connection::State::Introducing:
            next = std::min(next, c.nextRetry);
            break;
        case Connection::State::Handshaking:
            next = std::min({next, c.nextRetry, c.relayDeadline});
            break;
        case Connection::State::Established:
            next = std::min(next, c.transport->nextTimeout(now));
            next = std::min(next, c.lastReceived + options_.idleTimeout);
            next = std::min(next, std::max(c.lastReceived + options_.keepAliveInterval, c.nextKeepAlive));
            if (c.session->hasOutbound()) {
                next = now;
            }
            break;
        case Connection::State::Closing:
            next = std::min(next, c.deadline);
            break;
        case Connection::State::Dead:
            next = now;
            break;
        default:
            break;
        }
    }
    if (!delayed_.empty()) {
        next = std::min(next, delayed_.begin()->first);
    }
    if (next <= now) {
        return 0;
    }
    const auto wait = std::chrono::duration_cast<std::chrono::microseconds>(next - now).count();
    return static_cast<int>(std::min<long long>((wait + 999) / 1000, kMaxPollTimeoutMs));
}

void UdpCore::readSocket(SocketEntry &socket, Clock::time_point now) {
    for (std::size_t n = 0; n < kReceiveBudget; ++n) {
        Endpoint from;
        const IoResult result =
            receiveFrom(socket.socket.get(), receiveBuffer_.data(), receiveBuffer_.size(), from);
        if (result.status != IoStatus::Ok) {
            return;
        }
        const std::span<const std::uint8_t> packet(receiveBuffer_.data(), result.bytes);
        Path path;
        path.socket = &socket;
        path.remote = from;
        dispatch(path, packet, now);
    }
}

void UdpCore::dispatch(const Path &path, std::span<const std::uint8_t> packet, Clock::time_point now) {
    CYT_INSIGHT_SCOPE("UDP/DispatchPacket");
    if (packet.empty()) {
        return;
    }
    switch (static_cast<PacketType>(packet[0])) {
    case PacketType::Initiation:
        handleInitiation(path, packet, now);
        break;
    case PacketType::Response:
        handleResponse(path, packet, now);
        break;
    case PacketType::CookieReply:
        handleCookieReply(path, packet, now);
        break;
    case PacketType::Reject:
        handleReject(path, packet, now);
        break;
    case PacketType::Data:
    case PacketType::PlainData:
        handleData(path, packet, now);
        break;
    default:
        break; // a Punch, or not ours
    }
}

bool UdpCore::samePath(const Path &a, const Path &b) {
    if (a.relayed() || b.relayed()) {
        return a.relay == b.relay && a.relayPeer == b.relayPeer;
    }
    return a.socket == b.socket && sameEndpoint(a.remote, b.remote);
}

UdpCore::Connection *UdpCore::findConnection(std::uint64_t serial) {
    for (const std::unique_ptr<Connection> &connection : connections_) {
        if (connection->serial == serial) {
            return connection.get();
        }
    }
    return nullptr;
}

UdpCore::SocketEntry *UdpCore::findSocket(std::uint64_t id) {
    for (const std::unique_ptr<SocketEntry> &socket : sockets_) {
        if (socket->id == id) {
            return socket.get();
        }
    }
    return nullptr;
}

UdpCore::SocketEntry *UdpCore::listeningSocket() {
    for (const std::unique_ptr<SocketEntry> &socket : sockets_) {
        if (socket->listening) {
            return socket.get();
        }
    }
    return nullptr;
}

UdpCore::SocketEntry *UdpCore::socketFor(const Endpoint &destination) {
    const Endpoint plain = normalize(destination);
    const bool toIpv6 = isIpv6(plain);
    const bool toLoopback = classifyEndpoint(plain) == ConnectionMode::Loopback;
    const auto usable = [&](const SocketEntry &socket) {
        if (toIpv6 && !socket.ipv6) {
            return false;
        }
        // A socket bound to one address can only reach destinations on the same side of the host.
        return socket.unspecified || ((socket.localMode == ConnectionMode::Loopback) == toLoopback);
    };
    // A listening backend sends from its listening socket: peers see one address per backend.
    if (SocketEntry *listening = listeningSocket(); listening != nullptr && usable(*listening)) {
        return listening;
    }
    for (const std::unique_ptr<SocketEntry> &socket : sockets_) {
        if (socket->client && usable(*socket)) {
            return socket.get();
        }
    }
    for (const std::string_view any : {std::string_view("[::]:0"), std::string_view("0.0.0.0:0")}) {
        const std::optional<HostPort> hostPort = splitHostPort(any);
        const std::vector<Endpoint> endpoints =
            hostPort ? numericEndpoints(*hostPort) : std::vector<Endpoint>{};
        if (endpoints.empty()) {
            continue;
        }
        Result<Socket> opened = openUdpSocket(endpoints.front(), options_.socketBufferSize);
        if (!opened) {
            continue;
        }
        auto entry = std::make_unique<SocketEntry>();
        entry->id = nextSocketId_++;
        entry->ipv6 = isIpv6(endpoints.front());
        entry->unspecified = true;
        entry->client = true;
        entry->socket = std::move(*opened);
        if (!usable(*entry)) {
            continue;
        }
        sockets_.push_back(std::move(entry));
        return sockets_.back().get();
    }
    return nullptr;
}

std::uint32_t UdpCore::allocateIndex() {
    for (;;) {
        std::array<std::uint8_t, 4> random{};
        if (!crypto::randomBytes(random)) {
            random = {static_cast<std::uint8_t>(nextSocketId_), 1, 2, 3}; // never reached in practice
        }
        const std::uint32_t index = getU32(random.data());
        if (index != 0 && !byIndex_.contains(index)) {
            return index;
        }
    }
}

void UdpCore::reap() {
    std::vector<std::shared_ptr<UdpSession>> orphans;
    std::erase_if(connections_, [&](const std::unique_ptr<Connection> &connection) {
        if (connection->state != Connection::State::Dead) {
            return false;
        }
        if (const auto it = byIndex_.find(connection->localIndex);
            it != byIndex_.end() && it->second == connection.get()) {
            byIndex_.erase(it);
        }
        if (connection->session) {
            orphans.push_back(connection->session);
        }
        return true;
    });
    // A session whose connection is gone ends now; one that was never exposed ends silently.
    for (const std::shared_ptr<UdpSession> &session : orphans) {
        session->closeLocal(TransportError::Disconnected);
    }

    for (const std::unique_ptr<SocketEntry> &socket : sockets_) {
        socket->users = 0;
    }
    for (const std::unique_ptr<Connection> &connection : connections_) {
        if (connection->path.socket != nullptr) {
            ++connection->path.socket->users;
        }
        if (connection->preferredSocket != nullptr) {
            ++connection->preferredSocket->users;
        }
    }
    std::erase_if(sockets_, [](const std::unique_ptr<SocketEntry> &socket) {
        return !socket->listening && !socket->client && socket->users == 0;
    });
}

void UdpCore::resolverLoop() {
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

// ---------------------------------------------------------------------------------------------------
// I/O thread: sending
// ---------------------------------------------------------------------------------------------------

void UdpCore::sendRaw(SocketEntry &socket, const Endpoint &to, std::span<const std::uint8_t> bytes,
                      Clock::time_point now, bool bypassSimulator) {
    if (!bypassSimulator && simulator_.active()) {
        const NetworkSimulator::Plan plan =
            simulator_.planDatagram(bytes.size() + kSimulatedHeaderOverhead, now);
        for (std::size_t copy = 0; copy < plan.copies; ++copy) {
            delayed_.emplace(
                plan.at[copy],
                DelayedPacket{socket.id, to, std::vector<std::uint8_t>(bytes.begin(), bytes.end())});
        }
        return;
    }
    // A full socket buffer drops the packet, as the network would: recovery is the transport's job.
    (void)sendTo(socket.socket.get(), bytes.data(), bytes.size(), to);
}

void UdpCore::sendRaw(const Path &path, std::span<const std::uint8_t> bytes, Clock::time_point now,
                      bool bypassSimulator) {
    if (path.relayed()) {
        relayOut(path, bytes, now, bypassSimulator);
    } else if (path.socket != nullptr) {
        sendRaw(*path.socket, path.remote, bytes, now, bypassSimulator);
    }
}

void UdpCore::flushDelayed(Clock::time_point now) {
    while (!delayed_.empty() && delayed_.begin()->first <= now) {
        auto node = delayed_.extract(delayed_.begin());
        const DelayedPacket &packet = node.mapped();
        if (SocketEntry *socket = findSocket(packet.socket)) {
            (void)sendTo(socket->socket.get(), packet.bytes.data(), packet.bytes.size(), packet.to);
        }
    }
}

void UdpCore::sendFrames(Connection &connection, std::uint64_t number, std::span<const std::uint8_t> frames,
                         Clock::time_point now, bool bypassSimulator) {
    packet_.resize(kDataHeaderSize + frames.size() + (encrypted_ ? crypto::kTagSize : 0));
    packet_[0] = static_cast<std::uint8_t>(encrypted_ ? PacketType::Data : PacketType::PlainData);
    putU32(packet_.data() + 1, connection.remoteIndex);
    putU64(packet_.data() + 5, number);
    if (encrypted_) {
        crypto::aeadSeal(connection.keys.send, crypto::counterNonce(number),
                         std::span<const std::uint8_t>(packet_.data(), kDataHeaderSize), frames,
                         packet_.data() + kDataHeaderSize);
    } else if (!frames.empty()) {
        std::memcpy(packet_.data() + kDataHeaderSize, frames.data(), frames.size());
    }
    sendRaw(connection.path, packet_, now, bypassSimulator);
}

void UdpCore::sendClose(Connection &connection, CloseReason reason, Clock::time_point now,
                        bool bypassSimulator) {
    if (!connection.transport || !connection.path.usable()) {
        return;
    }
    std::uint64_t number = 0;
    connection.transport->buildClose(reason, frames_, number);
    sendFrames(connection, number, frames_, now, bypassSimulator);
    connection.lastCloseSent = now;
}

void UdpCore::pump(Connection &connection, Clock::time_point now) {
    CYT_INSIGHT_SCOPE("UDP/Pump");
    if (connection.state != Connection::State::Established) {
        return;
    }
    if (connection.session->isClosed()) {
        beginClosing(connection, now); // closed locally: tell the peer, then drop the connection
        return;
    }
    Transport &transport = *connection.transport;

    connection.session->takeCommands(commands_);
    for (StreamCommand &command : commands_) {
        switch (command.kind) {
        case StreamCommand::Kind::Open:
            transport.openStream(
                command.id, static_cast<StreamPriority>(command.code),
                std::string_view(reinterpret_cast<const char *>(command.bytes.data()), command.bytes.size()));
            break;
        case StreamCommand::Kind::Data:
            transport.appendData(command.id, std::move(command.bytes));
            break;
        case StreamCommand::Kind::Close:
            transport.finishStream(command.id);
            break;
        case StreamCommand::Kind::Reset:
            transport.resetStream(command.id, static_cast<ResetCode>(command.code));
            break;
        case StreamCommand::Kind::Credit:
            transport.addCredit(command.id, command.amount);
            break;
        }
    }
    commands_.clear();

    // Datagrams first, each in a packet of its own: nothing a stream does can hold them back.
    sendDatagrams(connection, now);

    std::uint64_t number = 0;
    for (std::size_t sent = 0; sent < kMaxPacketsPerPump && transport.buildPacket(frames_, number, now);
         ++sent) {
        sendFrames(connection, number, frames_, now);
    }

    if (now - connection.lastMetrics >= kMetricsInterval) {
        connection.session->publishMetrics(transport.stats());
        connection.lastMetrics = now;
    }
}

void UdpCore::sendDatagrams(Connection &connection, Clock::time_point now) {
    Transport &transport = *connection.transport;
    std::uint64_t number = 0;
    connection.session->takeDatagrams(datagrams_);
    std::size_t offset = 0;
    while (offset + 3 <= datagrams_.size()) {
        const std::uint8_t channel = datagrams_[offset];
        const std::size_t size = getU16(datagrams_.data() + offset + 1);
        const std::span<const std::uint8_t> payload(datagrams_.data() + offset + 3, size);
        offset += 3 + size;
        if (size <= transport.maxDatagramPayload()) {
            transport.buildDatagram(channel, payload, frames_, number, now);
            sendFrames(connection, number, frames_, now);
            continue;
        }
        // Too large for one packet: fragments, back to back, all or nothing at the receiver.
        const std::size_t room = transport.frameBudget() - kFragmentHeaderSize;
        const std::size_t count = (size + room - 1) / room;
        if (count > 255) {
            continue; // cannot happen within kMaxDatagramSize and kMinPacketSize
        }
        const std::uint16_t id = connection.nextFragmentId++;
        for (std::size_t index = 0; index < count; ++index) {
            const std::span<const std::uint8_t> part =
                payload.subspan(index * room, std::min(room, size - index * room));
            fragment_.resize(kFragmentHeaderSize + part.size());
            fragment_[0] = static_cast<std::uint8_t>(FrameType::Fragment);
            fragment_[1] = channel;
            putU16(fragment_.data() + 2, id);
            fragment_[4] = static_cast<std::uint8_t>(index);
            fragment_[5] = static_cast<std::uint8_t>(count);
            std::memcpy(fragment_.data() + kFragmentHeaderSize, part.data(), part.size());
            transport.buildUnreliable(fragment_, frames_, number, now);
            sendFrames(connection, number, frames_, now);
        }
    }
}

// ---------------------------------------------------------------------------------------------------
// I/O thread: handshake, initiator side
// ---------------------------------------------------------------------------------------------------

std::uint64_t UdpCore::nextTimestamp() {
    const auto wall = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
    const std::uint64_t value = wall > 0 ? static_cast<std::uint64_t>(wall) : 0;
    lastTimestamp_ = std::max(lastTimestamp_ + 1, value);
    return lastTimestamp_;
}

HandshakeParameters UdpCore::localParameters(std::size_t maxPacketSize) {
    HandshakeParameters parameters;
    parameters.timestamp = nextTimestamp();
    parameters.streamWindow = clampTo<std::uint32_t>(options_.streamReceiveWindow);
    parameters.maxPacketSize = clampTo<std::uint16_t>(maxPacketSize);
    parameters.maxDatagramSize = clampTo<std::uint16_t>(options_.maxDatagramSize);
    return parameters;
}

SessionParameters UdpCore::sessionParameters(const PeerId &peer, bool initiator, const Path &path,
                                             const HandshakeParameters &parameters,
                                             std::size_t localMaxPacket) const {
    SessionParameters session;
    session.localId = localId_;
    session.remoteId = peer;
    session.initiator = initiator;
    session.mode = path.relayed() ? ConnectionMode::Relayed : classifyEndpoint(path.remote);
    session.peerTimestamp = parameters.timestamp;
    session.peerStreamWindow = std::max<std::size_t>(parameters.streamWindow, 1);
    session.localStreamWindow = options_.streamReceiveWindow;
    session.datagramQueueCapacity = options_.datagramQueueCapacity;
    // Datagrams larger than a packet are fragmented: the limit does not depend on the path.
    (void)localMaxPacket;
    session.maxDatagramSize = std::min(options_.maxDatagramSize, std::size_t{parameters.maxDatagramSize});
    return session;
}

void UdpCore::startOutgoing(const ConnectRequest &request, Clock::time_point now) {
    auto connection = std::make_unique<Connection>(request.serial, true);
    connection->expectedPeer = request.peer;
    connection->localMaxPacket = options_.maxPacketSize;
    Connection &c = *connection;
    connections_.push_back(std::move(connection));

    if (request.rendezvous) {
        c.state = Connection::State::Introducing; // the introduce request goes out with the timers
        c.nextRetry = now;
        return;
    }
    c.candidates = numericEndpoints(request.hostPort);
    if (!c.candidates.empty()) {
        beginHandshake(c, now);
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

void UdpCore::selectCandidate(Connection &connection) {
    if (connection.candidates.empty()) {
        failConnection(connection, TransportError::PeerUnreachable);
        return;
    }
    const Endpoint &target = connection.candidates[connection.nextCandidate % connection.candidates.size()];
    SocketEntry *socket = connection.preferredSocket;
    if (socket == nullptr || (isIpv6(normalize(target)) && !socket->ipv6)) {
        socket = socketFor(target);
    }
    const std::optional<Endpoint> mapped =
        socket != nullptr ? forSocketFamily(target, socket->ipv6) : std::optional<Endpoint>{};
    if (!mapped) {
        failConnection(connection, TransportError::PeerUnreachable);
        return;
    }
    connection.path = Path{};
    connection.path.socket = socket;
    connection.path.remote = *mapped;
}

void UdpCore::beginHandshake(Connection &connection, Clock::time_point now) {
    selectCandidate(connection);
    if (connection.state == Connection::State::Dead) {
        return;
    }
    if (connection.localIndex == 0) {
        connection.localIndex = allocateIndex();
        byIndex_[connection.localIndex] = &connection;
    }
    if (!buildInitiation(connection)) {
        failConnection(connection, TransportError::InternalError);
        return;
    }
    connection.state = Connection::State::Handshaking;
    sendInitiation(connection, now);
    connection.retryInterval = kInitialRetry;
    connection.nextRetry = now + kInitialRetry;
}

bool UdpCore::buildInitiation(Connection &connection) {
    std::array<std::uint8_t, kHandshakePayloadSize> payload{};
    localParameters(connection.localMaxPacket).write(payload.data());
    const crypto::Key remoteKey = keyOf(connection.expectedPeer);

    std::vector<std::uint8_t> &out = connection.initiation;
    out.assign(kInitiationHeaderSize, 0);
    out[0] = static_cast<std::uint8_t>(PacketType::Initiation);
    out[1] = kWireVersion;
    out[2] = static_cast<std::uint8_t>(encrypted_ ? SecurityMode::NoiseIK : SecurityMode::Plaintext);
    putU32(out.data() + 4, connection.localIndex);
    if (encrypted_) {
        connection.noise = std::make_unique<noise::Initiator>(identity_, remoteKey);
        std::vector<std::uint8_t> body;
        if (!connection.noise->writeMessage(payload, body)) {
            return false;
        }
        out.insert(out.end(), body.begin(), body.end());
    } else {
        out.insert(out.end(), identity_.publicKey.begin(), identity_.publicKey.end());
        out.insert(out.end(), payload.begin(), payload.end());
    }
    const std::size_t macOffset = out.size();
    out.resize(macOffset + 2 * crypto::kMacSize, 0);
    // mac1 proves the initiator knows the responder's public key: a responder can drop anything
    // else before doing any work.
    connection.mac1 = crypto::mac(mac1Key(remoteKey), std::span<const std::uint8_t>(out.data(), macOffset));
    std::memcpy(out.data() + macOffset, connection.mac1.data(), crypto::kMacSize);
    return true;
}

void UdpCore::refreshMac2(Connection &connection, Clock::time_point now) {
    std::vector<std::uint8_t> &out = connection.initiation;
    const std::size_t mac2Offset = out.size() - crypto::kMacSize;
    crypto::Mac mac2{};
    if (connection.haveCookie && now - connection.cookieTime < kCookieLifetime) {
        mac2 = crypto::mac(connection.cookie, std::span<const std::uint8_t>(out.data(), mac2Offset));
    }
    std::memcpy(out.data() + mac2Offset, mac2.data(), crypto::kMacSize);
}

void UdpCore::sendInitiation(Connection &connection, Clock::time_point now) {
    if (!connection.path.usable() || connection.initiation.empty()) {
        return;
    }
    refreshMac2(connection, now);
    sendRaw(connection.path, connection.initiation, now);
    connection.lastInitiationSent = now;
}

void UdpCore::handleResponse(const Path &path, std::span<const std::uint8_t> packet, Clock::time_point now) {
    if (packet.size() < kResponseHeaderSize + crypto::kMacSize) {
        return;
    }
    const std::uint32_t senderIndex = getU32(packet.data() + 4);
    const std::uint32_t receiverIndex = getU32(packet.data() + 8);
    const auto found = byIndex_.find(receiverIndex);
    if (found == byIndex_.end()) {
        return;
    }
    Connection &c = *found->second;
    if (!c.initiator || c.state != Connection::State::Handshaking) {
        return; // a duplicate of a response already processed
    }
    const std::size_t expectedSize = encrypted_ ? kResponseSize : kPlainResponseSize;
    const auto expectedMode =
        static_cast<std::uint8_t>(encrypted_ ? SecurityMode::NoiseIK : SecurityMode::Plaintext);
    if (packet.size() != expectedSize || packet[1] != kWireVersion || packet[2] != expectedMode) {
        return;
    }
    const std::size_t macOffset = packet.size() - crypto::kMacSize;
    const crypto::Mac mac1 = crypto::mac(ownMac1Key_, packet.first(macOffset));
    if (!crypto::constantTimeEqual(mac1, packet.subspan(macOffset, crypto::kMacSize))) {
        return;
    }
    const std::span<const std::uint8_t> body =
        packet.subspan(kResponseHeaderSize, macOffset - kResponseHeaderSize);

    HandshakeParameters parameters;
    if (encrypted_) {
        // Tried on a copy: a forged response must not spoil the handshake.
        noise::Initiator attempt = *c.noise;
        std::vector<std::uint8_t> payload;
        if (!attempt.readMessage(body, payload) || payload.size() != kHandshakePayloadSize) {
            return;
        }
        c.keys = attempt.split();
        parameters = HandshakeParameters::read(payload.data());
    } else {
        crypto::Key claimed{};
        std::memcpy(claimed.data(), body.data(), claimed.size());
        if (peerOf(claimed) != c.expectedPeer) {
            failConnection(c, TransportError::AuthenticationFailed);
            return;
        }
        parameters = HandshakeParameters::read(body.data() + 32);
    }
    if (parameters.maxPacketSize < kMinPacketSize) {
        failConnection(c, TransportError::AuthenticationFailed);
        return;
    }
    c.remoteIndex = senderIndex;
    c.path = path;
    c.remotePeer = c.expectedPeer;
    c.session = std::make_shared<UdpSession>(
        sessionParameters(c.remotePeer, true, path, parameters, c.localMaxPacket), weak_from_this(), queue_,
        waker_);
    establish(c, parameters, now);
    c.transport->seedRtt(now - c.lastInitiationSent, now);
    c.noise.reset();
    c.initiation.clear();
    registerOutgoing(c, now);
    if (c.state == Connection::State::Established) {
        c.transport->queuePing(); // confirms the keys to the responder and measures the RTT
    }
}

void UdpCore::registerOutgoing(Connection &connection, Clock::time_point now) {
    const std::shared_ptr<UdpSession> &session = connection.session;
    const PeerId &peer = connection.remotePeer;
    std::shared_ptr<UdpSession> replaced;
    std::uint64_t cancel = 0;
    bool accepted = false;
    {
        std::lock_guard lock(mutex_);
        const auto attempt = attempts_.find(peer);
        const auto existing = sessions_.find(peer);
        if (shutdown_) {
            // refused below
        } else if (existing != sessions_.end() && existing->second->isConnected() &&
                   existing->second->preferred() && !session->preferred()) {
            // A concurrent session already won: our callers get it instead.
            if (attempt != attempts_.end() && attempt->second.connection == connection.serial) {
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
            if (existing != sessions_.end()) {
                replaced = std::move(existing->second);
                existing->second = session;
            } else {
                sessions_.emplace(peer, session);
            }
            session->markExposed();
            // Observers first, then the connect callbacks: both before any protocol handler.
            queue_->post(Lane::Control, [weak = weak_from_this(), session] {
                if (const std::shared_ptr<UdpCore> self = weak.lock()) {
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
        sendClose(connection, CloseReason::Closed, now); // the responder exposed it: undo that
        session->closeLocal(TransportError::Disconnected);
        connection.state = Connection::State::Dead;
        return;
    }
    connection.state = Connection::State::Established;
    if (replaced) {
        replaced->closeLocal(TransportError::Disconnected); // a reconnection replaces a stale session
    }
    if (cancel != 0) {
        if (Connection *other = findConnection(cancel);
            other != nullptr && other->state != Connection::State::Established) {
            other->state = Connection::State::Dead;
        }
    }
}

void UdpCore::establish(Connection &connection, const HandshakeParameters &peer, Clock::time_point now) {
    const std::size_t packetSize = std::min<std::size_t>(connection.localMaxPacket, peer.maxPacketSize);
    TransportConfig config;
    config.initiator = connection.initiator;
    config.frameBudget = framesBudget(packetSize, encrypted_);
    config.localStreamWindow = options_.streamReceiveWindow;
    connection.transport = std::make_unique<Transport>(config, now);
    connection.lastReceived = now;
    connection.nextKeepAlive = now + options_.keepAliveInterval;
    connection.lastMetrics = now;
    connection.state = Connection::State::Established;
    connection.relayDeadline = Clock::time_point::max();
    connection.assembler.setMaxSize(connection.session ? connection.session->maxDatagramSize() : 0);
}

void UdpCore::handleCookieReply(const Path &path, std::span<const std::uint8_t> packet,
                                Clock::time_point now) {
    if (packet.size() != kCookieReplySize || packet[1] != kWireVersion) {
        return;
    }
    const auto found = byIndex_.find(getU32(packet.data() + 4));
    if (found == byIndex_.end()) {
        return;
    }
    Connection &c = *found->second;
    if (!c.initiator || c.state != Connection::State::Handshaking || !samePath(path, c.path)) {
        return;
    }
    crypto::Nonce nonce{};
    std::memcpy(nonce.data(), packet.data() + 8, nonce.size());
    crypto::Mac cookie{};
    // Only the responder we pinned can make it, and only for the initiation we sent (mac1 as AAD).
    if (!crypto::aeadOpen(cookieKey(keyOf(c.expectedPeer)), nonce, c.mac1, packet.subspan(8 + nonce.size()),
                          cookie.data())) {
        return;
    }
    c.cookie = cookie;
    c.haveCookie = true;
    c.cookieTime = now;
    sendInitiation(c, now);
    c.nextRetry = now + c.retryInterval;
}

void UdpCore::handleReject(const Path &path, std::span<const std::uint8_t> packet, Clock::time_point now) {
    if (packet.size() != kRejectSize || packet[1] != kWireVersion) {
        return;
    }
    const auto found = byIndex_.find(getU32(packet.data() + 4));
    if (found == byIndex_.end()) {
        return;
    }
    Connection &c = *found->second;
    if (!c.initiator || c.state != Connection::State::Handshaking || !samePath(path, c.path)) {
        return;
    }
    switch (static_cast<RejectReason>(packet[2])) {
    case RejectReason::UnknownIdentity:
    case RejectReason::ModeMismatch:
    case RejectReason::BadVersion:
        failConnection(c, TransportError::AuthenticationFailed);
        break;
    case RejectReason::NotListening:
    case RejectReason::ShuttingDown:
        failConnection(c, TransportError::PeerUnreachable);
        break;
    case RejectReason::Duplicate:
        if (supersedeAttempt(c.expectedPeer, c.serial)) {
            c.state = Connection::State::Dead;
        } else {
            c.nextRetry = now + kDuplicateRetry;
        }
        break;
    default:
        break;
    }
}

// ---------------------------------------------------------------------------------------------------
// I/O thread: handshake, responder side
// ---------------------------------------------------------------------------------------------------

crypto::Mac UdpCore::cookieFor(const Endpoint &from, bool previous) const {
    const std::vector<std::uint8_t> key = endpointKey(from);
    return crypto::mac(cookieSecrets_[previous ? 1 : 0], key);
}

void UdpCore::sendReject(const Path &path, std::uint32_t receiverIndex, RejectReason reason,
                         Clock::time_point now) {
    std::array<std::uint8_t, kRejectSize> packet{};
    packet[0] = static_cast<std::uint8_t>(PacketType::Reject);
    packet[1] = kWireVersion;
    packet[2] = static_cast<std::uint8_t>(reason);
    putU32(packet.data() + 4, receiverIndex);
    sendRaw(path, packet, now);
}

void UdpCore::sendCookieReply(const Path &path, std::uint32_t receiverIndex,
                              std::span<const std::uint8_t> mac1, Clock::time_point now) {
    std::array<std::uint8_t, kCookieReplySize> packet{};
    packet[0] = static_cast<std::uint8_t>(PacketType::CookieReply);
    packet[1] = kWireVersion;
    putU32(packet.data() + 4, receiverIndex);
    crypto::Nonce nonce{};
    if (!crypto::randomBytes(nonce)) {
        return;
    }
    std::memcpy(packet.data() + 8, nonce.data(), nonce.size());
    const crypto::Mac cookie = cookieFor(path.remote, false);
    crypto::aeadSeal(ownCookieKey_, nonce, mac1, cookie, packet.data() + 8 + nonce.size());
    sendRaw(path, packet, now);
}

void UdpCore::handleInitiation(const Path &path, std::span<const std::uint8_t> packet,
                               Clock::time_point now) {
    if (packet.size() < kInitiationHeaderSize + 2 * crypto::kMacSize) {
        return;
    }
    const std::uint32_t senderIndex = getU32(packet.data() + 4);
    const std::size_t macOffset = packet.size() - 2 * crypto::kMacSize;

    // mac1 is cheap and tells whether the message is meant for us at all.
    const crypto::Mac mac1 = crypto::mac(ownMac1Key_, packet.first(macOffset));
    if (!crypto::constantTimeEqual(mac1, packet.subspan(macOffset, crypto::kMacSize))) {
        sendReject(path, senderIndex, RejectReason::UnknownIdentity, now);
        return;
    }
    if (packet[1] != kWireVersion) {
        sendReject(path, senderIndex, RejectReason::BadVersion, now);
        return;
    }
    const auto expectedMode =
        static_cast<std::uint8_t>(encrypted_ ? SecurityMode::NoiseIK : SecurityMode::Plaintext);
    if (packet[2] != expectedMode || packet.size() != (encrypted_ ? kInitiationSize : kPlainInitiationSize)) {
        sendReject(path, senderIndex, RejectReason::ModeMismatch, now);
        return;
    }
    if (!encrypted_ && (path.relayed() || classifyEndpoint(path.remote) == ConnectionMode::DirectWAN_P2P)) {
        return; // plaintext sessions stay on the local network
    }
    bool shuttingDown = false;
    {
        std::lock_guard lock(mutex_);
        shuttingDown = shutdown_;
    }
    if (shuttingDown) {
        sendReject(path, senderIndex, RejectReason::ShuttingDown, now);
        return;
    }
    // Without listening, only the peers the rendezvous server introduced us to are accepted.
    // With a rendezvous server, the introduction may still be on its way: the initiator retries.
    const bool listening = listeningSocket() != nullptr;
    const bool awaitingIntroductions = !options_.rendezvousAddress.empty();
    if (!listening && introduced_.empty() && !awaitingIntroductions) {
        sendReject(path, senderIndex, RejectReason::NotListening, now);
        return;
    }
    // The stateless cookie: before any state or any public-key operation, the initiator proves it
    // receives what is sent to its address.
    if (options_.requireHandshakeCookie && !path.relayed()) { // a relayed source is authenticated
        const std::span<const std::uint8_t> covered = packet.first(macOffset + crypto::kMacSize);
        const std::span<const std::uint8_t> mac2 =
            packet.subspan(macOffset + crypto::kMacSize, crypto::kMacSize);
        bool valid = false;
        for (const bool previous : {false, true}) {
            valid = valid ||
                    crypto::constantTimeEqual(crypto::mac(cookieFor(path.remote, previous), covered), mac2);
        }
        if (!valid) {
            sendCookieReply(path, senderIndex, packet.subspan(macOffset, crypto::kMacSize), now);
            return;
        }
    }

    const std::span<const std::uint8_t> body =
        packet.subspan(kInitiationHeaderSize, macOffset - kInitiationHeaderSize);
    PeerId peer;
    HandshakeParameters parameters;
    std::optional<noise::Responder> responder;
    if (encrypted_) {
        responder.emplace(identity_);
        std::vector<std::uint8_t> payload;
        if (!responder->readMessage(body, payload) || payload.size() != kHandshakePayloadSize) {
            return;
        }
        peer = peerOf(responder->remoteStatic());
        parameters = HandshakeParameters::read(payload.data());
    } else {
        crypto::Key claimed{};
        std::memcpy(claimed.data(), body.data(), claimed.size());
        peer = peerOf(claimed);
        parameters = HandshakeParameters::read(body.data() + 32);
    }
    if (peer.isNull() || peer == localId_ || parameters.maxPacketSize < kMinPacketSize) {
        return;
    }
    // A relayed initiation is an introduction in itself: the server authenticated its sender. This
    // also covers a lost introduction request, which the server does not repeat.
    if (!listening && !path.relayed() && !introduced(peer, now)) {
        if (!awaitingIntroductions) {
            sendReject(path, senderIndex, RejectReason::NotListening, now);
        }
        return;
    }
    if (const auto record = initRecords_.find(peer); record != initRecords_.end()) {
        if (record->second.body.size() == body.size() &&
            std::equal(body.begin(), body.end(), record->second.body.begin())) {
            // Our response was lost: send it again, unless its session has ended meanwhile (the
            // initiator would establish keys nobody holds any more; it times out instead).
            Connection *existing = findConnection(record->second.connection);
            if (existing == nullptr || existing->state != Connection::State::Established) {
                return;
            }
            sendRaw(path, record->second.response, now);
            if (existing->awaitingFirstPacket) {
                existing->responseSent = now;
            }
            return;
        }
        if (parameters.timestamp <= record->second.timestamp) {
            return; // a replayed initiation
        }
    }

    // The response, built before the decision: it does not depend on it.
    const std::uint32_t localIndex = allocateIndex();
    // Relayed, our packets travel inside packets of the session with the server.
    const std::size_t localMaxPacket =
        path.relayed() ? std::min(options_.maxPacketSize, relayRoom(path.relay)) : options_.maxPacketSize;
    if (localMaxPacket < kMinPacketSize) {
        return;
    }
    std::array<std::uint8_t, kHandshakePayloadSize> ourPayload{};
    localParameters(localMaxPacket).write(ourPayload.data());
    std::vector<std::uint8_t> response(kResponseHeaderSize, 0);
    response[0] = static_cast<std::uint8_t>(PacketType::Response);
    response[1] = kWireVersion;
    response[2] = expectedMode;
    putU32(response.data() + 4, localIndex);
    putU32(response.data() + 8, senderIndex);
    noise::TransportKeys keys{};
    if (encrypted_) {
        std::vector<std::uint8_t> message;
        if (!responder->writeMessage(ourPayload, message)) {
            return;
        }
        response.insert(response.end(), message.begin(), message.end());
        keys = responder->split();
    } else {
        response.insert(response.end(), identity_.publicKey.begin(), identity_.publicKey.end());
        response.insert(response.end(), ourPayload.begin(), ourPayload.end());
    }
    const crypto::Mac responseMac = crypto::mac(mac1Key(keyOf(peer)), response);
    response.insert(response.end(), responseMac.begin(), responseMac.end());

    auto session = std::make_shared<UdpSession>(
        sessionParameters(peer, false, path, parameters, localMaxPacket), weak_from_this(), queue_, waker_);
    std::shared_ptr<UdpSession> replaced;
    std::uint64_t cancel = 0;
    std::optional<RejectReason> refusal;
    {
        std::lock_guard lock(mutex_);
        const auto attempt = attempts_.find(peer);
        const auto existing = sessions_.find(peer);
        if (shutdown_) {
            refusal = RejectReason::ShuttingDown;
        } else if (attempt != attempts_.end() && attempt->second.connection != 0 && localId_ < peer) {
            // Both sides are connecting: ours, initiated by the smaller id, is the one both keep.
            refusal = RejectReason::Duplicate;
        } else if (existing != sessions_.end() && existing->second->isConnected() &&
                   existing->second->preferred() && !session->preferred() &&
                   parameters.timestamp <= existing->second->peerTimestamp()) {
            // Made before the peer had the existing session (a crossing attempt): the existing one
            // wins. A later initiation means the peer lost that session (restart, timeout): the
            // newcomer replaces it below.
            refusal = RejectReason::Duplicate;
        } else {
            if (existing != sessions_.end()) {
                replaced = std::move(existing->second);
                existing->second = session;
            } else {
                sessions_.emplace(peer, session);
            }
            session->markExposed();
            queue_->post(Lane::Control, [weak = weak_from_this(), session] {
                if (const std::shared_ptr<UdpCore> self = weak.lock()) {
                    self->notifySessionOpened(session);
                }
            });
            if (attempt != attempts_.end()) {
                for (Waiter &waiter : attempt->second.waiters) {
                    queue_->post(Lane::Control, [callback = std::move(waiter.callback), session] {
                        callback(std::shared_ptr<IPeerSession>(session));
                    });
                }
                cancel = attempt->second.connection;
                attempts_.erase(attempt);
            }
        }
    }
    if (refusal) {
        sendReject(path, senderIndex, *refusal, now);
        return;
    }

    auto connection = std::make_unique<Connection>(nextSerial_.fetch_add(1), false);
    Connection &c = *connection;
    c.remotePeer = peer;
    c.localIndex = localIndex;
    c.remoteIndex = senderIndex;
    c.path = path;
    c.localMaxPacket = localMaxPacket;
    c.keys = keys;
    c.session = session;
    establish(c, parameters, now);
    byIndex_[localIndex] = &c;
    connections_.push_back(std::move(connection));

    InitRecord &record = initRecords_[peer];
    record.timestamp = parameters.timestamp;
    record.body.assign(body.begin(), body.end());
    record.response = response;
    record.connection = c.serial;
    c.responseSent = now;
    c.awaitingFirstPacket = true;
    sendRaw(path, response, now);

    if (replaced) {
        replaced->closeLocal(TransportError::Disconnected); // the peer restarted: its old session is stale
    }
    if (cancel != 0) {
        if (Connection *other = findConnection(cancel);
            other != nullptr && other->state != Connection::State::Established) {
            other->state = Connection::State::Dead; // our own attempt became pointless
        }
    }
}

// ---------------------------------------------------------------------------------------------------
// I/O thread: data
// ---------------------------------------------------------------------------------------------------

void UdpCore::handleData(const Path &path, std::span<const std::uint8_t> packet, Clock::time_point now) {
    const bool encryptedPacket = static_cast<PacketType>(packet[0]) == PacketType::Data;
    if (encryptedPacket != encrypted_ ||
        packet.size() < kDataHeaderSize + (encrypted_ ? crypto::kTagSize : 0)) {
        return;
    }
    const auto found = byIndex_.find(getU32(packet.data() + 1));
    if (found == byIndex_.end()) {
        return;
    }
    Connection &c = *found->second;
    if (c.state != Connection::State::Established && c.state != Connection::State::Closing) {
        return;
    }
    const std::uint64_t number = getU64(packet.data() + 5);
    std::span<const std::uint8_t> frames;
    if (encrypted_) {
        plain_.resize(packet.size() - kDataHeaderSize - crypto::kTagSize);
        if (!crypto::aeadOpen(c.keys.receive, crypto::counterNonce(number), packet.first(kDataHeaderSize),
                              packet.subspan(kDataHeaderSize), plain_.data())) {
            return; // forged, corrupted, or for older keys
        }
        frames = plain_;
    } else {
        frames = packet.subspan(kDataHeaderSize);
    }
    // Only an authenticated packet may move the replay window.
    if (!c.replay.accept(number)) {
        return;
    }
    c.lastReceived = now;
    if (c.awaitingFirstPacket) {
        c.awaitingFirstPacket = false;
        c.transport->seedRtt(now - c.responseSent, now);
    }
    // The peer's address changed (NAT rebinding, roaming): follow it, but only on its newest
    // packet, so that a delayed old one cannot point us back to the old address.
    // The same rule moves a relayed session to a direct path the peer starts using.
    if (number >= c.largestNumber && !samePath(path, c.path) && (!path.relayed() || !c.path.usable())) {
        c.path = path;
    }
    c.largestNumber = std::max(c.largestNumber, number);
    if (c.state == Connection::State::Closing) {
        if (now - c.lastCloseSent >= kCloseRepeatInterval) {
            sendClose(c, wireReason(c.session->closeReason()), now);
        }
        return;
    }
    Sink sink(*this, c, now);
    const bool valid = c.transport->onPacket(number, frames, now, sink);
    if (sink.peerClosed) {
        loseConnection(c, TransportError::Disconnected);
    } else if (!valid) {
        c.session->closeLocal(TransportError::Disconnected);
        sendClose(c, CloseReason::ProtocolError, now);
        c.state = Connection::State::Dead;
    } else if (c.transport->ackUrgent()) {
        // A burst read in one go must not outgrow the acknowledgement bitmap.
        std::uint64_t ackNumber = 0;
        c.transport->buildAck(frames_, ackNumber, now);
        sendFrames(c, ackNumber, frames_, now);
    }
    processPending(now);
}

// ---------------------------------------------------------------------------------------------------
// I/O thread: rendezvous, hole punching, relay, fragments
// ---------------------------------------------------------------------------------------------------

UdpCore::Connection *UdpCore::establishedWith(const PeerId &peer) {
    for (const std::unique_ptr<Connection> &connection : connections_) {
        if (connection->state == Connection::State::Established && connection->remotePeer == peer &&
            connection->session && !connection->session->isClosed()) {
            return connection.get();
        }
    }
    return nullptr;
}

UdpCore::Connection *UdpCore::rendezvousConnection() {
    if (options_.rendezvousAddress.empty()) {
        return nullptr;
    }
    Connection *server = establishedWith(options_.rendezvousPeer);
    return server != nullptr && !server->path.relayed() ? server : nullptr;
}

std::size_t UdpCore::relayRoom(std::uint64_t serverConnection) {
    const Connection *server = findConnection(serverConnection);
    if (server == nullptr || !server->transport) {
        return 0;
    }
    return server->transport->frameBudget() - kRelayHeaderSize;
}

void UdpCore::sendFrame(Connection &connection, std::span<const std::uint8_t> frame, Clock::time_point now) {
    if (connection.state != Connection::State::Established || !connection.transport ||
        frame.size() > connection.transport->frameBudget()) {
        return;
    }
    std::uint64_t number = 0;
    connection.transport->buildUnreliable(frame, relayFrames_, number, now);
    sendFrames(connection, number, relayFrames_, now);
}

void UdpCore::relayOut(const Path &path, std::span<const std::uint8_t> packet, Clock::time_point now,
                       bool bypassSimulator) {
    Connection *server = findConnection(path.relay);
    if (server == nullptr || server->state != Connection::State::Established || server->path.relayed()) {
        return; // the relay is gone: the packet is lost, as on a broken path
    }
    relayFrame_.resize(kRelayHeaderSize + packet.size());
    relayFrame_[0] = static_cast<std::uint8_t>(FrameType::Relay);
    std::memcpy(relayFrame_.data() + 1, path.relayPeer.bytes().data(), 32);
    std::memcpy(relayFrame_.data() + kRelayHeaderSize, packet.data(), packet.size());
    if (relayFrame_.size() > server->transport->frameBudget()) {
        return;
    }
    std::uint64_t number = 0;
    server->transport->buildUnreliable(relayFrame_, relayFrames_, number, now);
    sendFrames(*server, number, relayFrames_, now, bypassSimulator);
}

void UdpCore::processPending(Clock::time_point now) {
    if (processingPending_) {
        return; // the outer call drains what this one would have
    }
    processingPending_ = true;
    std::vector<PendingFrame> batch;
    while (!pending_.empty()) {
        batch.clear();
        batch.swap(pending_);
        for (PendingFrame &frame : batch) {
            Connection *from = findConnection(frame.connection);
            if (from == nullptr || from->state != Connection::State::Established) {
                continue;
            }
            switch (frame.type) {
            case FrameType::Relay:
                onRelay(*from, frame.payload, now);
                break;
            case FrameType::Introduce:
                onIntroduce(*from, frame.payload, now);
                break;
            case FrameType::Introduction:
                onIntroduction(*from, frame.payload, now);
                break;
            default:
                break;
            }
        }
    }
    processingPending_ = false;
}

void UdpCore::onRelay(Connection &from, std::span<const std::uint8_t> payload, Clock::time_point now) {
    if (payload.size() <= 32 || from.path.relayed()) {
        return; // no relaying over a relayed session
    }
    PeerId::Bytes peerBytes{};
    std::memcpy(peerBytes.data(), payload.data(), 32);
    const PeerId peer{peerBytes};
    const std::span<const std::uint8_t> inner = payload.subspan(32);
    if (options_.rendezvousServer) {
        // Server: forward to the peer named, telling it who sent it. Only between our own sessions.
        Connection *target = establishedWith(peer);
        if (target == nullptr || target == &from || target->path.relayed()) {
            return;
        }
        relayFrame_.resize(kRelayHeaderSize + inner.size());
        relayFrame_[0] = static_cast<std::uint8_t>(FrameType::Relay);
        std::memcpy(relayFrame_.data() + 1, from.remotePeer.bytes().data(), 32);
        std::memcpy(relayFrame_.data() + kRelayHeaderSize, inner.data(), inner.size());
        const std::vector<std::uint8_t> frame = relayFrame_; // sendFrame reuses the relay buffers
        sendFrame(*target, frame, now);
        return;
    }
    if (&from != rendezvousConnection()) {
        return; // only our rendezvous server relays to us
    }
    // Client: a packet from `peer`, end-to-end protected, that went through the server.
    Path path;
    path.relay = from.serial;
    path.relayPeer = peer;
    const std::vector<std::uint8_t> packet(inner.begin(), inner.end());
    dispatch(path, packet, now);
}

void UdpCore::onIntroduce(Connection &from, std::span<const std::uint8_t> payload, Clock::time_point now) {
    if (!options_.rendezvousServer || payload.size() < 32 || from.path.relayed()) {
        return;
    }
    PeerId::Bytes peerBytes{};
    std::memcpy(peerBytes.data(), payload.data(), 32);
    const PeerId peer{peerBytes};
    Connection *target = establishedWith(peer);
    const auto introduction = [](const PeerId &about, IntroductionRole role, bool found,
                                 const Endpoint *endpoint) {
        std::array<std::uint8_t, kIntroductionSize> frame{};
        frame[0] = static_cast<std::uint8_t>(FrameType::Introduction);
        std::memcpy(frame.data() + 1, about.bytes().data(), 32);
        frame[33] = static_cast<std::uint8_t>(role);
        frame[34] = found ? 1 : 0;
        if (endpoint != nullptr) {
            const auto encoded = encodeEndpoint(*endpoint);
            std::memcpy(frame.data() + 35, encoded.data(), encoded.size());
        }
        return frame;
    };
    const bool found = target != nullptr && target != &from && !target->path.relayed();
    // To the one that asked: the public address the peer talks to us from. To the peer: the same
    // about the one that asked, so that it punches its own NAT toward it.
    sendFrame(from,
              introduction(peer, IntroductionRole::Answer, found, found ? &target->path.remote : nullptr),
              now);
    if (found) {
        sendFrame(*target, introduction(from.remotePeer, IntroductionRole::Request, true, &from.path.remote),
                  now);
    }
}

void UdpCore::onIntroduction(Connection &from, std::span<const std::uint8_t> payload, Clock::time_point now) {
    if (payload.size() < kIntroductionSize - 1 || &from != rendezvousConnection()) {
        return;
    }
    PeerId::Bytes peerBytes{};
    std::memcpy(peerBytes.data(), payload.data(), 32);
    const PeerId peer{peerBytes};
    const auto role = static_cast<IntroductionRole>(payload[32]);
    const bool found = payload[33] == 1;
    const std::optional<Endpoint> endpoint = decodeEndpoint(payload.subspan(34));

    if (role == IntroductionRole::Request) {
        if (!found || peer == localId_) {
            return;
        }
        // Someone the server vouches for wants to reach us: accept its handshake for a while, and
        // open our NAT toward its public address from the socket the server sees us on.
        introduced_[peer] = now + kIntroductionLifetime;
        if (endpoint && from.path.socket != nullptr && options_.relayPolicy != RelayPolicy::Always) {
            if (const std::optional<Endpoint> to = forSocketFamily(*endpoint, from.path.socket->ipv6)) {
                std::array<std::uint8_t, kPunchSize> punch{};
                punch[0] = static_cast<std::uint8_t>(PacketType::Punch);
                punch[1] = kWireVersion;
                for (int i = 0; i < kPunchPackets; ++i) {
                    sendRaw(*from.path.socket, *to, punch, now);
                }
            }
        }
        return;
    }

    for (const std::unique_ptr<Connection> &connection : connections_) {
        Connection &c = *connection;
        if (!c.initiator || c.state != Connection::State::Introducing || c.expectedPeer != peer) {
            continue;
        }
        if (!found) {
            failConnection(c, TransportError::PeerUnreachable); // the server does not know it
            continue;
        }
        if (options_.relayPolicy == RelayPolicy::Always || !endpoint) {
            beginRelayedHandshake(c, now);
            continue;
        }
        c.candidates = {*endpoint};
        c.nextCandidate = 0;
        c.preferredSocket = from.path.socket; // the mapping the server saw is the one the peer punches
        beginHandshake(c, now);
        if (c.state == Connection::State::Handshaking && options_.relayPolicy == RelayPolicy::Fallback) {
            c.relayDeadline = now + options_.holePunchTimeout;
        }
    }
}

void UdpCore::beginRelayedHandshake(Connection &connection, Clock::time_point now) {
    Connection *server = rendezvousConnection();
    if (server == nullptr || options_.relayPolicy == RelayPolicy::Never) {
        failConnection(connection, TransportError::PeerUnreachable);
        return;
    }
    connection.relayDeadline = Clock::time_point::max();
    connection.path = Path{};
    connection.path.relay = server->serial;
    connection.path.relayPeer = connection.expectedPeer;
    connection.localMaxPacket = std::min(options_.maxPacketSize, relayRoom(server->serial));
    if (connection.localMaxPacket < kMinPacketSize) {
        failConnection(connection, TransportError::PeerUnreachable);
        return;
    }
    if (connection.localIndex == 0) {
        connection.localIndex = allocateIndex();
        byIndex_[connection.localIndex] = &connection;
    }
    // A fresh initiation: it announces the smaller packets of the relayed path.
    connection.haveCookie = false;
    if (!buildInitiation(connection)) {
        failConnection(connection, TransportError::InternalError);
        return;
    }
    connection.state = Connection::State::Handshaking;
    sendInitiation(connection, now);
    connection.retryInterval = kInitialRetry;
    connection.nextRetry = now + kInitialRetry;
}

bool UdpCore::introduced(const PeerId &peer, Clock::time_point now) const {
    const auto it = introduced_.find(peer);
    return it != introduced_.end() && it->second > now;
}

bool UdpCore::onFragment(Connection &connection, std::span<const std::uint8_t> payload,
                         Clock::time_point now) {
    if (payload.size() < kFragmentHeaderSize - 1) {
        return false;
    }
    const std::uint8_t channel = payload[0];
    const std::uint16_t id = getU16(payload.data() + 1);
    const std::uint8_t index = payload[3];
    const std::uint8_t count = payload[4];
    if (count < 2 || index >= count) {
        return false;
    }
    if (connection.assembler.add(channel, id, index, count, payload.subspan(kFragmentHeaderSize - 1), now,
                                 assembled_)) {
        connection.session->receiveDatagram(channel, assembled_);
    }
    return true;
}

// ---------------------------------------------------------------------------------------------------
// I/O thread: teardown
// ---------------------------------------------------------------------------------------------------

void UdpCore::failConnection(Connection &connection, TransportError error) {
    if (connection.state == Connection::State::Dead) {
        return;
    }
    if (connection.state == Connection::State::Established) {
        loseConnection(connection, error == TransportError::None ? TransportError::Disconnected : error);
        return;
    }
    if (connection.initiator && error != TransportError::None) {
        failAttempt(connection.expectedPeer, connection.serial,
                    error == TransportError::Disconnected ? TransportError::PeerUnreachable : error);
    }
    connection.state = Connection::State::Dead;
}

void UdpCore::loseConnection(Connection &connection, TransportError reason) {
    if (connection.session) {
        connection.session->closeLocal(reason);
    }
    connection.state = Connection::State::Dead;
}

void UdpCore::beginClosing(Connection &connection, Clock::time_point now) {
    const TransportError reason = connection.session->closeReason();
    if (reason == TransportError::None || reason == TransportError::ShuttingDown ||
        reason == TransportError::Timeout) {
        // Sent twice: a lost Close leaves the peer waiting for its idle timeout.
        sendClose(connection, wireReason(reason), now);
        sendClose(connection, wireReason(reason), now);
        connection.state = Connection::State::Closing;
        connection.deadline = now + kClosingGrace;
        return;
    }
    connection.state = Connection::State::Dead; // ended by the peer or the network: nothing to say
}

} // namespace cytransport::udp::detail
