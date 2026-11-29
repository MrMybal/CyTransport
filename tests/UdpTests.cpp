// Conformance tests of the transport contract on CyTransport::Udp: two backends ("alice" and "bob")
// talking over real UDP sockets on the loopback interface, each with an identity generated for the
// test.
//
// As in the other backend tests, the state that callbacks touch is declared before the UdpPair,
// whose destructor shuts both backends down and so waits for every callback to return.

#include "Probes.hpp"
#include "TestSupport.hpp"

#include <CyTransport/CyTransport.hpp>
#include <CyTransport/Udp/UdpBackend.hpp>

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
using namespace cytransport::udp;
using namespace std::chrono_literals;
using cytest::Accepted;
using cytest::connectAndWait;
using cytest::Monitor;
using cytest::SessionRecorder;
using cytest::StreamProbe;

namespace {

constexpr std::string_view kEcho = "cytest/echo/1.0";
constexpr std::string_view kSink = "cytest/sink/1.0";
constexpr std::string_view kGate = "cytest/gate/1.0";

UdpIdentity makeIdentity() {
    Result<UdpIdentity> identity = generateUdpIdentity();
    CYT_REQUIRE(identity);
    return *identity;
}

std::shared_ptr<UdpBackend> makeBackend(UdpOptions options = {}) {
    if (options.identity.isNull()) {
        options.identity = makeIdentity();
    }
    Result<std::shared_ptr<UdpBackend>> backend = createUdpBackend(options);
    CYT_REQUIRE(backend);
    return std::move(backend).value();
}

/// Two backends; bob listens.
struct UdpPair {
    std::shared_ptr<UdpBackend> alice;
    std::shared_ptr<UdpBackend> bob;
    PeerId aliceId;
    PeerId bobId;

    explicit UdpPair(const UdpOptions &aliceOptions = {}, const UdpOptions &bobOptions = {},
                     std::string_view bobAddress = "127.0.0.1:0")
        : alice(makeBackend(aliceOptions)), bob(makeBackend(bobOptions)), aliceId(alice->localPeerId()),
          bobId(bob->localPeerId()) {
        CYT_REQUIRE(bob->listen(bobAddress));
    }

    ~UdpPair() {
        alice->shutdown();
        bob->shutdown();
    }

    [[nodiscard]] ConnectOptions toBob() const {
        ConnectOptions options;
        options.peer = bobId;
        options.address = bob->listeningAddress();
        return options;
    }

    /// Alice's session with bob.
    std::shared_ptr<IPeerSession> connect() {
        Result<std::shared_ptr<IPeerSession>> result = connectAndWait(*alice, toBob());
        CYT_REQUIRE(result);
        return std::move(result).value();
    }

    /// Bob's side of the session. Registered before alice's connect() completes.
    std::shared_ptr<IPeerSession> bobSide() {
        std::shared_ptr<IPeerSession> session = bob->findSession(aliceId);
        CYT_REQUIRE(session != nullptr);
        return session;
    }
};

/// Polls `predicate` for up to `timeout`.
template <class Predicate>
bool eventually(Predicate &&predicate, std::chrono::milliseconds timeout = 10s) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(5ms);
    }
    return true;
}

/// "127.0.0.1:1234" -> "[::1]:1234": the same port on the IPv6 loopback.
std::string onIpv6Loopback(const std::string &address) {
    return "[::1]" + address.substr(address.rfind(':'));
}

std::string portOf(const std::string &address) {
    return address.substr(address.rfind(':') + 1);
}

} // namespace

// ---------------------------------------------------------------------------------------------------
// Identity and options
// ---------------------------------------------------------------------------------------------------

CYT_TEST(the_peer_id_is_the_public_key_of_the_identity) {
    const UdpIdentity alice = makeIdentity();
    const UdpIdentity bob = makeIdentity();
    CYT_CHECK(!alice.isNull());
    CYT_CHECK(alice.privateKey != bob.privateKey);

    const Result<PeerId> aliceId = peerIdOf(alice);
    CYT_REQUIRE(aliceId);
    CYT_CHECK(!aliceId->isNull());
    CYT_CHECK(*aliceId == peerIdOf(alice).value()); // deterministic
    CYT_CHECK(*aliceId != peerIdOf(bob).value());

    UdpOptions options;
    options.identity = alice;
    const std::shared_ptr<UdpBackend> backend = makeBackend(options);
    CYT_CHECK(backend->name() == "udp");
    CYT_CHECK(backend->localPeerId() == *aliceId);
    CYT_CHECK(backend->listeningAddress().empty());
    CYT_CHECK(!backend->networkSim().enabled);

    // Unusable identities and options are refused.
    CYT_CHECK(peerIdOf(UdpIdentity{}).error() == TransportError::InvalidArgument);
    CYT_CHECK(createUdpBackend(UdpOptions{}).error() == TransportError::InvalidArgument);
    UdpOptions tooSmall = options;
    tooSmall.maxPacketSize = 100;
    CYT_CHECK(createUdpBackend(tooSmall).error() == TransportError::InvalidArgument);
    UdpOptions noWindow = options;
    noWindow.streamReceiveWindow = 0;
    CYT_CHECK(createUdpBackend(noWindow).error() == TransportError::InvalidArgument);
}

// ---------------------------------------------------------------------------------------------------
// Sessions
// ---------------------------------------------------------------------------------------------------

CYT_TEST(connect_establishes_one_authenticated_session) {
    const auto aliceEvents = std::make_shared<SessionRecorder>();
    const auto bobEvents = std::make_shared<SessionRecorder>();
    UdpPair pair;
    pair.alice->addSessionObserver(aliceEvents);
    pair.bob->addSessionObserver(bobEvents);
    CYT_CHECK(pair.bob->listeningAddress().rfind("127.0.0.1:", 0) == 0);

    const std::shared_ptr<IPeerSession> session = pair.connect();
    CYT_CHECK(session->isConnected());
    CYT_CHECK(session->localPeerId() == pair.aliceId);
    CYT_CHECK(session->remotePeerId() == pair.bobId);
    CYT_CHECK(session->metrics().mode == ConnectionMode::Loopback);
    CYT_CHECK(pair.alice->findSession(pair.bobId) == session);

    const std::shared_ptr<IPeerSession> bobSide = pair.bobSide();
    CYT_CHECK(bobSide->remotePeerId() == pair.aliceId);
    CYT_CHECK(aliceEvents->waitOpened(1));
    CYT_CHECK(bobEvents->waitOpened(1));

    // connect() is idempotent from either side; once connected, the address is not needed.
    CYT_CHECK(pair.connect() == session);
    const Result<std::shared_ptr<IPeerSession>> reverse = connectAndWait(*pair.bob, pair.aliceId);
    CYT_REQUIRE(reverse);
    CYT_CHECK(*reverse == bobSide);
    CYT_CHECK(aliceEvents->opened() == 1);
    CYT_CHECK(bobEvents->opened() == 1);

    // The handshake and the first acknowledgements measure the round-trip time on both sides.
    CYT_CHECK(eventually([&] { return session->metrics().rttMs > 0.0; }));
    CYT_CHECK(eventually([&] { return bobSide->metrics().rttMs > 0.0; }));
}

