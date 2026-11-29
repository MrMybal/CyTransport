#pragma once

#include "../common/NetworkSimulator.hpp"
#include "Fragments.hpp"
#include "Noise.hpp"
#include "Transport.hpp"
#include "UdpNet.hpp"
#include "UdpSession.hpp"
#include "UdpWire.hpp"

#include <CyTransport/ITransportBackend.hpp>
#include <CyTransport/Udp/UdpBackend.hpp>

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

namespace cytransport::udp::detail {

using cytransport::detail::NetworkSimulator;

/// The shared core of a UDP backend, owned by the UdpBackend facade.
///
/// Threads:
/// - the I/O thread owns the sockets, the keys and every Connection, runs the handshakes and the
///   reliability layer; it runs no user code;
/// - the dispatch thread runs every callback (DispatchQueue);
/// - the resolver thread, started on first use, runs getaddrinfo() for host names.
///
/// Locking: `mutex_` guards the registries (handlers, observers, sessions, connection attempts) and
/// the requests for the I/O thread. It may be held while taking a session mutex, never the reverse.
class UdpCore final : public std::enable_shared_from_this<UdpCore> {
public:
    UdpCore(const UdpOptions &options, const noise::KeyPair &identity);
    ~UdpCore();
    UdpCore(const UdpCore &) = delete;
    UdpCore &operator=(const UdpCore &) = delete;

    /// Initializes the socket library and starts the threads.
    Status start();

    [[nodiscard]] PeerId localPeerId() const noexcept { return localId_; }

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

    void setNetworkSim(const NetworkSimConfig &config);
    [[nodiscard]] NetworkSimConfig networkSim() const;

    void shutdown();

    /// Called by a session that was exposed, once, when it ends.
    void sessionClosed(const std::shared_ptr<UdpSession> &session, TransportError reason);

private:
    using HandlerMap = std::map<std::string, std::shared_ptr<const ProtocolHandler>, std::less<>>;

    struct Connection;
    class Sink;

    struct SocketEntry {
        std::uint64_t id{0};
        Socket socket;
        bool ipv6{false};
        bool unspecified{false}; // bound to 0.0.0.0 or ::
        ConnectionMode localMode{ConnectionMode::Unknown};
        bool listening{false};
        bool client{false}; // the default socket for outgoing connections
        std::size_t users{0};
    };

    /// How packets reach a peer: directly through one of our sockets, or relayed by the rendezvous
    /// server over our session with it.
    struct Path {
        SocketEntry *socket{nullptr}; // direct
        Endpoint remote;              // direct
        std::uint64_t relay{0};       // relayed: serial of the Connection to the server; 0 = direct
        PeerId relayPeer;             // relayed: the peer at the other end
        [[nodiscard]] bool relayed() const noexcept { return relay != 0; }
        [[nodiscard]] bool usable() const noexcept { return relayed() || socket != nullptr; }
    };

    /// A frame for the session layer that is handled once the transport that received it has
    /// returned (it may send through that very transport).
    struct PendingFrame {
        std::uint64_t connection;
        FrameType type;
        std::vector<std::uint8_t> payload;
    };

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
        bool rendezvous{false}; // found through the rendezvous server
    };

    struct ResolveResult {
        std::uint64_t serial;
        std::vector<Endpoint> endpoints;
    };

    /// What a responder remembers of the last initiation it accepted from a peer: replays are
    /// refused, retransmissions get the same response again.
    struct InitRecord {
        std::uint64_t timestamp{0};
        std::vector<std::uint8_t> body;     // the handshake part of the initiation
        std::vector<std::uint8_t> response; // the response sent for it
        std::uint64_t connection{0};        // serial of the Connection it created
    };

    /// A packet held back by the network simulator.
    struct DelayedPacket {
        std::uint64_t socket;
        Endpoint to;
        std::vector<std::uint8_t> bytes;
    };

