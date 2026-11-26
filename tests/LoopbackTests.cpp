// End-to-end tests of the transport contract, run on two in-memory peers ("alice" and "bob").
//
// Callbacks run on the backends' dispatch threads. Each test therefore declares the state its
// callbacks touch *before* the Pair: the Pair is destroyed first, and its destructor shuts both
// backends down, which waits for every callback to return.

#include "TestSupport.hpp"

#include <CyTransport/CyTransport.hpp>
#include <CyTransport/Loopback/LoopbackBackend.hpp>

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

using namespace cytransport;
using namespace cytransport::loopback;
using cytest::Monitor;

namespace {

constexpr std::string_view kEcho = "cytest/echo/1.0";
constexpr std::string_view kSink = "cytest/sink/1.0";
constexpr std::string_view kGate = "cytest/gate/1.0";

/// Reports the outcome of a connect() attempt, waiting for the callback when one is due.
Result<std::shared_ptr<IPeerSession>> connectAndWait(ITransportBackend &from, const PeerId &to) {
    struct State {
        Monitor monitor;
        bool done = false;
        std::shared_ptr<IPeerSession> session;
        TransportError error = TransportError::None;
    };
    // Shared with the callback, so that a timeout here cannot leave it with dangling references.
    const auto state = std::make_shared<State>();

    ConnectOptions options;
    options.peer = to;
    const Status started = from.connect(options, [state](Result<std::shared_ptr<IPeerSession>> result) {
        state->monitor.update([&] {
            state->done = true;
            if (result) {
                state->session = std::move(result).value();
            } else {
                state->error = result.error();
            }
        });
    });
    if (!started) {
        return started.error();
    }
    if (!state->monitor.waitFor([&] { return state->done; })) {
        return TransportError::Timeout;
    }
    return state->monitor.read([&]() -> Result<std::shared_ptr<IPeerSession>> {
        if (state->session) {
            return state->session;
        }
        return state->error;
    });
}

/// Two backends on a private hub; bob listens.
struct Pair {
    std::shared_ptr<LoopbackHub> hub = createLoopbackHub();
    PeerId aliceId = makeLoopbackPeerId("alice");
    PeerId bobId = makeLoopbackPeerId("bob");
    std::shared_ptr<ITransportBackend> alice;
    std::shared_ptr<ITransportBackend> bob;

    explicit Pair(const LoopbackOptions &aliceOptions = {}, const LoopbackOptions &bobOptions = {})
        : alice(createLoopbackBackend(hub, aliceId, aliceOptions)),
          bob(createLoopbackBackend(hub, bobId, bobOptions)) {
        CYT_CHECK(bob->listen());
    }

    ~Pair() {
        alice->shutdown();
        bob->shutdown();
    }

    /// Alice's session with bob.
    std::shared_ptr<IPeerSession> connect() {
        Result<std::shared_ptr<IPeerSession>> result = connectAndWait(*alice, bobId);
        CYT_REQUIRE(result);
        return std::move(result).value();
    }
};

/// Records what a stream's callbacks receive.
class StreamProbe {
public:
    StreamCallbacks callbacks() {
        StreamCallbacks handlers;
        handlers.onData = [this](std::span<const std::uint8_t> data) {
            monitor_.update([&] { received_.append(asStringView(data)); });
        };
        handlers.onWritable = [this] { monitor_.update([&] { ++writableCount_; }); };
        handlers.onClosed = [this](TransportError reason) {
            monitor_.update([&] {
                ++closedCount_;
                closeReason_ = reason;
            });
        };
        return handlers;
    }

    [[nodiscard]] bool waitReceived(std::size_t size) {
        return monitor_.waitFor([&] { return received_.size() >= size; });
    }
    [[nodiscard]] bool waitWritable(int count) {
        return monitor_.waitFor([&] { return writableCount_ >= count; });
    }
    [[nodiscard]] bool waitClosed() {
        return monitor_.waitFor([&] { return closedCount_ > 0; });
    }

