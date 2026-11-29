#pragma once

#include "DispatchQueue.hpp"
#include "LoopbackSession.hpp"

#include <CyTransport/ITransportBackend.hpp>
#include <CyTransport/Loopback/LoopbackBackend.hpp>

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace cytransport::loopback {

namespace detail {
class BackendCore;
}

/// Definition of the opaque public type: the registry of the backends that are listening.
///
/// Lock order: `mutex` is always taken before a BackendCore's mutex, never after. Holding it makes
/// session establishment and backend shutdown atomic with respect to each other.
class LoopbackHub {
public:
    std::mutex mutex;
    std::unordered_map<PeerId, std::weak_ptr<detail::BackendCore>> listeners;
};

namespace detail {

/// State and logic of a loopback backend. The public ITransportBackend object is a thin owner of
/// this core: sessions, queued tasks and the hub refer to the core weakly, so the application-facing
/// object can be destroyed at any time, on any thread, without racing them.
class BackendCore : public std::enable_shared_from_this<BackendCore> {
public:
    BackendCore(std::shared_ptr<LoopbackHub> hub, const PeerId &localId, const LoopbackOptions &options);
    ~BackendCore();

    BackendCore(const BackendCore &) = delete;
    BackendCore &operator=(const BackendCore &) = delete;

    /// Starts the dispatch thread. Called once, right after construction.
    void start();

    [[nodiscard]] const PeerId &localPeerId() const noexcept { return localId_; }

    void setNetworkSim(const NetworkSimConfig &config) { link_.simulator->configure(config); }

    Status registerProtocolHandler(std::string_view protocolId, ProtocolHandler handler);
    void unregisterProtocolHandler(std::string_view protocolId);
    void addSessionObserver(std::weak_ptr<ISessionObserver> observer);
    Status listen();
    void stopListening();
    Status connect(const ConnectOptions &options, ConnectCallback callback);
    [[nodiscard]] std::shared_ptr<IPeerSession> findSession(const PeerId &peer) const;
    void shutdown();

    // Used by the sessions of this backend.
    [[nodiscard]] std::shared_ptr<const ProtocolHandler>
    findProtocolHandler(std::string_view protocolId) const;
    void sessionClosed(const std::shared_ptr<LoopbackSession> &session, TransportError reason);

private:
    using HandlerMap = std::map<std::string, std::shared_ptr<const ProtocolHandler>, std::less<>>;

    /// Runs on the dispatch thread: finds or establishes the session, then reports to `callback`.
    void completeConnect(const PeerId &peer, const ConnectCallback &callback);

    void notifySessionOpened(const std::shared_ptr<LoopbackSession> &session);
    void notifySessionClosed(const std::shared_ptr<LoopbackSession> &session, TransportError reason);
    [[nodiscard]] std::vector<std::shared_ptr<ISessionObserver>> lockObservers();

    /// True when `entry` refers to this core. Usable while this core is being destroyed.
    [[nodiscard]] bool isSelf(const std::weak_ptr<BackendCore> &entry) const noexcept;

    const std::shared_ptr<LoopbackHub> hub_;
    const PeerId localId_;
    const LoopbackOptions options_;
    const std::shared_ptr<DispatchQueue> queue_;
    const SimLink link_;

    std::atomic<bool> shutdownStarted_{false};

    mutable std::mutex mutex_;
    bool shutdown_{false};
    HandlerMap handlers_;
    std::vector<std::weak_ptr<ISessionObserver>> observers_;
    std::unordered_map<PeerId, std::shared_ptr<LoopbackSession>> sessions_;
    std::thread thread_;
};

} // namespace detail
} // namespace cytransport::loopback