    // --- Observers ---------------------------------------------------------------------------------
    std::vector<std::shared_ptr<ISessionObserver>> lockObservers();
    void notifySessionOpened(const std::shared_ptr<UdpSession> &session);
    void notifySessionClosed(const std::shared_ptr<UdpSession> &session, TransportError reason);

    // --- I/O thread: loop ----------------------------------------------------------------------------
    void ioLoop();
    bool processRequests(Clock::time_point now);
    void processResolved(Clock::time_point now);
    void processTimers(Clock::time_point now);
    int pollTimeout(Clock::time_point now);
    void readSocket(SocketEntry &socket, Clock::time_point now);
    void dispatch(const Path &path, std::span<const std::uint8_t> packet, Clock::time_point now);
    [[nodiscard]] static bool samePath(const Path &a, const Path &b);
    void reap();
    void resolverLoop();
    [[nodiscard]] Connection *findConnection(std::uint64_t serial);
    [[nodiscard]] SocketEntry *findSocket(std::uint64_t id);
    [[nodiscard]] SocketEntry *listeningSocket();
    [[nodiscard]] SocketEntry *socketFor(const Endpoint &destination);
    [[nodiscard]] std::uint32_t allocateIndex();

    // --- I/O thread: sending -------------------------------------------------------------------------
    void sendRaw(SocketEntry &socket, const Endpoint &to, std::span<const std::uint8_t> bytes,
                 Clock::time_point now, bool bypassSimulator = false);
    void sendRaw(const Path &path, std::span<const std::uint8_t> bytes, Clock::time_point now,
                 bool bypassSimulator = false);
    void sendDatagrams(Connection &connection, Clock::time_point now);
    void flushDelayed(Clock::time_point now);
    void sendFrames(Connection &connection, std::uint64_t number, std::span<const std::uint8_t> frames,
                    Clock::time_point now, bool bypassSimulator = false);
    void sendClose(Connection &connection, CloseReason reason, Clock::time_point now,
                   bool bypassSimulator = false);
    void pump(Connection &connection, Clock::time_point now);

    // --- I/O thread: handshake -----------------------------------------------------------------------
    void startOutgoing(const ConnectRequest &request, Clock::time_point now);
    void beginHandshake(Connection &connection, Clock::time_point now);
    [[nodiscard]] bool buildInitiation(Connection &connection);
    void refreshMac2(Connection &connection, Clock::time_point now);
    void sendInitiation(Connection &connection, Clock::time_point now);
    void handleInitiation(const Path &path, std::span<const std::uint8_t> packet, Clock::time_point now);
    void handleResponse(const Path &path, std::span<const std::uint8_t> packet, Clock::time_point now);
    void handleCookieReply(const Path &path, std::span<const std::uint8_t> packet, Clock::time_point now);
    void handleReject(const Path &path, std::span<const std::uint8_t> packet, Clock::time_point now);
    void handleData(const Path &path, std::span<const std::uint8_t> packet, Clock::time_point now);
    void sendReject(const Path &path, std::uint32_t receiverIndex, RejectReason reason,
                    Clock::time_point now);
    void sendCookieReply(const Path &path, std::uint32_t receiverIndex, std::span<const std::uint8_t> mac1,
                         Clock::time_point now);
    [[nodiscard]] crypto::Mac cookieFor(const Endpoint &from, bool previous) const;
    void establish(Connection &connection, const HandshakeParameters &peer, Clock::time_point now);
    [[nodiscard]] SessionParameters sessionParameters(const PeerId &peer, bool initiator, const Path &path,
                                                      const HandshakeParameters &parameters,
                                                      std::size_t localMaxPacket) const;
    [[nodiscard]] HandshakeParameters localParameters(std::size_t maxPacketSize);