    [[nodiscard]] std::string received() {
        return monitor_.read([&] { return received_; });
    }
    [[nodiscard]] int writableCount() {
        return monitor_.read([&] { return writableCount_; });
    }
    [[nodiscard]] int closedCount() {
        return monitor_.read([&] { return closedCount_; });
    }
    [[nodiscard]] TransportError closeReason() {
        return monitor_.read([&] { return closeReason_; });
    }

private:
    Monitor monitor_;
    std::string received_;
    int writableCount_ = 0;
    int closedCount_ = 0;
    TransportError closeReason_ = TransportError::None;
};

/// Holds the stream a protocol handler accepted, for the test thread to pick up.
class Accepted {
public:
    void set(const std::shared_ptr<IStream> &stream) {
        monitor_.update([&] { stream_ = stream; });
    }
    [[nodiscard]] bool wait() {
        return monitor_.waitFor([&] { return stream_ != nullptr; });
    }
    [[nodiscard]] std::shared_ptr<IStream> get() {
        return monitor_.read([&] { return stream_; });
    }

private:
    Monitor monitor_;
    std::shared_ptr<IStream> stream_;
};

/// Counts session events.
class SessionRecorder final : public ISessionObserver {
public:
    void onSessionOpened(const std::shared_ptr<IPeerSession> & /*session*/) override {
        monitor_.update([&] { ++opened_; });
    }
    void onSessionClosed(const std::shared_ptr<IPeerSession> & /*session*/, TransportError reason) override {
        monitor_.update([&] {
            ++closed_;
            closeReason_ = reason;
        });
    }

    [[nodiscard]] bool waitOpened(int count) {
        return monitor_.waitFor([&] { return opened_ >= count; });
    }
    [[nodiscard]] bool waitClosed(int count) {
        return monitor_.waitFor([&] { return closed_ >= count; });
    }
    [[nodiscard]] int opened() {
        return monitor_.read([&] { return opened_; });
    }
    [[nodiscard]] int closed() {
        return monitor_.read([&] { return closed_; });
    }
    [[nodiscard]] TransportError closeReason() {
        return monitor_.read([&] { return closeReason_; });
    }

private:
    Monitor monitor_;
    int opened_ = 0;
    int closed_ = 0;
    TransportError closeReason_ = TransportError::None;
};

} // namespace

// ---------------------------------------------------------------------------------------------------
// Sessions
// ---------------------------------------------------------------------------------------------------

CYT_TEST(connect_establishes_one_session_seen_by_both_peers) {
    const auto aliceEvents = std::make_shared<SessionRecorder>();
    const auto bobEvents = std::make_shared<SessionRecorder>();
    Pair pair;
    pair.alice->addSessionObserver(aliceEvents);
    pair.bob->addSessionObserver(bobEvents);

    CYT_CHECK(pair.alice->name() == "loopback");
    CYT_CHECK(pair.alice->localPeerId() == pair.aliceId);
    CYT_CHECK(pair.alice->findSession(pair.bobId) == nullptr);

    const std::shared_ptr<IPeerSession> session = pair.connect();
    CYT_CHECK(session->isConnected());
    CYT_CHECK(session->localPeerId() == pair.aliceId);
    CYT_CHECK(session->remotePeerId() == pair.bobId);
    CYT_CHECK(session->metrics().mode == ConnectionMode::Loopback);
    CYT_CHECK(pair.alice->findSession(pair.bobId) == session);

    const std::shared_ptr<IPeerSession> bobSide = pair.bob->findSession(pair.aliceId);
    CYT_REQUIRE(bobSide != nullptr);
    CYT_CHECK(bobSide->remotePeerId() == pair.aliceId);
    CYT_CHECK(aliceEvents->waitOpened(1));
    CYT_CHECK(bobEvents->waitOpened(1));

    // connect() is idempotent, from either side: the existing session is returned.
    CYT_CHECK(pair.connect() == session);
    const Result<std::shared_ptr<IPeerSession>> reverse = connectAndWait(*pair.bob, pair.aliceId);
    CYT_REQUIRE(reverse);
    CYT_CHECK(*reverse == bobSide);
    CYT_CHECK(aliceEvents->opened() == 1);
    CYT_CHECK(bobEvents->opened() == 1);
}

CYT_TEST(connect_reports_failures) {
    Pair pair;
    CYT_CHECK(connectAndWait(*pair.alice, makeLoopbackPeerId("nobody")).error() ==
              TransportError::PeerUnreachable);
    CYT_CHECK(connectAndWait(*pair.alice, pair.aliceId).error() == TransportError::InvalidArgument);
    CYT_CHECK(connectAndWait(*pair.alice, PeerId{}).error() == TransportError::InvalidArgument);

    ConnectOptions options;
    options.peer = pair.bobId;
    CYT_CHECK(pair.alice->connect(options, nullptr).error() == TransportError::InvalidArgument);

    // A peer that stopped listening is unreachable; one identity listens once per hub.
    pair.bob->stopListening();
    CYT_CHECK(connectAndWait(*pair.alice, pair.bobId).error() == TransportError::PeerUnreachable);
    CYT_CHECK(pair.bob->listen());
    CYT_CHECK(pair.bob->listen());
    const std::shared_ptr<ITransportBackend> impostor = createLoopbackBackend(pair.hub, pair.bobId);
    CYT_CHECK(impostor->listen().error() == TransportError::AlreadyExists);

    pair.alice->shutdown();
    CYT_CHECK(connectAndWait(*pair.alice, pair.bobId).error() == TransportError::ShuttingDown);
}

