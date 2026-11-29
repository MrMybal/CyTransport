// End-to-end tests of the transport contract, run on two in-memory peers ("alice" and "bob").
//
// Callbacks run on the backends' dispatch threads. Each test therefore declares the state its
// callbacks touch *before* the Pair: the Pair is destroyed first, and its destructor shuts both
// backends down, which waits for every callback to return.

#include "Probes.hpp"
#include "TestSupport.hpp"

#include <CyTransport/CyTransport.hpp>
#include <CyTransport/Loopback/LoopbackBackend.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace cytransport;
using namespace cytransport::loopback;
using cytest::Accepted;
using cytest::connectAndWait;
using cytest::Monitor;
using cytest::SessionRecorder;
using cytest::StreamProbe;

namespace {

constexpr std::string_view kEcho = "cytest/echo/1.0";
constexpr std::string_view kSink = "cytest/sink/1.0";
constexpr std::string_view kGate = "cytest/gate/1.0";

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

// ---------------------------------------------------------------------------------------------------
// Network simulation
// ---------------------------------------------------------------------------------------------------

namespace {

using SteadyClock = std::chrono::steady_clock;

/// Sends `count` numbered datagrams from alice to bob under `conditions` and returns, in arrival
/// order, the sequence number and one-way delay in milliseconds of each delivery (duplicates
/// included).
std::vector<std::pair<int, double>> runDatagramScenario(const NetworkSimConfig &conditions, int count) {
    Monitor monitor;
    std::vector<std::pair<int, double>> arrivals;
    bool markerSeen = false;
    LoopbackOptions aliceOptions;
    aliceOptions.networkSim = conditions;
    Pair pair(aliceOptions, {});
    const std::shared_ptr<IPeerSession> session = pair.connect();
    const std::shared_ptr<IPeerSession> bobSide = pair.bob->findSession(pair.aliceId);
    CYT_REQUIRE(bobSide != nullptr);
    const SteadyClock::time_point origin = SteadyClock::now();
    bobSide->setDatagramHandler(1, [&](std::uint8_t, std::span<const std::uint8_t> payload) {
        int sequence = 0;
        std::int64_t sentAt = 0;
        std::memcpy(&sequence, payload.data(), sizeof(sequence));
        std::memcpy(&sentAt, payload.data() + sizeof(sequence), sizeof(sentAt));
        const double delayMs =
            std::chrono::duration<double, std::milli>(SteadyClock::now() - origin).count() -
            static_cast<double>(sentAt) / 1000.0;
        monitor.update([&] { arrivals.emplace_back(sequence, delayMs); });
    });
    bobSide->setDatagramHandler(
        2, [&](std::uint8_t, std::span<const std::uint8_t>) { monitor.update([&] { markerSeen = true; }); });
    for (int i = 0; i < count; ++i) {
        std::array<std::uint8_t, sizeof(int) + sizeof(std::int64_t)> payload{};
        const std::int64_t sentAt =
            std::chrono::duration_cast<std::chrono::microseconds>(SteadyClock::now() - origin).count();
        std::memcpy(payload.data(), &i, sizeof(i));
        std::memcpy(payload.data() + sizeof(i), &sentAt, sizeof(sentAt));
        CYT_CHECK(session->sendDatagram(1, payload));
    }
    // Turn the simulation off and wait past the worst delay: the marker then arrives last.
    CYT_REQUIRE(setLoopbackNetworkSim(*pair.alice, NetworkSimConfig{}));
    const auto worst = static_cast<int>(conditions.latencyMs + 3 * conditions.jitterMs) + 150;
    std::this_thread::sleep_for(std::chrono::milliseconds{worst});
    CYT_REQUIRE(session->sendDatagram(2, asBytes("marker")));
    CYT_REQUIRE(monitor.waitFor([&] { return markerSeen; }));
    return monitor.read([&] { return arrivals; });
}

} // namespace

CYT_TEST(network_sim_delays_and_drops_datagrams_deterministically) {
    NetworkSimConfig conditions;
    conditions.enabled = true;
    conditions.latencyMs = 40;
    conditions.packetLossRatio = 0.3;
    conditions.seed = 1234;

    const auto first = runDatagramScenario(conditions, 200);
    const auto second = runDatagramScenario(conditions, 200);

    // About 30 % are lost, the same ones on both runs.
    CYT_CHECK(first.size() > 110 && first.size() < 170);
    CYT_REQUIRE(first.size() == second.size());
    for (std::size_t i = 0; i < first.size(); ++i) {
        CYT_CHECK(first[i].first == second[i].first);
    }
    // Nothing arrives before the simulated latency; without jitter nothing is reordered.
    for (std::size_t i = 0; i < first.size(); ++i) {
        CYT_CHECK(first[i].second >= 39.0);
        if (i > 0) {
            CYT_CHECK(first[i].first > first[i - 1].first);
        }
    }
    // Another seed loses other datagrams.
    conditions.seed = 99;
    const auto third = runDatagramScenario(conditions, 200);
    bool differs = third.size() != first.size();
    for (std::size_t i = 0; !differs && i < first.size(); ++i) {
        differs = first[i].first != third[i].first;
    }
    CYT_CHECK(differs);
}

CYT_TEST(network_sim_duplicates_and_reorders_datagrams) {
    NetworkSimConfig conditions;
    conditions.enabled = true;
    conditions.latencyMs = 5;
    conditions.duplicateRatio = 1.0;
    const auto duplicated = runDatagramScenario(conditions, 50);
    CYT_CHECK(duplicated.size() == 100); // every datagram twice

    conditions.duplicateRatio = 0.0;
    conditions.reorderRatio = 0.5;
    const auto reordered = runDatagramScenario(conditions, 100);
    CYT_CHECK(reordered.size() == 100);
    int inversions = 0;
    for (std::size_t i = 1; i < reordered.size(); ++i) {
        inversions += reordered[i].first < reordered[i - 1].first ? 1 : 0;
    }
    CYT_CHECK(inversions > 5);
}

CYT_TEST(network_sim_keeps_streams_reliable_and_ordered) {
    Monitor monitor;
    std::string received;
    bool closed = false;
    bool writable = false;
    TransportError reason = TransportError::InternalError;
    LoopbackOptions aliceOptions;
    aliceOptions.networkSim.enabled = true;
    aliceOptions.networkSim.latencyMs = 30;
    aliceOptions.networkSim.jitterMs = 10;
    aliceOptions.networkSim.packetLossRatio = 0.2;
    LoopbackOptions bobOptions;
    bobOptions.streamReceiveWindow = 16 * 1024;
    Pair pair(aliceOptions, bobOptions);
    CYT_REQUIRE(pair.bob->registerProtocolHandler(
        kSink, [&](const std::shared_ptr<IPeerSession> &, const std::shared_ptr<IStream> &stream) {
            StreamCallbacks callbacks;
            callbacks.onData = [&](std::span<const std::uint8_t> data) {
                monitor.update([&] { received.append(asStringView(data)); });
            };
            callbacks.onClosed = [&](TransportError why) {
                monitor.update([&] {
                    closed = true;
                    reason = why;
                });
            };
            stream->setCallbacks(std::move(callbacks));
        }));

    const std::shared_ptr<IPeerSession> session = pair.connect();
    Result<std::shared_ptr<IStream>> opened = session->openStream(kSink);
    CYT_REQUIRE(opened);
    const std::shared_ptr<IStream> stream = *opened;
    StreamCallbacks callbacks;
    callbacks.onWritable = [&] { monitor.update([&] { writable = true; }); };
    stream->setCallbacks(std::move(callbacks));

    const SteadyClock::time_point start = SteadyClock::now();
    std::string expected;
    for (int i = 0; i < 100; ++i) {
        const std::string chunk(2000, static_cast<char>('A' + i % 26));
        Status status = stream->send(asBytes(chunk));
        while (!status) {
            CYT_REQUIRE(status.error() == TransportError::BufferFull); // bytes in flight count in the window
            CYT_REQUIRE(monitor.waitFor([&] { return writable; }));
            monitor.update([&] { writable = false; });
            status = stream->send(asBytes(chunk));
        }
        expected += chunk;
    }
    stream->close();

    // Every byte, in order, then the graceful close behind them.
    CYT_REQUIRE(monitor.waitFor([&] { return closed; }, std::chrono::seconds{30}));
    CYT_CHECK(reason == TransportError::None);
    CYT_CHECK(monitor.read([&] { return received; }) == expected);
    CYT_CHECK(SteadyClock::now() - start >= std::chrono::milliseconds{20});
}

CYT_TEST(network_sim_can_be_changed_at_run_time) {
    Monitor monitor;
    int received = 0;
    LoopbackOptions aliceOptions;
    aliceOptions.networkSim.enabled = true;
    aliceOptions.networkSim.packetLossRatio = 1.0; // a dead link
    Pair pair(aliceOptions, {});
    const std::shared_ptr<IPeerSession> session = pair.connect();
    const std::shared_ptr<IPeerSession> bobSide = pair.bob->findSession(pair.aliceId);
    CYT_REQUIRE(bobSide != nullptr);
    bobSide->setDatagramHandler(
        1, [&](std::uint8_t, std::span<const std::uint8_t>) { monitor.update([&] { ++received; }); });

    for (int i = 0; i < 20; ++i) {
        CYT_CHECK(session->sendDatagram(1, asBytes("lost")));
    }
    CYT_CHECK(session->metrics().packetLossRatio == 1.0);

    // Healing the link takes effect at once.
    CYT_REQUIRE(setLoopbackNetworkSim(*pair.alice, NetworkSimConfig{}));
    CYT_CHECK(session->sendDatagram(1, asBytes("delivered")));
    CYT_REQUIRE(monitor.waitFor([&] { return received == 1; }));
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    CYT_CHECK(monitor.read([&] { return received; }) == 1);

    // Only loopback backends accept the call.
    struct NotLoopback final : ITransportBackend {
        std::string_view name() const noexcept override { return "fake"; }
        PeerId localPeerId() const noexcept override { return {}; }
        Status registerProtocolHandler(std::string_view, ProtocolHandler) override { return {}; }
        void unregisterProtocolHandler(std::string_view) override {}
        void addSessionObserver(std::weak_ptr<ISessionObserver>) override {}
        Status listen(std::string_view) override { return {}; }
        void stopListening() override {}
        Status connect(const ConnectOptions &, ConnectCallback) override { return {}; }
        std::shared_ptr<IPeerSession> findSession(const PeerId &) const override { return nullptr; }
        void shutdown() override {}
    } fake;
    CYT_CHECK(setLoopbackNetworkSim(fake, NetworkSimConfig{}).error() == TransportError::InvalidArgument);
}

CYT_TEST(network_sim_turned_off_mid_transfer_keeps_the_stream_in_order) {
    Monitor monitor;
    std::string received;
    bool closed = false;
    LoopbackOptions aliceOptions;
    aliceOptions.networkSim.enabled = true;
    aliceOptions.networkSim.latencyMs = 40;
    aliceOptions.networkSim.jitterMs = 10;
    Pair pair(aliceOptions, {});
    CYT_REQUIRE(pair.bob->registerProtocolHandler(
        kSink, [&](const std::shared_ptr<IPeerSession> &, const std::shared_ptr<IStream> &stream) {
            StreamCallbacks callbacks;
            callbacks.onData = [&](std::span<const std::uint8_t> data) {
                monitor.update([&] { received.append(asStringView(data)); });
            };
            callbacks.onClosed = [&](TransportError) { monitor.update([&] { closed = true; }); };
            stream->setCallbacks(std::move(callbacks));
        }));
    const std::shared_ptr<IPeerSession> session = pair.connect();
    Result<std::shared_ptr<IStream>> opened = session->openStream(kSink);
    CYT_REQUIRE(opened);
    std::string expected;
    for (int i = 0; i < 40; ++i) {
        const std::string chunk = "<" + std::to_string(i) + ">";
        if (i == 20) {
            // Delayed chunks are still on their way: what follows must not overtake them.
            CYT_REQUIRE(setLoopbackNetworkSim(*pair.alice, NetworkSimConfig{}));
        }
        CYT_REQUIRE((*opened)->send(asBytes(chunk)));
        expected += chunk;
    }
    (*opened)->close();
    CYT_REQUIRE(monitor.waitFor([&] { return closed; }));
    CYT_CHECK(monitor.read([&] { return received; }) == expected);
}