    // --- I/O thread: rendezvous, hole punching, relay, fragments -------------------------------------
    [[nodiscard]] Connection *establishedWith(const PeerId &peer);
    [[nodiscard]] Connection *rendezvousConnection();
    /// Largest packet that fits, relayed, in a packet of the session with the server; 0 without one.
    [[nodiscard]] std::size_t relayRoom(std::uint64_t serverConnection);
    void relayOut(const Path &path, std::span<const std::uint8_t> packet, Clock::time_point now,
                  bool bypassSimulator);
    void sendFrame(Connection &connection, std::span<const std::uint8_t> frame, Clock::time_point now);
    void processPending(Clock::time_point now);
    void onRelay(Connection &from, std::span<const std::uint8_t> payload, Clock::time_point now);
    void onIntroduce(Connection &from, std::span<const std::uint8_t> payload, Clock::time_point now);
    void onIntroduction(Connection &from, std::span<const std::uint8_t> payload, Clock::time_point now);
    [[nodiscard]] bool onFragment(Connection &connection, std::span<const std::uint8_t> payload,
                                  Clock::time_point now);
    void beginRelayedHandshake(Connection &connection, Clock::time_point now);
    [[nodiscard]] bool introduced(const PeerId &peer, Clock::time_point now) const;
    void selectCandidate(Connection &connection);
    void registerOutgoing(Connection &connection, Clock::time_point now);
    [[nodiscard]] std::uint64_t nextTimestamp();

    // --- I/O thread: teardown ------------------------------------------------------------------------
    void failConnection(Connection &connection, TransportError error);
    void loseConnection(Connection &connection, TransportError reason);
    void beginClosing(Connection &connection, Clock::time_point now);

    // --- Attempts (take mutex_) ----------------------------------------------------------------------
    void failAttempt(const PeerId &peer, std::uint64_t serial, TransportError error);
    /// After a Reject(duplicate): true when the attempt is over (served by an existing session,
    /// or no longer current), false when it must be retried.
    [[nodiscard]] bool supersedeAttempt(const PeerId &peer, std::uint64_t serial);

    const UdpOptions options_;
    const noise::KeyPair identity_;
    const PeerId localId_;
    const bool encrypted_;
    const crypto::Hash ownMac1Key_;
    const crypto::Key ownCookieKey_;
    const std::shared_ptr<DispatchQueue> queue_;
    const std::shared_ptr<Waker> waker_;
    std::unique_ptr<NetLibrary> net_;
    NetworkSimulator simulator_;

    mutable std::mutex mutex_;
    HandlerMap handlers_;
    std::vector<std::weak_ptr<ISessionObserver>> observers_;
    std::unordered_map<PeerId, std::shared_ptr<UdpSession>> sessions_;
    std::unordered_map<PeerId, Attempt> attempts_;
    std::vector<ConnectRequest> connectRequests_;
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
    std::vector<std::unique_ptr<SocketEntry>> sockets_;
    std::uint64_t nextSocketId_{1};
    std::vector<std::unique_ptr<Connection>> connections_;
    std::unordered_map<std::uint32_t, Connection *> byIndex_;
    std::unordered_map<PeerId, InitRecord> initRecords_;
    std::array<crypto::Key, 2> cookieSecrets_{}; // current, previous
    Clock::time_point cookieRotation_{};
    std::uint64_t lastTimestamp_{0};
    std::multimap<Clock::time_point, DelayedPacket> delayed_;
    std::unordered_map<PeerId, Clock::time_point> introduced_; // peers we may accept without listening
    std::vector<PendingFrame> pending_;
    bool processingPending_{false};
    std::vector<std::uint8_t> relayFrame_;
    std::vector<std::uint8_t> relayFrames_;
    std::vector<std::uint8_t> fragment_;
    std::vector<std::uint8_t> assembled_;
    std::vector<std::uint8_t> receiveBuffer_;
    std::vector<std::uint8_t> packet_;
    std::vector<std::uint8_t> frames_;
    std::vector<std::uint8_t> plain_;
    std::vector<std::uint8_t> datagrams_;
    std::vector<StreamCommand> commands_;
    std::vector<PollItem> pollItems_;
};

} // namespace cytransport::udp::detail