CYT_TEST(session_close_ends_streams_and_notifies_observers) {
    const auto aliceEvents = std::make_shared<SessionRecorder>();
    const auto bobEvents = std::make_shared<SessionRecorder>();
    StreamProbe aliceProbe;
    StreamProbe bobProbe;
    Pair pair;
    pair.alice->addSessionObserver(aliceEvents);
    pair.bob->addSessionObserver(bobEvents);
    CYT_REQUIRE(pair.bob->registerProtocolHandler(
        kSink, [&](const std::shared_ptr<IPeerSession> &, const std::shared_ptr<IStream> &stream) {
            stream->setCallbacks(bobProbe.callbacks());
        }));

    const std::shared_ptr<IPeerSession> session = pair.connect();
    Result<std::shared_ptr<IStream>> opened = session->openStream(kSink);
    CYT_REQUIRE(opened);
    const std::shared_ptr<IStream> stream = *opened;
    stream->setCallbacks(aliceProbe.callbacks());
    CYT_REQUIRE(stream->send(asBytes("x")));
    CYT_REQUIRE(bobProbe.waitReceived(1));

    session->close();
    session->close(); // idempotent

    // The local effects are immediate.
    CYT_CHECK(!session->isConnected());
    CYT_CHECK(!stream->isOpen());
    CYT_CHECK(pair.alice->findSession(pair.bobId) == nullptr);
    CYT_CHECK(pair.bob->findSession(pair.aliceId) == nullptr);
    CYT_CHECK(stream->send(asBytes("x")).error() == TransportError::Disconnected);
    CYT_CHECK(session->openStream(kSink).error() == TransportError::Disconnected);
    CYT_CHECK(session->sendDatagram(1, asBytes("x")).error() == TransportError::Disconnected);

    // The notifications follow.
    CYT_REQUIRE(aliceProbe.waitClosed());
    CYT_REQUIRE(bobProbe.waitClosed());
    CYT_CHECK(aliceProbe.closeReason() == TransportError::Disconnected);
    CYT_CHECK(bobProbe.closeReason() == TransportError::Disconnected);
    CYT_REQUIRE(aliceEvents->waitClosed(1));
    CYT_REQUIRE(bobEvents->waitClosed(1));
    CYT_CHECK(aliceEvents->closeReason() == TransportError::None);
    CYT_CHECK(bobEvents->closeReason() == TransportError::Disconnected);

    // Reconnecting creates a new session.
    const std::shared_ptr<IPeerSession> again = pair.connect();
    CYT_CHECK(again != session);
    CYT_CHECK(again->isConnected());
}