CYT_TEST(connect_reports_failures) {
    UdpPair pair;
    const ConnectOptions toBob = pair.toBob();

    // The responder must hold the private key of the pinned identity.
    ConnectOptions impostor = toBob;
    impostor.peer = peerIdOf(makeIdentity()).value();
    CYT_CHECK(connectAndWait(*pair.alice, impostor).error() == TransportError::AuthenticationFailed);
    CYT_CHECK(pair.alice->findSession(pair.bobId) == nullptr);

    ConnectOptions invalid = toBob;
    invalid.peer = PeerId{}; // the null id disables pinning, which this backend does not allow
    CYT_CHECK(pair.alice->connect(invalid, [](auto) {}).error() == TransportError::InvalidArgument);
    invalid.peer = pair.aliceId;
    CYT_CHECK(pair.alice->connect(invalid, [](auto) {}).error() == TransportError::InvalidArgument);
    invalid = toBob;
    invalid.address.clear(); // no session yet, so an address is needed
    CYT_CHECK(pair.alice->connect(invalid, [](auto) {}).error() == TransportError::InvalidArgument);
    invalid.address = "no-port";
    CYT_CHECK(pair.alice->connect(invalid, [](auto) {}).error() == TransportError::InvalidArgument);
    CYT_CHECK(pair.alice->connect(toBob, nullptr).error() == TransportError::InvalidArgument);

    // Listening addresses are numeric, and a port can be taken only once.
    CYT_CHECK(pair.alice->listen("not an address").error() == TransportError::InvalidArgument);
    CYT_CHECK(pair.alice->listen(pair.bob->listeningAddress()).error() == TransportError::AlreadyExists);
    CYT_CHECK(pair.bob->listen("127.0.0.1:0")); // already listening there: no change
    CYT_CHECK(pair.bob->listeningAddress() == toBob.address);

    // A backend that stops listening refuses new sessions; established ones stay up.
    const std::shared_ptr<UdpBackend> carol = makeBackend();
    const Result<std::shared_ptr<IPeerSession>> carolSession = connectAndWait(*carol, toBob);
    CYT_REQUIRE(carolSession);
    pair.bob->stopListening();
    CYT_CHECK(pair.bob->listeningAddress().empty());
    CYT_CHECK(eventually(
        [&] { return connectAndWait(*pair.alice, toBob).error() == TransportError::PeerUnreachable; }));
    CYT_CHECK((*carolSession)->isConnected());
    carol->shutdown();

    // Nobody answers on a port that was released: the attempt times out.
    CYT_CHECK(eventually([&] { return pair.bob->findSession(carol->localPeerId()) == nullptr; }));
    ConnectOptions quick = toBob;
    quick.timeout = 600ms;
    const TransportError silent = connectAndWait(*pair.alice, quick).error();
    CYT_CHECK(silent == TransportError::Timeout || silent == TransportError::PeerUnreachable);

    pair.alice->shutdown();
    CYT_CHECK(pair.alice->connect(toBob, [](auto) {}).error() == TransportError::ShuttingDown);
}

CYT_TEST(security_modes_must_match_and_plaintext_stays_on_the_lan) {
    // Two plaintext peers talk on the loopback interface.
    UdpOptions plain;
    plain.security = UdpSecurity::PlaintextLanOnly;
    StreamProbe probe;
    UdpPair pair(plain, plain);
    CYT_REQUIRE(pair.bob->registerProtocolHandler(
        kEcho, [](const std::shared_ptr<IPeerSession> &, const std::shared_ptr<IStream> &stream) {
            StreamCallbacks callbacks;
            callbacks.onData = [weak = std::weak_ptr<IStream>(stream)](std::span<const std::uint8_t> data) {
                if (const std::shared_ptr<IStream> self = weak.lock()) {
                    CYT_CHECK(self->send(data));
                }
            };
            stream->setCallbacks(std::move(callbacks));
        }));
    const std::shared_ptr<IPeerSession> session = pair.connect();
    Result<std::shared_ptr<IStream>> stream = session->openStream(kEcho);
    CYT_REQUIRE(stream);
    (*stream)->setCallbacks(probe.callbacks());
    CYT_REQUIRE((*stream)->send(asBytes("in clear")));
    CYT_REQUIRE(probe.waitReceived(8));
    CYT_CHECK(probe.received() == "in clear");

    // Never with a public address.
    ConnectOptions wan;
    wan.peer = pair.bobId;
    wan.address = "203.0.113.7:4433";
    CYT_CHECK(pair.alice->connect(wan, [](auto) {}).error() == TransportError::InvalidArgument);

    // An encrypted peer and a plaintext peer cannot agree.
    const std::shared_ptr<UdpBackend> encrypted = makeBackend();
    CYT_CHECK(connectAndWait(*encrypted, pair.toBob()).error() == TransportError::AuthenticationFailed);
}

CYT_TEST(the_handshake_works_without_the_cookie_round_trip) {
    UdpOptions noCookie;
    noCookie.requireHandshakeCookie = false;
    UdpPair pair({}, noCookie);
    const std::shared_ptr<IPeerSession> session = pair.connect();
    CYT_CHECK(session->isConnected());
    CYT_CHECK(pair.bobSide()->isConnected());
}

CYT_TEST(ipv6_and_dual_stack_listening) {
    // listen("") is dual stack: the same port answers on IPv4 and IPv6.
    UdpPair pair({}, {}, "");
    const std::string address = pair.bob->listeningAddress();
    CYT_REQUIRE(!address.empty());
    ConnectOptions overV4;
    overV4.peer = pair.bobId;
    overV4.address = "127.0.0.1:" + portOf(address);
    const Result<std::shared_ptr<IPeerSession>> v4 = connectAndWait(*pair.alice, overV4);
    CYT_REQUIRE(v4);
    CYT_CHECK((*v4)->metrics().mode == ConnectionMode::Loopback);

    if (address.front() == '[') {
        const std::shared_ptr<UdpBackend> carol = makeBackend();
        ConnectOptions overV6;
        overV6.peer = pair.bobId;
        overV6.address = onIpv6Loopback(address);
        const Result<std::shared_ptr<IPeerSession>> v6 = connectAndWait(*carol, overV6);
        CYT_REQUIRE(v6);
        CYT_CHECK((*v6)->metrics().mode == ConnectionMode::Loopback);
        carol->shutdown();
    }
}

