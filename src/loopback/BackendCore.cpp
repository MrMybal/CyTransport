#include "BackendCore.hpp"
#include "../common/Insight.hpp"

#include <utility>

namespace cytransport::loopback::detail {

BackendCore::BackendCore(std::shared_ptr<LoopbackHub> hub, const PeerId &localId,
                         const LoopbackOptions &options)
    : hub_(std::move(hub)), localId_(localId), options_(options), queue_(std::make_shared<DispatchQueue>()),
      link_{std::make_shared<NetworkSimulator>(options.networkSim), std::make_shared<DelayLine>()} {}

BackendCore::~BackendCore() {
    shutdown();
}

void BackendCore::start() {
    // The thread co-owns the queue and touches nothing else, so it can outlive this object when
    // shutdown() is called from one of its own tasks and has to detach it.
    thread_ = std::thread([queue = queue_] { queue->run(); });
}

bool BackendCore::isSelf(const std::weak_ptr<BackendCore> &entry) const noexcept {
    const std::weak_ptr<const BackendCore> self = weak_from_this();
    return !entry.owner_before(self) && !self.owner_before(entry);
}

// ---------------------------------------------------------------------------------------------------
// Protocol handlers and observers
// ---------------------------------------------------------------------------------------------------

Status BackendCore::registerProtocolHandler(std::string_view protocolId, ProtocolHandler handler) {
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

void BackendCore::unregisterProtocolHandler(std::string_view protocolId) {
    HandlerMap::node_type removed; // the user handler is destroyed after the lock is released
    std::lock_guard lock(mutex_);
    if (const auto it = handlers_.find(protocolId); it != handlers_.end()) {
        removed = handlers_.extract(it);
    }
}

std::shared_ptr<const ProtocolHandler> BackendCore::findProtocolHandler(std::string_view protocolId) const {
    std::lock_guard lock(mutex_);
    const auto it = handlers_.find(protocolId);
    return it != handlers_.end() ? it->second : nullptr;
}

void BackendCore::addSessionObserver(std::weak_ptr<ISessionObserver> observer) {
    std::lock_guard lock(mutex_);
    if (!shutdown_) {
        observers_.push_back(std::move(observer));
    }
}

std::vector<std::shared_ptr<ISessionObserver>> BackendCore::lockObservers() {
    std::vector<std::shared_ptr<ISessionObserver>> alive;
    std::lock_guard lock(mutex_);
    std::erase_if(observers_, [&alive](const std::weak_ptr<ISessionObserver> &weak) {
        if (std::shared_ptr<ISessionObserver> strong = weak.lock()) {
            alive.push_back(std::move(strong));
            return false;
        }
        return true; // the observer was destroyed: forget it
    });
    return alive;
}

void BackendCore::notifySessionOpened(const std::shared_ptr<LoopbackSession> &session) {
    const std::shared_ptr<IPeerSession> handle = session;
    for (const std::shared_ptr<ISessionObserver> &observer : lockObservers()) {
        observer->onSessionOpened(handle);
    }
}

void BackendCore::notifySessionClosed(const std::shared_ptr<LoopbackSession> &session,
                                      TransportError reason) {
    const std::shared_ptr<IPeerSession> handle = session;
    for (const std::shared_ptr<ISessionObserver> &observer : lockObservers()) {
        observer->onSessionClosed(handle, reason);
    }
}

// ---------------------------------------------------------------------------------------------------
// Listening and connecting
// ---------------------------------------------------------------------------------------------------

Status BackendCore::listen() {
    std::shared_ptr<BackendCore> occupant; // released after the locks
    std::lock_guard hubLock(hub_->mutex);
    std::lock_guard lock(mutex_);
    if (shutdown_) {
        return TransportError::ShuttingDown;
    }
    std::weak_ptr<BackendCore> &slot = hub_->listeners[localId_];
    occupant = slot.lock();
    if (occupant && occupant.get() != this) {
        return TransportError::AlreadyExists;
    }
    slot = weak_from_this();
    return {};
}

void BackendCore::stopListening() {
    std::lock_guard hubLock(hub_->mutex);
    if (const auto it = hub_->listeners.find(localId_); it != hub_->listeners.end() && isSelf(it->second)) {
        hub_->listeners.erase(it);
    }
}

Status BackendCore::connect(const ConnectOptions &options, ConnectCallback callback) {
    CYT_INSIGHT_SCOPE("Loopback/Connect");
    if (!callback || options.peer.isNull() || options.peer == localId_) {
        return TransportError::InvalidArgument;
    }
    // Posting under the lock guarantees the task is queued before shutdown() can stop the queue, so
    // the callback of an accepted attempt always runs.
    std::lock_guard lock(mutex_);
    if (shutdown_) {
        return TransportError::ShuttingDown;
    }
    queue_->post(Lane::Control,
                 [weak = weak_from_this(), peer = options.peer, callback = std::move(callback)] {
                     if (const std::shared_ptr<BackendCore> self = weak.lock()) {
                         self->completeConnect(peer, callback);
                     } else {
                         callback(TransportError::ShuttingDown);
                     }
                 });
    return {};
}

void BackendCore::completeConnect(const PeerId &peer, const ConnectCallback &callback) {
    std::shared_ptr<BackendCore> remote;
    std::shared_ptr<LoopbackSession> session;
    std::shared_ptr<LoopbackSession> remoteSession;
    TransportError error = TransportError::None;
    {
        // shutdown() and listen() take the hub lock too: while it is held, neither backend can shut
        // down and no competing attempt can establish a second session between the same two peers.
        std::lock_guard hubLock(hub_->mutex);
        {
            std::lock_guard lock(mutex_);
            if (shutdown_) {
                error = TransportError::ShuttingDown;
            } else if (const auto it = sessions_.find(peer); it != sessions_.end()) {
                session = it->second; // already connected: connect() is idempotent
            }
        }
        if (error == TransportError::None && !session) {
            if (const auto it = hub_->listeners.find(peer); it != hub_->listeners.end()) {
                remote = it->second.lock();
            }
            if (!remote) {
                error = TransportError::PeerUnreachable;
            } else {
                session = std::make_shared<LoopbackSession>(localId_, peer, weak_from_this(), queue_,
                                                            options_, link_);
                remoteSession = std::make_shared<LoopbackSession>(peer, localId_, remote, remote->queue_,
                                                                  remote->options_, remote->link_);
                LoopbackSession::link(session, remoteSession);
                {
                    // insert_or_assign: a session that is still closing may occupy the slot.
                    std::lock_guard lock(remote->mutex_);
                    remote->sessions_.insert_or_assign(localId_, remoteSession);
                }
                {
                    std::lock_guard lock(mutex_);
                    sessions_.insert_or_assign(peer, session);
                }
            }
        }
    }

    if (remoteSession) {
        // Queued ahead of any stream the caller opens from its callback, so the remote observers
        // hear about the session before its first protocol handler runs.
        remote->queue_->post(Lane::Control,
                             [remote, remoteSession] { remote->notifySessionOpened(remoteSession); });
        notifySessionOpened(session);
    }
    if (error != TransportError::None) {
        callback(error);
    } else {
        callback(std::shared_ptr<IPeerSession>(std::move(session)));
    }
}

std::shared_ptr<IPeerSession> BackendCore::findSession(const PeerId &peer) const {
    std::lock_guard lock(mutex_);
    const auto it = sessions_.find(peer);
    return it != sessions_.end() ? it->second : nullptr;
}

void BackendCore::sessionClosed(const std::shared_ptr<LoopbackSession> &session, TransportError reason) {
    {
        std::lock_guard lock(mutex_);
        // Compare the pointer: a newer session with the same peer may already have taken the slot.
        if (const auto it = sessions_.find(session->remotePeerId());
            it != sessions_.end() && it->second == session) {
            sessions_.erase(it);
        }
    }
    queue_->post(Lane::Control, [weak = weak_from_this(), session, reason] {
        if (const std::shared_ptr<BackendCore> self = weak.lock()) {
            self->notifySessionClosed(session, reason);
        }
    });
}

// ---------------------------------------------------------------------------------------------------
// Shutdown
// ---------------------------------------------------------------------------------------------------

void BackendCore::shutdown() {
    CYT_INSIGHT_SCOPE("Loopback/Shutdown");
    if (shutdownStarted_.exchange(true)) {
        return;
    }

    std::vector<std::shared_ptr<LoopbackSession>> sessions;
    std::thread worker;
    {
        std::lock_guard hubLock(hub_->mutex);
        if (const auto it = hub_->listeners.find(localId_);
            it != hub_->listeners.end() && isSelf(it->second)) {
            hub_->listeners.erase(it);
        }
        std::lock_guard lock(mutex_);
        shutdown_ = true;
        sessions.reserve(sessions_.size());
        for (const auto &entry : sessions_) {
            sessions.push_back(entry.second);
        }
        worker = std::move(thread_);
    }

    // Queues onClosed for every stream and the observer notifications.
    for (const std::shared_ptr<LoopbackSession> &session : sessions) {
        session->closeBoth(TransportError::ShuttingDown);
    }
    sessions.clear();

    // Traffic still on the simulated network is dropped, as by a link that went down.
    link_.delay->stop();

    // The dispatch thread runs everything that is queued, then exits.
    queue_->requestStop();
    if (worker.joinable()) {
        if (worker.get_id() == std::this_thread::get_id()) {
            worker.detach(); // called from a callback: the thread cannot wait for itself
        } else {
            worker.join();
        }
    }

    // Release the user callables, which may hold references back to the application.
    HandlerMap handlers;
    std::vector<std::weak_ptr<ISessionObserver>> observers;
    {
        std::lock_guard lock(mutex_);
        handlers.swap(handlers_);
        observers.swap(observers_);
    }
}

} // namespace cytransport::loopback::detail