CYT_TEST(shutdown_delivers_every_notification_before_returning) {
    const auto aliceEvents = std::make_shared<SessionRecorder>();
    const auto bobEvents = std::make_shared<SessionRecorder>();
    StreamProbe aliceProbe;
    StreamProbe bobProbe;
    Pair pair;
    pair.alice->addSessionObserver(aliceEvents);
    pair.bob->addSessionObserver(bobEvents);
    CYT_REQUIRE(pair.bob->registerProtocolHandler(
        kSink, [&](const std::shared_ptr<IPeerSession> &, const std::shared_ptr<IStream> &stream) {
            stream->setCallbacks(bobProbe.callbacks());
        }));

    const std::shared_ptr<IPeerSession> session = pair.connect();
    Result<std::shared_ptr<IStream>> opened = session->openStream(kSink);
    CYT_REQUIRE(opened);
    (*opened)->setCallbacks(aliceProbe.callbacks());
    CYT_REQUIRE((*opened)->send(asBytes("x")));
    CYT_REQUIRE(bobProbe.waitReceived(1));

    pair.bob->shutdown();

    // No waiting here: bob's callbacks have all run by the time shutdown() returns.
    CYT_CHECK(bobProbe.closedCount() == 1);
    CYT_CHECK(bobProbe.closeReason() == TransportError::Disconnected);
    CYT_CHECK(bobEvents->closed() == 1);
    CYT_CHECK(bobEvents->closeReason() == TransportError::ShuttingDown);

    // Alice learns about it asynchronously, on her own thread.
    CYT_REQUIRE(aliceProbe.waitClosed());
    CYT_CHECK(aliceProbe.closeReason() == TransportError::Disconnected);
    CYT_REQUIRE(aliceEvents->waitClosed(1));
    CYT_CHECK(aliceEvents->closeReason() == TransportError::Disconnected);
    CYT_CHECK(!session->isConnected());

    // A backend that was shut down refuses everything and is gone from the hub.
    CYT_CHECK(pair.bob->listen().error() == TransportError::ShuttingDown);
    CYT_CHECK(pair.bob->registerProtocolHandler(kEcho, [](const auto &, const auto &) {}).error() ==
              TransportError::ShuttingDown);
    CYT_CHECK(pair.bob->findSession(pair.aliceId) == nullptr);
    CYT_CHECK(connectAndWait(*pair.alice, pair.bobId).error() == TransportError::PeerUnreachable);
    pair.bob->shutdown(); // idempotent
}

CYT_TEST(shutdown_from_inside_a_callback_returns_and_still_notifies) {
    // shutdown() called on bob's own dispatch thread cannot wait for that thread: nothing joins it,
    // so the state its last callbacks touch is shared with them instead of living on this stack.
    struct State {
        Monitor monitor;
        bool aliceClosed = false;
        bool bobClosed = false;
    };
    const auto state = std::make_shared<State>();
    Pair pair;
    CYT_REQUIRE(pair.bob->registerProtocolHandler(
        kSink, [state, weakBob = std::weak_ptr<ITransportBackend>(pair.bob)](
                   const std::shared_ptr<IPeerSession> &, const std::shared_ptr<IStream> &stream) {
            StreamCallbacks callbacks;
            callbacks.onData = [weakBob](std::span<const std::uint8_t>) {
                if (const std::shared_ptr<ITransportBackend> bob = weakBob.lock()) {
                    bob->shutdown();
                }
            };
            callbacks.onClosed = [state](TransportError) {
                state->monitor.update([&] { state->bobClosed = true; });
            };
            stream->setCallbacks(std::move(callbacks));
        }));

    const std::shared_ptr<IPeerSession> session = pair.connect();
    Result<std::shared_ptr<IStream>> opened = session->openStream(kSink);
    CYT_REQUIRE(opened);
    StreamCallbacks callbacks;
    callbacks.onClosed = [state](TransportError) {
        state->monitor.update([&] { state->aliceClosed = true; });
    };
    (*opened)->setCallbacks(std::move(callbacks));
    CYT_REQUIRE((*opened)->send(asBytes("stop")));

    // Both sides are still told that the stream ended.
    CYT_REQUIRE(state->monitor.waitFor([&] { return state->aliceClosed && state->bobClosed; }));
    CYT_CHECK(!session->isConnected());
    CYT_CHECK(pair.bob->listen().error() == TransportError::ShuttingDown);
}

// ---------------------------------------------------------------------------------------------------
// Streams
// ---------------------------------------------------------------------------------------------------