CYT_TEST(session_close_ends_streams_and_notifies_both_sides) {
    const auto aliceEvents = std::make_shared<SessionRecorder>();
    const auto bobEvents = std::make_shared<SessionRecorder>();
    StreamProbe aliceProbe;
    StreamProbe bobProbe;
    UdpPair pair;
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
    CYT_CHECK(!session->isConnected());
    CYT_CHECK(!stream->isOpen());
    CYT_CHECK(pair.alice->findSession(pair.bobId) == nullptr);
    CYT_CHECK(stream->send(asBytes("x")).error() == TransportError::Disconnected);
    CYT_CHECK(session->openStream(kSink).error() == TransportError::Disconnected);
    CYT_CHECK(session->sendDatagram(1, asBytes("x")).error() == TransportError::Disconnected);

    CYT_REQUIRE(aliceProbe.waitClosed());
    CYT_REQUIRE(bobProbe.waitClosed());
    CYT_CHECK(aliceProbe.closeReason() == TransportError::Disconnected);
    CYT_CHECK(bobProbe.closeReason() == TransportError::Disconnected);
    CYT_REQUIRE(aliceEvents->waitClosed(1));
    CYT_REQUIRE(bobEvents->waitClosed(1));
    CYT_CHECK(aliceEvents->closeReason() == TransportError::None);
    CYT_CHECK(bobEvents->closeReason() == TransportError::Disconnected);
    CYT_CHECK(eventually([&] { return pair.bob->findSession(pair.aliceId) == nullptr; }));

    // Reconnecting creates a new session.
    const std::shared_ptr<IPeerSession> again = pair.connect();
    CYT_CHECK(again != session);
    CYT_CHECK(again->isConnected());
}

CYT_TEST(shutdown_closes_the_sessions_of_the_peer) {
    const auto aliceEvents = std::make_shared<SessionRecorder>();
    const auto bobEvents = std::make_shared<SessionRecorder>();
    StreamProbe bobProbe;
    UdpPair pair;
    pair.alice->addSessionObserver(aliceEvents);
    pair.bob->addSessionObserver(bobEvents);
    CYT_REQUIRE(pair.bob->registerProtocolHandler(
        kSink, [&](const std::shared_ptr<IPeerSession> &, const std::shared_ptr<IStream> &stream) {
            stream->setCallbacks(bobProbe.callbacks());
        }));
    const std::shared_ptr<IPeerSession> session = pair.connect();
    Result<std::shared_ptr<IStream>> opened = session->openStream(kSink);
    CYT_REQUIRE(opened);
    CYT_REQUIRE((*opened)->send(asBytes("x")));
    CYT_REQUIRE(bobProbe.waitReceived(1));
    CYT_REQUIRE(bobEvents->waitOpened(1));

    pair.bob->shutdown();
    // No waiting here: bob's callbacks have all run by the time shutdown() returns.
    CYT_CHECK(bobEvents->closed() == 1);
    CYT_CHECK(bobEvents->closeReason() == TransportError::ShuttingDown);
    CYT_CHECK(bobProbe.closedCount() == 1);
    CYT_CHECK(bobProbe.closeReason() == TransportError::Disconnected);

    // Alice hears the Close frame at once, long before any timeout.
    CYT_REQUIRE(aliceEvents->waitClosed(1));
    CYT_CHECK(aliceEvents->closeReason() == TransportError::Disconnected);
    CYT_CHECK(!session->isConnected());
    CYT_CHECK(pair.bob->listen("127.0.0.1:0").error() == TransportError::ShuttingDown);
    CYT_CHECK(pair.bob->registerProtocolHandler(kEcho, [](const auto &, const auto &) {}).error() ==
              TransportError::ShuttingDown);
    pair.bob->shutdown(); // idempotent
}