CYT_TEST(stream_carries_data_both_ways_and_closes_gracefully) {
    StreamProbe aliceProbe;
    StreamProbe bobProbe;
    Pair pair;
    CYT_REQUIRE(pair.bob->registerProtocolHandler(
        kEcho, [&](const std::shared_ptr<IPeerSession> &session, const std::shared_ptr<IStream> &stream) {
            CYT_CHECK(session->remotePeerId() == pair.aliceId);
            CYT_CHECK(stream->protocolId() == kEcho);
            CYT_CHECK(stream->priority() == StreamPriority::High);
            CYT_CHECK(stream->session() == session);

            // Echo: record, then send back. The stream is captured weakly, as the contract advises.
            StreamCallbacks callbacks = bobProbe.callbacks();
            callbacks.onData = [record = std::move(callbacks.onData),
                                weak = std::weak_ptr<IStream>(stream)](std::span<const std::uint8_t> data) {
                record(data);
                if (const std::shared_ptr<IStream> echo = weak.lock()) {
                    CYT_CHECK(echo->send(data));
                }
            };
            stream->setCallbacks(std::move(callbacks));
        }));

    const std::shared_ptr<IPeerSession> session = pair.connect();
    Result<std::shared_ptr<IStream>> opened = session->openStream(kEcho, StreamPriority::High);
    CYT_REQUIRE(opened);
    const std::shared_ptr<IStream> stream = *opened;
    stream->setCallbacks(aliceProbe.callbacks());
    CYT_CHECK(stream->isOpen());
    CYT_CHECK(stream->protocolId() == kEcho);
    CYT_CHECK(stream->priority() == StreamPriority::High);
    CYT_CHECK(stream->session() == session);

    CYT_REQUIRE(stream->send(asBytes("hello ")));
    CYT_REQUIRE(stream->send({})); // an empty send is accepted and sends nothing
    CYT_REQUIRE(stream->send(asBytes("world")));
    CYT_REQUIRE(aliceProbe.waitReceived(11));
    CYT_CHECK(aliceProbe.received() == "hello world");
    CYT_CHECK(bobProbe.received() == "hello world");

    const LinkMetrics metrics = session->metrics();
    CYT_CHECK(metrics.bytesSent == 11);
    CYT_CHECK(metrics.bytesReceived == 11);

    stream->close();
    stream->close(); // idempotent
    CYT_CHECK(!stream->isOpen());
    CYT_CHECK(stream->send(asBytes("late")).error() == TransportError::StreamClosed);

    // Both sides are told once, with the reason of a graceful close.
    CYT_REQUIRE(aliceProbe.waitClosed());
    CYT_REQUIRE(bobProbe.waitClosed());
    CYT_CHECK(aliceProbe.closeReason() == TransportError::None);
    CYT_CHECK(bobProbe.closeReason() == TransportError::None);
    CYT_CHECK(session->isConnected());

    pair.alice->shutdown();
    pair.bob->shutdown();
    CYT_CHECK(aliceProbe.closedCount() == 1);
    CYT_CHECK(bobProbe.closedCount() == 1);
}

CYT_TEST(data_and_close_sent_before_callbacks_are_installed_are_not_lost) {
    StreamProbe aliceProbe;
    StreamProbe bobProbe;
    Accepted accepted;
    Pair pair;
    CYT_REQUIRE(pair.bob->registerProtocolHandler(
        kSink, [&](const std::shared_ptr<IPeerSession> &, const std::shared_ptr<IStream> &stream) {
            accepted.set(stream); // no callbacks yet
        }));

    const std::shared_ptr<IPeerSession> session = pair.connect();
    Result<std::shared_ptr<IStream>> opened = session->openStream(kSink);
    CYT_REQUIRE(opened);
    (*opened)->setCallbacks(aliceProbe.callbacks());
    CYT_REQUIRE((*opened)->send(asBytes("early")));
    (*opened)->close();
    CYT_REQUIRE(aliceProbe.waitClosed());

    // Bob installs his callbacks long after alice has finished.
    CYT_REQUIRE(accepted.wait());
    const std::shared_ptr<IStream> bobStream = accepted.get();
    CYT_CHECK(!bobStream->isOpen());
    CYT_CHECK(bobProbe.received().empty());
    bobStream->setCallbacks(bobProbe.callbacks());
    CYT_REQUIRE(bobProbe.waitClosed());
    CYT_CHECK(bobProbe.received() == "early");
    CYT_CHECK(bobProbe.closeReason() == TransportError::None);
}

CYT_TEST(protocols_without_a_handler_are_refused) {
    StreamProbe probe;
    StreamProbe secondProbe;
    Pair pair;
    const auto accept = [](const std::shared_ptr<IPeerSession> &, const std::shared_ptr<IStream> &stream) {
        stream->close();
    };
    CYT_CHECK(pair.bob->registerProtocolHandler(kEcho, accept));
    CYT_CHECK(pair.bob->registerProtocolHandler(kEcho, accept).error() == TransportError::AlreadyExists);
    CYT_CHECK(pair.bob->registerProtocolHandler("not valid", accept).error() ==
              TransportError::InvalidArgument);
    CYT_CHECK(pair.bob->registerProtocolHandler(kSink, nullptr).error() == TransportError::InvalidArgument);

    const std::shared_ptr<IPeerSession> session = pair.connect();
    CYT_CHECK(session->openStream("").error() == TransportError::InvalidArgument);
    CYT_CHECK(session->openStream("not valid").error() == TransportError::InvalidArgument);

    // Opening succeeds locally; the refusal arrives as the close reason.
    Result<std::shared_ptr<IStream>> opened = session->openStream("cytest/unknown/1.0");
    CYT_REQUIRE(opened);
    (*opened)->setCallbacks(probe.callbacks());
    CYT_REQUIRE(probe.waitClosed());
    CYT_CHECK(probe.closeReason() == TransportError::ProtocolNotSupported);
    CYT_CHECK((*opened)->send(asBytes("x")).error() == TransportError::StreamClosed);

    // The same happens once a handler has been unregistered.
    pair.bob->unregisterProtocolHandler(kEcho);
    pair.bob->unregisterProtocolHandler(kEcho); // no effect
    Result<std::shared_ptr<IStream>> second = session->openStream(kEcho);
    CYT_REQUIRE(second);
    (*second)->setCallbacks(secondProbe.callbacks());
    CYT_REQUIRE(secondProbe.waitClosed());
    CYT_CHECK(secondProbe.closeReason() == TransportError::ProtocolNotSupported);
}

CYT_TEST(backpressure_refuses_a_full_stream_then_signals_writable) {
    StreamProbe aliceProbe;
    StreamProbe bobProbe;
    Accepted accepted;
    LoopbackOptions bobOptions;
    bobOptions.streamReceiveWindow = 4096;
    Pair pair({}, bobOptions);
    CYT_REQUIRE(pair.bob->registerProtocolHandler(
        kSink, [&](const std::shared_ptr<IPeerSession> &, const std::shared_ptr<IStream> &stream) {
            stream->setReadEnabled(false); // bob is not ready to consume
            stream->setCallbacks(bobProbe.callbacks());
            accepted.set(stream);
        }));

    const std::shared_ptr<IPeerSession> session = pair.connect();
    Result<std::shared_ptr<IStream>> opened = session->openStream(kSink, StreamPriority::Background);
    CYT_REQUIRE(opened);
    const std::shared_ptr<IStream> stream = *opened;
    stream->setCallbacks(aliceProbe.callbacks());
    CYT_REQUIRE(accepted.wait());

    // Alice writes 1 KiB chunks until the stream pushes back.
    std::string expected;
    TransportError refusal = TransportError::None;
    for (int i = 0; i < 64 && refusal == TransportError::None; ++i) {
        const std::string chunk(1024, static_cast<char>('a' + i % 26));
        const Status status = stream->send(asBytes(chunk));
        if (status) {
            expected += chunk;
        } else {
            refusal = status.error();
        }
    }
    CYT_CHECK(refusal == TransportError::BufferFull);
    CYT_CHECK(expected.size() == 4096); // exactly bob's receive window
    CYT_CHECK(stream->isOpen());        // BufferFull is not an error state
    CYT_CHECK(stream->send(asBytes("more")).error() == TransportError::BufferFull);
    CYT_CHECK(aliceProbe.writableCount() == 0);
    CYT_CHECK(bobProbe.received().empty());

    // Bob starts reading: he receives everything, and alice is told she may write again.
    accepted.get()->setReadEnabled(true);
    CYT_REQUIRE(aliceProbe.waitWritable(1));
    CYT_REQUIRE(bobProbe.waitReceived(expected.size()));

    const std::string tail(1024, '#');
    CYT_REQUIRE(stream->send(asBytes(tail)));
    expected += tail;
    CYT_REQUIRE(bobProbe.waitReceived(expected.size()));
    CYT_CHECK(bobProbe.received() == expected); // nothing lost, nothing reordered
    CYT_CHECK(aliceProbe.writableCount() == 1); // one signal per BufferFull episode
}

CYT_TEST(abort_resets_both_sides_and_discards_unread_data) {
    StreamProbe aliceProbe;
    StreamProbe bobProbe;
    Accepted accepted;
    Pair pair;
    CYT_REQUIRE(pair.bob->registerProtocolHandler(
        kSink, [&](const std::shared_ptr<IPeerSession> &, const std::shared_ptr<IStream> &stream) {
            stream->setReadEnabled(false);
            stream->setCallbacks(bobProbe.callbacks());
            accepted.set(stream);
        }));

    const std::shared_ptr<IPeerSession> session = pair.connect();
    Result<std::shared_ptr<IStream>> opened = session->openStream(kSink);
    CYT_REQUIRE(opened);
    (*opened)->setCallbacks(aliceProbe.callbacks());
    CYT_REQUIRE(accepted.wait());
    CYT_REQUIRE((*opened)->send(asBytes("never read")));

    (*opened)->abort();

    // The reset is reported at once, even though bob had paused reading.
    CYT_REQUIRE(aliceProbe.waitClosed());
    CYT_REQUIRE(bobProbe.waitClosed());
    CYT_CHECK(aliceProbe.closeReason() == TransportError::StreamReset);
    CYT_CHECK(bobProbe.closeReason() == TransportError::StreamReset);
    CYT_CHECK(bobProbe.received().empty());
    CYT_CHECK(accepted.get()->send(asBytes("x")).error() == TransportError::StreamClosed);
}