CYT_TEST(shutdown_from_inside_a_callback_returns_and_still_notifies) {
    // shutdown() called on bob's own dispatch thread cannot wait for that thread: the state its
    // last callbacks touch is shared with them instead of living on this stack.
    struct State {
        Monitor monitor;
        bool aliceClosed = false;
        bool bobClosed = false;
    };
    const auto state = std::make_shared<State>();
    UdpPair pair;
    CYT_REQUIRE(pair.bob->registerProtocolHandler(
        kSink, [state, weakBob = std::weak_ptr<UdpBackend>(pair.bob)](
                   const std::shared_ptr<IPeerSession> &, const std::shared_ptr<IStream> &stream) {
            StreamCallbacks callbacks;
            callbacks.onData = [weakBob](std::span<const std::uint8_t>) {
                if (const std::shared_ptr<UdpBackend> bob = weakBob.lock()) {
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
    CYT_CHECK(eventually([&] { return !session->isConnected(); }));
    CYT_CHECK(pair.bob->listen("127.0.0.1:0").error() == TransportError::ShuttingDown);
}

CYT_TEST(an_idle_peer_times_out) {
    const auto aliceEvents = std::make_shared<SessionRecorder>();
    UdpOptions aliceOptions;
    aliceOptions.idleTimeout = 300ms;
    UdpOptions bobOptions;
    bobOptions.keepAliveInterval = 60s; // bob answers alice's first packet, then stays silent
    UdpPair pair(aliceOptions, bobOptions);
    pair.alice->addSessionObserver(aliceEvents);
    const auto start = std::chrono::steady_clock::now();
    const std::shared_ptr<IPeerSession> session = pair.connect();
    CYT_REQUIRE(aliceEvents->waitClosed(1));
    CYT_CHECK(aliceEvents->closeReason() == TransportError::Timeout);
    CYT_CHECK(!session->isConnected());
    CYT_CHECK(std::chrono::steady_clock::now() - start >= 250ms);
}

CYT_TEST(keep_alives_keep_an_idle_session_up) {
    const auto aliceEvents = std::make_shared<SessionRecorder>();
    UdpOptions options;
    options.keepAliveInterval = 50ms;
    options.idleTimeout = 300ms;
    UdpPair pair(options, options);
    pair.alice->addSessionObserver(aliceEvents);
    const std::shared_ptr<IPeerSession> session = pair.connect();
    std::this_thread::sleep_for(900ms); // three idle timeouts without application traffic
    CYT_CHECK(session->isConnected());
    CYT_CHECK(aliceEvents->closed() == 0);
}

CYT_TEST(simultaneous_connects_converge_on_one_session) {
    for (int round = 0; round < 5; ++round) {
        const auto aliceEvents = std::make_shared<SessionRecorder>();
        const auto bobEvents = std::make_shared<SessionRecorder>();
        StreamProbe probe;
        UdpPair pair;
        CYT_REQUIRE(pair.alice->listen("127.0.0.1:0"));
        pair.alice->addSessionObserver(aliceEvents);
        pair.bob->addSessionObserver(bobEvents);
        CYT_REQUIRE(pair.bob->registerProtocolHandler(kEcho, [](const std::shared_ptr<IPeerSession> &,
                                                                const std::shared_ptr<IStream> &stream) {
            StreamCallbacks callbacks;
            callbacks.onData = [weak = std::weak_ptr<IStream>(stream)](std::span<const std::uint8_t> data) {
                if (const std::shared_ptr<IStream> self = weak.lock()) {
                    CYT_CHECK(self->send(data));
                }
            };
            stream->setCallbacks(std::move(callbacks));
        }));

        ConnectOptions toAlice;
        toAlice.peer = pair.aliceId;
        toAlice.address = pair.alice->listeningAddress();
        Result<std::shared_ptr<IPeerSession>> fromBob = TransportError::InternalError;
        std::thread bobThread([&] { fromBob = connectAndWait(*pair.bob, toAlice); });
        Result<std::shared_ptr<IPeerSession>> fromAlice = connectAndWait(*pair.alice, pair.toBob());
        bobThread.join();

        CYT_REQUIRE(fromAlice && fromBob);
        CYT_CHECK((*fromAlice)->remotePeerId() == pair.bobId);
        CYT_CHECK((*fromBob)->remotePeerId() == pair.aliceId);
        CYT_CHECK(pair.alice->findSession(pair.bobId) == *fromAlice);
        CYT_CHECK(pair.bob->findSession(pair.aliceId) == *fromBob);

        // The surviving session works, and nothing was opened twice or closed afterwards.
        Result<std::shared_ptr<IStream>> stream = (*fromAlice)->openStream(kEcho);
        CYT_REQUIRE(stream);
        (*stream)->setCallbacks(probe.callbacks());
        CYT_REQUIRE((*stream)->send(asBytes("round trip")));
        CYT_REQUIRE(probe.waitReceived(10));
        CYT_CHECK(probe.received() == "round trip");
        CYT_CHECK(aliceEvents->opened() == 1);
        CYT_CHECK(bobEvents->opened() == 1);
        CYT_CHECK(aliceEvents->closed() == 0);
        CYT_CHECK(bobEvents->closed() == 0);
    }
}

namespace {

/// Two identities, the first with the smaller PeerId.
std::pair<UdpIdentity, UdpIdentity> orderedIdentities() {
    UdpIdentity small = makeIdentity();
    UdpIdentity large = makeIdentity();
    if (peerIdOf(large).value() < peerIdOf(small).value()) {
        std::swap(small, large);
    }
    return {small, large};
}

} // namespace

CYT_TEST(a_restarted_peer_with_the_larger_id_reconnects_at_once) {
    const auto [smallId, largeId] = orderedIdentities();
    UdpOptions smallOptions;
    smallOptions.identity = smallId;
    UdpOptions largeOptions;
    largeOptions.identity = largeId;
    const std::shared_ptr<UdpBackend> small = makeBackend(smallOptions);
    const std::shared_ptr<UdpBackend> large = makeBackend(largeOptions);
    CYT_REQUIRE(small->listen("127.0.0.1:0"));
    CYT_REQUIRE(large->listen("127.0.0.1:0"));

    // The smaller id initiates: its session is the preferred one on both sides.
    ConnectOptions toLarge;
    toLarge.peer = large->localPeerId();
    toLarge.address = large->listeningAddress();
    const Result<std::shared_ptr<IPeerSession>> original = connectAndWait(*small, toLarge);
    CYT_REQUIRE(original);

    // The larger peer goes silent without a word (a crash), and comes back with the same identity.
    NetworkSimConfig dead;
    dead.enabled = true;
    dead.packetLossRatio = 1.0;
    large->setNetworkSim(dead);
    const std::shared_ptr<UdpBackend> restarted = makeBackend(largeOptions);
    ConnectOptions toSmall;
    toSmall.peer = small->localPeerId();
    toSmall.address = small->listeningAddress();
    toSmall.timeout = 5s; // well below the idle timeout of the stale session
    const Result<std::shared_ptr<IPeerSession>> again = connectAndWait(*restarted, toSmall);
    CYT_REQUIRE(again);
    CYT_CHECK((*again)->isConnected());
    CYT_CHECK(!(*original)->isConnected()); // the stale session was replaced
    CYT_CHECK(eventually([&] {
        const std::shared_ptr<IPeerSession> current = small->findSession(large->localPeerId());
        return current != nullptr && current != *original;
    }));

    restarted->shutdown();
    large->shutdown();
    small->shutdown();
}

CYT_TEST(crossing_connects_succeed_when_only_one_direction_works) {
    for (int round = 0; round < 3; ++round) {
        const auto [smallId, largeId] = orderedIdentities();
        UdpOptions smallOptions;
        smallOptions.identity = smallId;
        UdpOptions largeOptions;
        largeOptions.identity = largeId;
        const std::shared_ptr<UdpBackend> small = makeBackend(smallOptions);
        const std::shared_ptr<UdpBackend> large = makeBackend(largeOptions);
        CYT_REQUIRE(small->listen("127.0.0.1:0")); // the larger id does not listen

        // The smaller id wins the tie-break, but its own attempt fails: the larger one must still
        // get through instead of waiting for a session that never comes.
        ConnectOptions toLarge;
        toLarge.peer = large->localPeerId();
        toLarge.address = "127.0.0.1:9"; // nobody there
        toLarge.timeout = 2s;
        ConnectOptions toSmall;
        toSmall.peer = small->localPeerId();
        toSmall.address = small->listeningAddress();
        toSmall.timeout = 5s;
        Result<std::shared_ptr<IPeerSession>> fromSmall = TransportError::InternalError;
        std::thread smallThread([&] { fromSmall = connectAndWait(*small, toLarge); });
        const Result<std::shared_ptr<IPeerSession>> fromLarge = connectAndWait(*large, toSmall);
        smallThread.join();
        CYT_REQUIRE(fromLarge);
        CYT_CHECK((*fromLarge)->isConnected());
        CYT_CHECK(small->findSession(large->localPeerId()) != nullptr);
        large->shutdown();
        small->shutdown();
    }
}

CYT_TEST(an_invalid_priority_is_refused) {
    UdpPair pair;
    const std::shared_ptr<IPeerSession> session = pair.connect();
    CYT_CHECK(session->openStream(kSink, static_cast<StreamPriority>(7)).error() ==
              TransportError::InvalidArgument);
}

// ---------------------------------------------------------------------------------------------------
// Streams
// ---------------------------------------------------------------------------------------------------

CYT_TEST(stream_echoes_and_closes_gracefully) {
    StreamProbe aliceProbe;
    StreamProbe bobProbe;
    Accepted accepted;
    UdpPair pair;
    CYT_REQUIRE(pair.bob->registerProtocolHandler(
        kEcho, [&](const std::shared_ptr<IPeerSession> &session, const std::shared_ptr<IStream> &stream) {
            CYT_CHECK(session->remotePeerId() == pair.aliceId);
            CYT_CHECK(stream->protocolId() == kEcho);
            CYT_CHECK(stream->priority() == StreamPriority::High);
            CYT_CHECK(stream->session() == session);
            StreamCallbacks callbacks = bobProbe.callbacks();
            callbacks.onData = [record = std::move(callbacks.onData),
                                weak = std::weak_ptr<IStream>(stream)](std::span<const std::uint8_t> data) {
                record(data);
                if (const std::shared_ptr<IStream> self = weak.lock()) {
                    CYT_CHECK(self->send(data));
                }
            };
            stream->setCallbacks(std::move(callbacks));
            accepted.set(stream);
        }));

    const std::shared_ptr<IPeerSession> session = pair.connect();
    Result<std::shared_ptr<IStream>> opened = session->openStream(kEcho, StreamPriority::High);
    CYT_REQUIRE(opened);
    const std::shared_ptr<IStream> stream = *opened;
    stream->setCallbacks(aliceProbe.callbacks());
    CYT_CHECK(stream->protocolId() == kEcho);
    CYT_CHECK(stream->priority() == StreamPriority::High);
    CYT_REQUIRE(stream->send(asBytes("hello ")));
    CYT_REQUIRE(stream->send({})); // an empty send is accepted and sends nothing
    CYT_REQUIRE(stream->send(asBytes("bob")));
    CYT_REQUIRE(aliceProbe.waitReceived(9));
    CYT_CHECK(aliceProbe.received() == "hello bob");
    CYT_CHECK(bobProbe.received() == "hello bob");
    CYT_CHECK(session->metrics().bytesSent == 9);
    CYT_CHECK(session->metrics().bytesReceived == 9);

    stream->close();
    stream->close(); // idempotent
    CYT_CHECK(!stream->isOpen());
    CYT_CHECK(stream->send(asBytes("late")).error() == TransportError::StreamClosed);
    CYT_REQUIRE(aliceProbe.waitClosed());
    CYT_REQUIRE(bobProbe.waitClosed());
    CYT_CHECK(aliceProbe.closeReason() == TransportError::None);
    CYT_CHECK(bobProbe.closeReason() == TransportError::None);
    CYT_REQUIRE(accepted.wait());
    CYT_CHECK(!accepted.get()->isOpen());
    CYT_CHECK(session->isConnected());
}

CYT_TEST(data_and_close_sent_before_callbacks_are_installed_are_not_lost) {
    StreamProbe bobProbe;
    Accepted accepted;
    UdpPair pair;
    CYT_REQUIRE(pair.bob->registerProtocolHandler(
        kSink, [&](const std::shared_ptr<IPeerSession> &, const std::shared_ptr<IStream> &stream) {
            accepted.set(stream); // callbacks installed later, from the test thread
        }));
    const std::shared_ptr<IPeerSession> session = pair.connect();
    Result<std::shared_ptr<IStream>> opened = session->openStream(kSink);
    CYT_REQUIRE(opened);
    CYT_REQUIRE((*opened)->send(asBytes("early")));
    (*opened)->close();

    CYT_REQUIRE(accepted.wait());
    std::this_thread::sleep_for(100ms); // let the data and the close arrive first
    accepted.get()->setCallbacks(bobProbe.callbacks());
    CYT_REQUIRE(bobProbe.waitClosed());
    CYT_CHECK(bobProbe.received() == "early");
    CYT_CHECK(bobProbe.closeReason() == TransportError::None);
}

CYT_TEST(protocols_without_a_handler_are_refused) {
    StreamProbe probe;
    StreamProbe secondProbe;
    UdpPair pair;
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
    Result<std::shared_ptr<IStream>> opened = session->openStream("cytest/unknown/1.0");
    CYT_REQUIRE(opened);
    (*opened)->setCallbacks(probe.callbacks());
    CYT_REQUIRE(probe.waitClosed());
    CYT_CHECK(probe.closeReason() == TransportError::ProtocolNotSupported);
    CYT_CHECK((*opened)->send(asBytes("x")).error() == TransportError::StreamClosed);

    pair.bob->unregisterProtocolHandler(kEcho);
    pair.bob->unregisterProtocolHandler(kEcho); // no effect
    Result<std::shared_ptr<IStream>> second = session->openStream(kEcho);
    CYT_REQUIRE(second);
    (*second)->setCallbacks(secondProbe.callbacks());
    CYT_REQUIRE(secondProbe.waitClosed());
    CYT_CHECK(secondProbe.closeReason() == TransportError::ProtocolNotSupported);
    CYT_CHECK(session->isConnected());
}

CYT_TEST(backpressure_refuses_a_full_stream_then_signals_writable) {
    StreamProbe aliceProbe;
    StreamProbe bobProbe;
    Accepted accepted;
    UdpOptions bobOptions;
    bobOptions.streamReceiveWindow = 4096;
    UdpPair pair({}, bobOptions);
    CYT_REQUIRE(pair.bob->registerProtocolHandler(
        kSink, [&](const std::shared_ptr<IPeerSession> &, const std::shared_ptr<IStream> &stream) {
            stream->setReadEnabled(false);
            stream->setCallbacks(bobProbe.callbacks());
            accepted.set(stream);
        }));

    const std::shared_ptr<IPeerSession> session = pair.connect();
    Result<std::shared_ptr<IStream>> opened = session->openStream(kSink, StreamPriority::Background);
    CYT_REQUIRE(opened);
    const std::shared_ptr<IStream> stream = *opened;
    stream->setCallbacks(aliceProbe.callbacks());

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
    CYT_CHECK(expected.size() == 4096); // exactly bob's receive window, in whole sends
    CYT_CHECK(stream->isOpen());        // BufferFull is not an error state
    CYT_CHECK(stream->send(asBytes("more")).error() == TransportError::BufferFull);

    CYT_REQUIRE(accepted.wait());
    std::this_thread::sleep_for(50ms);
    CYT_CHECK(bobProbe.received().empty()); // reading is paused
    CYT_CHECK(aliceProbe.writableCount() == 0);
    accepted.get()->setReadEnabled(true);
    CYT_REQUIRE(bobProbe.waitReceived(expected.size()));
    CYT_REQUIRE(aliceProbe.waitWritable(1));

    const std::string tail(1024, '#');
    CYT_REQUIRE(stream->send(asBytes(tail)));
    expected += tail;
    CYT_REQUIRE(bobProbe.waitReceived(expected.size()));
    CYT_CHECK(bobProbe.received() == expected); // nothing lost, nothing reordered
    CYT_CHECK(aliceProbe.writableCount() == 1); // one signal per BufferFull episode
}

CYT_TEST(a_large_transfer_arrives_intact) {
    constexpr std::size_t kTotal = 8 * 1024 * 1024;
    Monitor monitor;
    std::size_t received = 0;
    std::uint64_t checksum = 0;
    bool writable = false;
    UdpPair pair;
    CYT_REQUIRE(pair.bob->registerProtocolHandler(
        kSink, [&](const std::shared_ptr<IPeerSession> &, const std::shared_ptr<IStream> &stream) {
            StreamCallbacks callbacks;
            callbacks.onData = [&](std::span<const std::uint8_t> data) {
                monitor.update([&] {
                    for (const std::uint8_t byte : data) {
                        checksum = checksum * 131 + byte;
                    }
                    received += data.size();
                });
            };
            stream->setCallbacks(std::move(callbacks));
        }));

    const std::shared_ptr<IPeerSession> session = pair.connect();
    Result<std::shared_ptr<IStream>> opened = session->openStream(kSink, StreamPriority::Background);
    CYT_REQUIRE(opened);
    const std::shared_ptr<IStream> stream = *opened;
    StreamCallbacks callbacks;
    callbacks.onWritable = [&] { monitor.update([&] { writable = true; }); };
    stream->setCallbacks(std::move(callbacks));

    std::vector<std::uint8_t> chunk(32 * 1024);
    std::uint64_t expected = 0;
    std::size_t sent = 0;
    while (sent < kTotal) {
        for (std::size_t i = 0; i < chunk.size(); ++i) {
            chunk[i] = static_cast<std::uint8_t>((sent + i) * 7 + 3);
        }
        Status status = stream->send(chunk);
        if (!status) {
            CYT_REQUIRE(status.error() == TransportError::BufferFull);
            CYT_REQUIRE(monitor.waitFor([&] { return writable; }));
            monitor.update([&] { writable = false; });
            continue;
        }
        for (const std::uint8_t byte : chunk) {
            expected = expected * 131 + byte;
        }
        sent += chunk.size();
    }
    CYT_REQUIRE(monitor.waitFor([&] { return received == kTotal; }, 60s));
    CYT_CHECK(monitor.read([&] { return checksum; }) == expected);
    const LinkMetrics metrics = session->metrics();
    CYT_CHECK(metrics.bytesSent >= kTotal);
    CYT_CHECK(eventually([&] { return session->metrics().estimatedBandwidthBps > 0; }));
}

CYT_TEST(abort_resets_both_sides) {
    StreamProbe aliceProbe;
    StreamProbe bobProbe;
    Accepted accepted;
    UdpPair pair;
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
    UdpPair pair;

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
    CYT_REQUIRE((*gate)->send(asBytes("hold")));
    CYT_REQUIRE(monitor.waitFor([&] { return gateEntered; }));
    // The other two streams are accepted once the gate opens; their data waits in their inboxes.
    CYT_REQUIRE((*background)->send(asBytes("bulk")));
    CYT_REQUIRE((*realtime)->send(asBytes("urgent")));
    std::this_thread::sleep_for(100ms); // both have arrived
    monitor.update([&] { gateOpen = true; });

    // Delivery follows priority, not arrival order.
    CYT_REQUIRE(monitor.waitFor([&] { return order.size() == 2; }));
    CYT_CHECK(order[0] == "Realtime");
    CYT_CHECK(order[1] == "Background");
}

CYT_TEST(realtime_data_overtakes_a_queued_bulk_transfer_on_the_wire) {
    constexpr std::size_t kBulk = 16 * 1024 * 1024;
    Monitor monitor;
    std::size_t bulkReceived = 0;
    std::size_t bulkWhenUrgentArrived = 0;
    bool urgentArrived = false;
    UdpOptions bobOptions;
    bobOptions.streamReceiveWindow = 2 * kBulk; // alice can queue the whole transfer at once
    UdpPair pair({}, bobOptions);
    CYT_REQUIRE(pair.bob->registerProtocolHandler(
        kSink, [&](const std::shared_ptr<IPeerSession> &, const std::shared_ptr<IStream> &stream) {
            StreamCallbacks callbacks;
            if (stream->priority() == StreamPriority::Realtime) {
                callbacks.onData = [&](std::span<const std::uint8_t>) {
                    monitor.update([&] {
                        urgentArrived = true;
                        bulkWhenUrgentArrived = bulkReceived;
                    });
                };
            } else {
                callbacks.onData = [&](std::span<const std::uint8_t> data) {
                    monitor.update([&] { bulkReceived += data.size(); });
                };
            }
            stream->setCallbacks(std::move(callbacks));
        }));

    const std::shared_ptr<IPeerSession> session = pair.connect();
    Result<std::shared_ptr<IStream>> bulk = session->openStream(kSink, StreamPriority::Background);
    Result<std::shared_ptr<IStream>> urgent = session->openStream(kSink, StreamPriority::Realtime);
    CYT_REQUIRE(bulk && urgent);
    const std::vector<std::uint8_t> chunk(64 * 1024, 0x42);
    for (std::size_t sent = 0; sent < kBulk; sent += chunk.size()) {
        CYT_REQUIRE((*bulk)->send(chunk));
    }
    CYT_REQUIRE((*urgent)->send(asBytes("now")));

    CYT_REQUIRE(monitor.waitFor([&] { return urgentArrived && bulkReceived == kBulk; }, 60s));
    CYT_CHECK(monitor.read([&] { return bulkWhenUrgentArrived; }) < kBulk / 2);
}

// ---------------------------------------------------------------------------------------------------
// Datagrams
// ---------------------------------------------------------------------------------------------------

CYT_TEST(datagrams_are_delivered_whole_to_the_handler_of_their_channel) {
    Monitor monitor;
    std::vector<std::pair<int, std::string>> bobReceived;
    std::string aliceReceived;
    UdpPair pair;
    const std::shared_ptr<IPeerSession> session = pair.connect();
    const std::shared_ptr<IPeerSession> bobSide = pair.bobSide();
    CYT_CHECK(session->maxDatagramSize() == 1200);
    CYT_CHECK(bobSide->maxDatagramSize() == 1200);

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

    CYT_CHECK(session->sendDatagram(7, std::vector<std::uint8_t>(1200)));
    CYT_CHECK(session->sendDatagram(7, std::vector<std::uint8_t>(1201)).error() ==
              TransportError::MessageTooLarge);
    CYT_CHECK(session->sendDatagram(7, {})); // an empty datagram is a datagram
    CYT_REQUIRE(monitor.waitFor([&] { return bobReceived.size() == 3; }));
    CYT_CHECK(monitor.read([&] { return bobReceived[1].second.size(); }) == 1200);
    CYT_CHECK(monitor.read([&] { return bobReceived[2].second.size(); }) == 0);
}

CYT_TEST(the_smaller_datagram_limit_of_the_two_peers_applies) {
    UdpOptions bobOptions;
    bobOptions.maxDatagramSize = 0;
    UdpPair pair({}, bobOptions);
    const std::shared_ptr<IPeerSession> session = pair.connect();
    CYT_CHECK(session->maxDatagramSize() == 0);
    CYT_CHECK(session->sendDatagram(1, asBytes("x")).error() == TransportError::NotSupported);
    CYT_CHECK(pair.bobSide()->maxDatagramSize() == 0);

    UdpOptions small;
    small.maxDatagramSize = 100;
    UdpPair other(small, {});
    CYT_CHECK(other.connect()->maxDatagramSize() == 100);
    CYT_CHECK(other.bobSide()->maxDatagramSize() == 100);

    // Smaller packets do not shrink the limit: a datagram that does not fit is fragmented.
    Monitor monitor;
    std::string received;
    UdpOptions narrow;
    narrow.maxPacketSize = 600;
    UdpPair third({}, narrow);
    const std::shared_ptr<IPeerSession> narrowSession = third.connect();
    CYT_CHECK(narrowSession->maxDatagramSize() == 1200);
    CYT_CHECK(third.bobSide()->maxDatagramSize() == 1200);
    third.bobSide()->setDatagramHandler(1, [&](std::uint8_t, std::span<const std::uint8_t> payload) {
        monitor.update([&] { received = asStringView(payload); });
    });
    const std::string big(1200, 'z');
    CYT_REQUIRE(narrowSession->sendDatagram(1, asBytes(big)));
    CYT_REQUIRE(monitor.waitFor([&] { return !received.empty(); }));
    CYT_CHECK(monitor.read([&] { return received; }) == big);
}

CYT_TEST(datagrams_are_not_held_back_by_a_blocked_stream) {
    Monitor monitor;
    int datagrams = 0;
    Accepted accepted;
    UdpOptions bobOptions;
    bobOptions.streamReceiveWindow = 8 * 1024;
    UdpPair pair({}, bobOptions);
    CYT_REQUIRE(pair.bob->registerProtocolHandler(
        kSink, [&](const std::shared_ptr<IPeerSession> &, const std::shared_ptr<IStream> &stream) {
            stream->setReadEnabled(false); // the stream stalls
            accepted.set(stream);
        }));
    const std::shared_ptr<IPeerSession> session = pair.connect();
    const std::shared_ptr<IPeerSession> bobSide = pair.bobSide();
    bobSide->setDatagramHandler(
        3, [&](std::uint8_t, std::span<const std::uint8_t>) { monitor.update([&] { ++datagrams; }); });

    Result<std::shared_ptr<IStream>> opened = session->openStream(kSink);
    CYT_REQUIRE(opened);
    const std::vector<std::uint8_t> chunk(4096, 1);
    while ((*opened)->send(chunk)) {
    }
    CYT_REQUIRE(accepted.wait());
    for (int i = 0; i < 50; ++i) {
        CYT_CHECK(session->sendDatagram(3, asBytes("still flowing")));
    }
    CYT_REQUIRE(monitor.waitFor([&] { return datagrams == 50; }));
}

// ---------------------------------------------------------------------------------------------------
// Fragmented datagrams
// ---------------------------------------------------------------------------------------------------

namespace {

std::vector<std::uint8_t> numbered(std::size_t size, std::uint32_t seed) {
    std::vector<std::uint8_t> bytes(size);
    for (std::size_t i = 0; i < size; ++i) {
        bytes[i] = static_cast<std::uint8_t>((i * 131 + seed * 7) >> 3);
    }
    if (size >= 4) {
        std::memcpy(bytes.data(), &seed, sizeof(seed));
    }
    return bytes;
}

} // namespace

CYT_TEST(large_datagrams_are_fragmented_and_arrive_whole) {
    Monitor monitor;
    std::vector<std::vector<std::uint8_t>> received;
    UdpOptions big;
    big.maxDatagramSize = 65535;
    UdpPair pair(big, big);
    const std::shared_ptr<IPeerSession> session = pair.connect();
    CYT_CHECK(session->maxDatagramSize() == 65535);
    pair.bobSide()->setDatagramHandler(4, [&](std::uint8_t, std::span<const std::uint8_t> payload) {
        monitor.update([&] { received.emplace_back(payload.begin(), payload.end()); });
    });

    const std::vector<std::size_t> sizes = {1201, 5000, 30000, 65535};
    for (std::size_t i = 0; i < sizes.size(); ++i) {
        CYT_REQUIRE(session->sendDatagram(4, numbered(sizes[i], static_cast<std::uint32_t>(i))));
    }
    CYT_CHECK(session->sendDatagram(4, std::vector<std::uint8_t>(65536)).error() ==
              TransportError::MessageTooLarge);
    CYT_REQUIRE(monitor.waitFor([&] { return received.size() == sizes.size(); }));
    const auto all = monitor.read([&] { return received; });
    for (const std::vector<std::uint8_t> &datagram : all) {
        std::uint32_t seed = 0;
        std::memcpy(&seed, datagram.data(), sizeof(seed));
        CYT_REQUIRE(seed < sizes.size());
        CYT_CHECK(datagram == numbered(sizes[seed], seed)); // whole and intact
    }

    UdpOptions tooBig;
    tooBig.identity = makeIdentity();
    tooBig.maxDatagramSize = 65536;
    CYT_CHECK(createUdpBackend(tooBig).error() == TransportError::InvalidArgument);
}

CYT_TEST(a_fragmented_datagram_is_lost_whole_never_corrupted) {
    Monitor monitor;
    int received = 0;
    int corrupted = 0;
    UdpOptions aliceOptions;
    aliceOptions.maxDatagramSize = 20000;
    aliceOptions.networkSim.enabled = true;
    aliceOptions.networkSim.packetLossRatio = 0.1;
    aliceOptions.networkSim.reorderRatio = 0.2;
    aliceOptions.networkSim.duplicateRatio = 0.1;
    UdpOptions bobOptions;
    bobOptions.maxDatagramSize = 20000;
    UdpPair pair(aliceOptions, bobOptions);
    const std::shared_ptr<IPeerSession> session = pair.connect();
    pair.bobSide()->setDatagramHandler(4, [&](std::uint8_t, std::span<const std::uint8_t> payload) {
        std::uint32_t seed = 0;
        std::memcpy(&seed, payload.data(), sizeof(seed));
        const bool intact =
            payload.size() == 10000 &&
            std::vector<std::uint8_t>(payload.begin(), payload.end()) == numbered(10000, seed);
        monitor.update([&] {
            ++received;
            corrupted += intact ? 0 : 1;
        });
    });
    for (std::uint32_t i = 0; i < 100; ++i) {
        CYT_CHECK(session->sendDatagram(4, numbered(10000, i))); // 9 fragments each
        std::this_thread::sleep_for(2ms);
    }
    std::this_thread::sleep_for(500ms);
    CYT_CHECK(monitor.read([&] { return corrupted; }) == 0);
    const int delivered = monitor.read([&] { return received; });
    // Each fragment survives with 90 %: a datagram with 9 of them about 39 % of the time. Duplicated
    // fragments never produce a duplicate datagram nor complete a damaged one.
    CYT_CHECK(delivered > 15 && delivered < 70);
}

// ---------------------------------------------------------------------------------------------------
// Rendezvous: introductions, hole punching and relay
// ---------------------------------------------------------------------------------------------------

namespace {

/// A rendezvous server and two clients registered with it. Neither client listens: they are only
/// reachable through the server's introductions, as behind NATs.
struct Rendezvous {
    std::shared_ptr<UdpBackend> server;
    std::shared_ptr<UdpBackend> alice;
    std::shared_ptr<UdpBackend> bob;

    explicit Rendezvous(RelayPolicy alicePolicy = RelayPolicy::Fallback, UdpOptions clientOptions = {}) {
        UdpOptions serverOptions;
        serverOptions.rendezvousServer = true;
        server = makeBackend(serverOptions);
        CYT_REQUIRE(server->listen("127.0.0.1:0"));
        clientOptions.rendezvousPeer = server->localPeerId();
        clientOptions.rendezvousAddress = server->listeningAddress();
        UdpOptions aliceOptions = clientOptions;
        aliceOptions.relayPolicy = alicePolicy;
        alice = makeBackend(aliceOptions);
        bob = makeBackend(clientOptions);
        // Both register: their sessions with the server come up by themselves.
        CYT_REQUIRE(eventually([&] {
            return alice->findSession(server->localPeerId()) != nullptr &&
                   bob->findSession(server->localPeerId()) != nullptr;
        }));
    }

    ~Rendezvous() {
        alice->shutdown();
        bob->shutdown();
        server->shutdown();
    }

    std::shared_ptr<IPeerSession> aliceToBob() {
        ConnectOptions options;
        options.peer = bob->localPeerId(); // no address: the server finds bob
        options.timeout = 10s;
        Result<std::shared_ptr<IPeerSession>> result = connectAndWait(*alice, options);
        CYT_REQUIRE(result);
        return std::move(result).value();
    }
};

/// Checks a session in both directions: a stream echo and a fragmented datagram.
void exercise(const std::shared_ptr<IPeerSession> &session, UdpBackend &responder,
              const PeerId &initiatorId) {
    Monitor monitor;
    std::string echoed;
    std::size_t datagram = 0;
    CYT_REQUIRE(responder.registerProtocolHandler(
        kEcho, [](const std::shared_ptr<IPeerSession> &, const std::shared_ptr<IStream> &stream) {
            StreamCallbacks callbacks;
            callbacks.onData = [weak = std::weak_ptr<IStream>(stream)](std::span<const std::uint8_t> data) {
                if (const std::shared_ptr<IStream> self = weak.lock()) {
                    CYT_CHECK(self->send(data));
                }
            };
            stream->setCallbacks(std::move(callbacks));
        }));
    const std::shared_ptr<IPeerSession> other = responder.findSession(initiatorId);
    CYT_REQUIRE(other != nullptr);
    other->setDatagramHandler(2, [&](std::uint8_t, std::span<const std::uint8_t> payload) {
        monitor.update([&] { datagram = payload.size(); });
    });
    Result<std::shared_ptr<IStream>> stream = session->openStream(kEcho);
    CYT_REQUIRE(stream);
    StreamCallbacks callbacks;
    callbacks.onData = [&](std::span<const std::uint8_t> data) {
        monitor.update([&] { echoed.append(asStringView(data)); });
    };
    (*stream)->setCallbacks(std::move(callbacks));
    const std::string message(20000, 'r');
    CYT_REQUIRE((*stream)->send(asBytes(message)));
    // Datagrams may be lost (the lossy relay test): send one until one arrives.
    for (int attempt = 0; attempt < 200 && !monitor.read([&] { return datagram == 1200; }); ++attempt) {
        CYT_REQUIRE(session->sendDatagram(2, std::vector<std::uint8_t>(1200, 9)));
        (void)monitor.waitFor([&] { return datagram == 1200; }, 50ms);
    }
    CYT_REQUIRE(monitor.waitFor([&] { return echoed.size() == message.size() && datagram == 1200; }));
    CYT_CHECK(monitor.read([&] { return echoed; }) == message);
    CYT_CHECK(eventually([&] { return session->metrics().rttMs > 0.0; }));
    (*stream)->close();
}

} // namespace

CYT_TEST(the_rendezvous_server_introduces_peers_that_then_talk_directly) {
    Rendezvous rendezvous;
    const std::shared_ptr<IPeerSession> session = rendezvous.aliceToBob();
    CYT_CHECK(session->remotePeerId() == rendezvous.bob->localPeerId());
    CYT_CHECK(session->metrics().mode == ConnectionMode::Loopback); // direct, not through the server
    CYT_CHECK(
        eventually([&] { return rendezvous.bob->findSession(rendezvous.alice->localPeerId()) != nullptr; }));
    exercise(session, *rendezvous.bob, rendezvous.alice->localPeerId());

    // An address is still accepted, and a known session is returned as before.
    CYT_CHECK(rendezvous.aliceToBob() == session);
}

CYT_TEST(the_rendezvous_server_relays_end_to_end_encrypted_sessions) {
    Rendezvous rendezvous(RelayPolicy::Always);
    const std::shared_ptr<IPeerSession> session = rendezvous.aliceToBob();
    CYT_CHECK(session->metrics().mode == ConnectionMode::Relayed);
    CYT_CHECK(session->maxDatagramSize() == 1200); // fragmentation hides the smaller relayed packets
    const std::shared_ptr<IPeerSession> bobSide =
        rendezvous.bob->findSession(rendezvous.alice->localPeerId());
    CYT_REQUIRE(bobSide != nullptr);
    CYT_CHECK(bobSide->metrics().mode == ConnectionMode::Relayed);
    exercise(session, *rendezvous.bob, rendezvous.alice->localPeerId());

    // The server only forwards: it has no session of its own between alice and bob.
    CYT_CHECK(rendezvous.server->findSession(rendezvous.alice->localPeerId()) != nullptr);
    CYT_CHECK(rendezvous.server->findSession(rendezvous.bob->localPeerId()) != nullptr);
}

CYT_TEST(the_rendezvous_server_reports_unknown_peers) {
    Rendezvous rendezvous;
    ConnectOptions options;
    options.peer = peerIdOf(makeIdentity()).value(); // never registered
    options.timeout = 5s;
    const auto start = std::chrono::steady_clock::now();
    CYT_CHECK(connectAndWait(*rendezvous.alice, options).error() == TransportError::PeerUnreachable);
    CYT_CHECK(std::chrono::steady_clock::now() - start < 3s);

    // Without a rendezvous server, an empty address is still refused.
    UdpPair pair;
    ConnectOptions noAddress;
    noAddress.peer = pair.bobId;
    CYT_CHECK(pair.alice->connect(noAddress, [](auto) {}).error() == TransportError::InvalidArgument);

    // Inconsistent rendezvous settings are refused.
    UdpOptions bad;
    bad.identity = makeIdentity();
    bad.rendezvousAddress = "127.0.0.1:1";
    CYT_CHECK(createUdpBackend(bad).error() == TransportError::InvalidArgument); // no server identity
    bad.rendezvousPeer = peerIdOf(bad.identity).value();
    CYT_CHECK(createUdpBackend(bad).error() == TransportError::InvalidArgument); // itself
}

CYT_TEST(a_relayed_session_survives_loss_on_both_legs) {
    // Loss on the clients' links: relayed packets cross two lossy legs.
    UdpOptions lossy;
    lossy.networkSim.enabled = true;
    lossy.networkSim.latencyMs = 5;
    lossy.networkSim.packetLossRatio = 0.05;
    Rendezvous rendezvous(RelayPolicy::Always, lossy);
    const std::shared_ptr<IPeerSession> session = rendezvous.aliceToBob();
    CYT_CHECK(session->metrics().mode == ConnectionMode::Relayed);
    exercise(session, *rendezvous.bob, rendezvous.alice->localPeerId());
}

CYT_TEST(a_relayed_handshake_survives_lost_introductions) {
    // The server's link loses 30 % of its packets: its single introduction request to bob is often
    // lost. The relayed handshake, authenticated by the server, must get through regardless.
    for (int round = 0; round < 10; ++round) {
        Rendezvous rendezvous(RelayPolicy::Always);
        NetworkSimConfig lossy;
        lossy.enabled = true;
        lossy.packetLossRatio = 0.3;
        lossy.seed = static_cast<std::uint64_t>(round) + 1;
        rendezvous.server->setNetworkSim(lossy);
        ConnectOptions options;
        options.peer = rendezvous.bob->localPeerId();
        options.timeout = 20s;
        const Result<std::shared_ptr<IPeerSession>> result = connectAndWait(*rendezvous.alice, options);
        CYT_REQUIRE(result);
        CYT_CHECK((*result)->metrics().mode == ConnectionMode::Relayed);
    }
}