CYT_TEST(realtime_streams_are_served_before_background_ones) {
    Monitor monitor;
    std::vector<std::string> order;
    int acceptedCount = 0;
    bool gateEntered = false;
    bool gateOpen = false;
    Pair pair;

    // A stream whose callback holds bob's dispatch thread until the test opens the gate.
    CYT_REQUIRE(pair.bob->registerProtocolHandler(
        kGate, [&](const std::shared_ptr<IPeerSession> &, const std::shared_ptr<IStream> &stream) {
            StreamCallbacks callbacks;
            callbacks.onData = [&](std::span<const std::uint8_t>) {
                monitor.update([&] { gateEntered = true; });
                CYT_CHECK(monitor.waitFor([&] { return gateOpen; }));
            };
            stream->setCallbacks(std::move(callbacks));
            monitor.update([&] { ++acceptedCount; });
        }));
    CYT_REQUIRE(pair.bob->registerProtocolHandler(
        kSink, [&](const std::shared_ptr<IPeerSession> &, const std::shared_ptr<IStream> &stream) {
            StreamCallbacks callbacks;
            callbacks.onData = [&, priority = stream->priority()](std::span<const std::uint8_t>) {
                monitor.update([&] { order.emplace_back(toString(priority)); });
            };
            stream->setCallbacks(std::move(callbacks));
            monitor.update([&] { ++acceptedCount; });
        }));

    const std::shared_ptr<IPeerSession> session = pair.connect();
    Result<std::shared_ptr<IStream>> gate = session->openStream(kGate);
    Result<std::shared_ptr<IStream>> background = session->openStream(kSink, StreamPriority::Background);
    Result<std::shared_ptr<IStream>> realtime = session->openStream(kSink, StreamPriority::Realtime);
    CYT_REQUIRE(gate && background && realtime);
    CYT_REQUIRE(monitor.waitFor([&] { return acceptedCount == 3; }));

    // While bob is busy, the background stream is written first, the realtime stream second.
    CYT_REQUIRE((*gate)->send(asBytes("hold")));
    CYT_REQUIRE(monitor.waitFor([&] { return gateEntered; }));
    CYT_REQUIRE((*background)->send(asBytes("bulk")));
    CYT_REQUIRE((*realtime)->send(asBytes("urgent")));
    monitor.update([&] { gateOpen = true; });

    // Delivery follows priority, not arrival order.
    CYT_REQUIRE(monitor.waitFor([&] { return order.size() == 2; }));
    CYT_CHECK(order[0] == "Realtime");
    CYT_CHECK(order[1] == "Background");
}

// ---------------------------------------------------------------------------------------------------
// Datagrams
// ---------------------------------------------------------------------------------------------------

CYT_TEST(datagrams_are_delivered_whole_to_the_handler_of_their_channel) {
    Monitor monitor;
    std::vector<std::pair<int, std::string>> bobReceived;
    std::string aliceReceived;
    bool markerSeen = false;
    Pair pair;
    const std::shared_ptr<IPeerSession> session = pair.connect();
    const std::shared_ptr<IPeerSession> bobSide = pair.bob->findSession(pair.aliceId);
    CYT_REQUIRE(bobSide != nullptr);
    CYT_CHECK(session->maxDatagramSize() == 1200);

    bobSide->setDatagramHandler(7, [&, weak = std::weak_ptr<IPeerSession>(bobSide)](
                                       std::uint8_t channelId, std::span<const std::uint8_t> payload) {
        monitor.update([&] { bobReceived.emplace_back(channelId, std::string(asStringView(payload))); });
        if (const std::shared_ptr<IPeerSession> reply = weak.lock()) {
            CYT_CHECK(reply->sendDatagram(7, asBytes("pong")));
        }
    });
    session->setDatagramHandler(7, [&](std::uint8_t, std::span<const std::uint8_t> payload) {
        monitor.update([&] { aliceReceived = asStringView(payload); });
    });

    CYT_REQUIRE(session->sendDatagram(9, asBytes("nobody listens on channel 9")));
    CYT_REQUIRE(session->sendDatagram(7, asBytes("ping")));
    CYT_REQUIRE(monitor.waitFor([&] { return aliceReceived == "pong"; }));
    const auto received = monitor.read([&] { return bobReceived; });
    CYT_REQUIRE(received.size() == 1);
    CYT_CHECK(received[0].first == 7);
    CYT_CHECK(received[0].second == "ping");

    // Size limits are enforced on the sender.
    CYT_CHECK(session->sendDatagram(7, std::vector<std::uint8_t>(1200)));
    CYT_CHECK(session->sendDatagram(7, std::vector<std::uint8_t>(1201)).error() ==
              TransportError::MessageTooLarge);
    CYT_REQUIRE(monitor.waitFor([&] { return bobReceived.size() == 2; }));
    CYT_CHECK(monitor.read([&] { return bobReceived[1].second.size(); }) == 1200);

    // Removing the handler stops the delivery. The loopback keeps datagrams in order, so once the
    // marker sent on channel 8 has arrived, the one sent before it on channel 7 has been processed.
    bobSide->setDatagramHandler(7, nullptr);
    bobSide->setDatagramHandler(
        8, [&](std::uint8_t, std::span<const std::uint8_t>) { monitor.update([&] { markerSeen = true; }); });
    CYT_CHECK(session->sendDatagram(7, asBytes("unheard")));
    CYT_CHECK(session->sendDatagram(8, asBytes("marker")));
    CYT_REQUIRE(monitor.waitFor([&] { return markerSeen; }));
    CYT_CHECK(monitor.read([&] { return bobReceived.size(); }) == 2);
}

CYT_TEST(a_full_datagram_queue_drops_silently_and_shows_in_the_metrics) {
    Monitor monitor;
    int received = 0;
    bool gateEntered = false;
    bool gateOpen = false;
    bool markerSeen = false;
    LoopbackOptions bobOptions;
    bobOptions.datagramQueueCapacity = 4;
    Pair pair({}, bobOptions);
    const std::shared_ptr<IPeerSession> session = pair.connect();
    const std::shared_ptr<IPeerSession> bobSide = pair.bob->findSession(pair.aliceId);
    CYT_REQUIRE(bobSide != nullptr);

    // The first datagram holds bob's dispatch thread, so the following ones pile up in his queue.
    bobSide->setDatagramHandler(1, [&](std::uint8_t, std::span<const std::uint8_t>) {
        bool first = false;
        monitor.update([&] {
            first = received++ == 0;
            gateEntered = true;
        });
        if (first) {
            CYT_CHECK(monitor.waitFor([&] { return gateOpen; }));
        }
    });

    CYT_REQUIRE(session->sendDatagram(1, asBytes("first")));
    CYT_REQUIRE(monitor.waitFor([&] { return gateEntered; }));
    for (int i = 0; i < 10; ++i) {
        CYT_CHECK(session->sendDatagram(1, asBytes("burst"))); // the sender is never told about a drop
    }
    monitor.update([&] { gateOpen = true; });

    // 11 sent: the first one, 4 queued, 6 dropped.
    CYT_REQUIRE(monitor.waitFor([&] { return received == 5; }));
    const double loss = session->metrics().packetLossRatio;
    CYT_CHECK(loss > 0.54 && loss < 0.55);

    // The queue has drained and accepts datagrams again. The loopback keeps them in order, so once
    // this marker has arrived, nothing sent before it is still on its way.
    bobSide->setDatagramHandler(
        2, [&](std::uint8_t, std::span<const std::uint8_t>) { monitor.update([&] { markerSeen = true; }); });
    CYT_REQUIRE(session->sendDatagram(2, asBytes("marker")));
    CYT_REQUIRE(monitor.waitFor([&] { return markerSeen; }));
    CYT_CHECK(monitor.read([&] { return received; }) == 5);
}

CYT_TEST(a_session_without_datagram_support_says_so) {
    LoopbackOptions options;
    options.maxDatagramSize = 0;
    Pair pair(options, options);
    const std::shared_ptr<IPeerSession> session = pair.connect();
    CYT_CHECK(session->maxDatagramSize() == 0);
    CYT_CHECK(session->sendDatagram(1, asBytes("x")).error() == TransportError::NotSupported);
}
