// End-to-end tests of CyTransport::Tls: two backends ("alice" and "bob") talking over real TCP
// sockets on 127.0.0.1, each with a certificate generated for the test.
//
// As in the loopback tests, the state that callbacks touch is declared before the TlsPair, whose
// destructor shuts both backends down and so waits for every callback to return.

#include "Probes.hpp"
#include "TestSupport.hpp"

#include <CyTransport/CyTransport.hpp>
#include <CyTransport/Tls/TlsBackend.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace cytransport;
using namespace cytransport::tls;
using namespace std::chrono_literals;
using cytest::Accepted;
using cytest::connectAndWait;
using cytest::Monitor;
using cytest::SessionRecorder;
using cytest::StreamProbe;

namespace {

constexpr std::string_view kEcho = "cytest/echo/1.0";
constexpr std::string_view kSink = "cytest/sink/1.0";

TlsIdentity makeIdentity(std::string_view name) {
    Result<TlsIdentity> identity = generateTlsIdentity(name);
    CYT_REQUIRE(identity);
    return std::move(identity).value();
}

std::shared_ptr<TlsBackend> makeBackend(const TlsIdentity &identity, TlsOptions options = {}) {
    options.identity = identity;
    Result<std::shared_ptr<TlsBackend>> backend = createTlsBackend(options);
    CYT_REQUIRE(backend);
    return std::move(backend).value();
}

/// Two backends; bob listens on 127.0.0.1.
struct TlsPair {
    TlsIdentity aliceIdentity = makeIdentity("alice");
    TlsIdentity bobIdentity = makeIdentity("bob");
    std::shared_ptr<TlsBackend> alice;
    std::shared_ptr<TlsBackend> bob;
    PeerId aliceId;
    PeerId bobId;

    explicit TlsPair(const TlsOptions &aliceOptions = {}, const TlsOptions &bobOptions = {})
        : alice(makeBackend(aliceIdentity, aliceOptions)), bob(makeBackend(bobIdentity, bobOptions)),
          aliceId(alice->localPeerId()), bobId(bob->localPeerId()) {
        CYT_REQUIRE(bob->listen("127.0.0.1:0"));
    }

    ~TlsPair() {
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

} // namespace

// ---------------------------------------------------------------------------------------------------
// Identity
// ---------------------------------------------------------------------------------------------------

CYT_TEST(the_peer_id_is_the_sha256_of_the_certificate) {
    const TlsIdentity alice = makeIdentity("alice");
    const TlsIdentity bob = makeIdentity("bob");
    CYT_CHECK(alice.certificatePem.find("BEGIN CERTIFICATE") != std::string::npos);
    CYT_CHECK(alice.privateKeyPem.find("PRIVATE KEY") != std::string::npos);

    const Result<PeerId> aliceId = peerIdFromCertificatePem(alice.certificatePem);
    const Result<PeerId> bobId = peerIdOf(bob);
    CYT_REQUIRE(aliceId && bobId);
    CYT_CHECK(!aliceId->isNull());
    CYT_CHECK(*aliceId != *bobId);

    const std::shared_ptr<TlsBackend> backend = makeBackend(alice);
    CYT_CHECK(backend->name() == "tls-tcp");
    CYT_CHECK(backend->localPeerId() == *aliceId);
    CYT_CHECK(backend->listeningAddress().empty());

    // A Syncthing home holds cert.pem and key.pem.
    const std::filesystem::path home =
        std::filesystem::temp_directory_path() / ("cytransport-tls-test-" + aliceId->toShortHex());
    std::filesystem::create_directories(home);
    std::ofstream(home / "cert.pem", std::ios::binary) << alice.certificatePem;
    std::ofstream(home / "key.pem", std::ios::binary) << alice.privateKeyPem;
    const TlsIdentity fromFiles = TlsIdentity::fromSyncthingHome(home);
    CYT_CHECK(peerIdFromCertificateFile(home / "cert.pem").valueOr(PeerId{}) == *aliceId);
    CYT_CHECK(makeBackend(fromFiles)->localPeerId() == *aliceId);
    std::filesystem::remove_all(home);

    // Unreadable, malformed or mismatched material is refused.
    CYT_CHECK(peerIdFromCertificatePem("not a certificate").error() == TransportError::InvalidArgument);
    CYT_CHECK(peerIdFromCertificateFile(home / "missing.pem").error() == TransportError::InvalidArgument);
    TlsOptions mismatched;
    mismatched.identity.certificatePem = alice.certificatePem;
    mismatched.identity.privateKeyPem = bob.privateKeyPem;
    CYT_CHECK(createTlsBackend(mismatched).error() == TransportError::InvalidArgument);
    CYT_CHECK(createTlsBackend(TlsOptions{}).error() == TransportError::InvalidArgument);
}

// ---------------------------------------------------------------------------------------------------
// Sessions
// ---------------------------------------------------------------------------------------------------

CYT_TEST(connect_establishes_one_authenticated_session) {
    const auto aliceEvents = std::make_shared<SessionRecorder>();
    const auto bobEvents = std::make_shared<SessionRecorder>();
    TlsPair pair;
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

    // Keep-alive pings measure the round-trip time.
    CYT_CHECK(eventually([&] { return session->metrics().rttMs > 0.0; }));
}

CYT_TEST(connect_reports_failures) {
    TlsPair pair;
    const ConnectOptions toBob = pair.toBob();

    // The certificate must match the pinned identity.
    ConnectOptions impostor = toBob;
    impostor.peer = peerIdOf(makeIdentity("mallory")).value();
    CYT_CHECK(connectAndWait(*pair.alice, impostor).error() == TransportError::AuthenticationFailed);
    CYT_CHECK(pair.alice->findSession(pair.bobId) == nullptr);

    ConnectOptions invalid = toBob;
    invalid.peer = PeerId{};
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

    // Nobody listens on a port that was released.
    pair.bob->stopListening();
    CYT_CHECK(pair.bob->listeningAddress().empty());
    std::this_thread::sleep_for(100ms); // the I/O thread closes the socket asynchronously
    CYT_CHECK(eventually(
        [&] { return connectAndWait(*pair.alice, toBob).error() == TransportError::PeerUnreachable; }));

    pair.alice->shutdown();
    CYT_CHECK(pair.alice->connect(toBob, [](auto) {}).error() == TransportError::ShuttingDown);
}

CYT_TEST(session_close_ends_streams_and_notifies_both_sides) {
    const auto aliceEvents = std::make_shared<SessionRecorder>();
    const auto bobEvents = std::make_shared<SessionRecorder>();
    StreamProbe aliceProbe;
    StreamProbe bobProbe;
    TlsPair pair;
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
    TlsPair pair;
    pair.alice->addSessionObserver(aliceEvents);
    pair.bob->addSessionObserver(bobEvents);
    const std::shared_ptr<IPeerSession> session = pair.connect();
    CYT_REQUIRE(bobEvents->waitOpened(1));

    pair.bob->shutdown();
    CYT_CHECK(bobEvents->closed() == 1); // delivered before shutdown() returned
    CYT_CHECK(bobEvents->closeReason() == TransportError::ShuttingDown);
    CYT_REQUIRE(aliceEvents->waitClosed(1));
    CYT_CHECK(aliceEvents->closeReason() == TransportError::Disconnected);
    CYT_CHECK(!session->isConnected());
    CYT_CHECK(pair.bob->listen("127.0.0.1:0").error() == TransportError::ShuttingDown);
}

CYT_TEST(an_idle_peer_times_out) {
    const auto aliceEvents = std::make_shared<SessionRecorder>();
    TlsOptions aliceOptions;
    aliceOptions.idleTimeout = 300ms;
    TlsOptions bobOptions;
    bobOptions.keepAliveInterval = 60s; // bob pings once, then stays silent
    TlsPair pair(aliceOptions, bobOptions);
    pair.alice->addSessionObserver(aliceEvents);
    const std::shared_ptr<IPeerSession> session = pair.connect();
    CYT_REQUIRE(aliceEvents->waitClosed(1));
    CYT_CHECK(aliceEvents->closeReason() == TransportError::Timeout);
    CYT_CHECK(!session->isConnected());
}

CYT_TEST(simultaneous_connects_converge_on_one_session) {
    for (int round = 0; round < 5; ++round) {
        const auto aliceEvents = std::make_shared<SessionRecorder>();
        const auto bobEvents = std::make_shared<SessionRecorder>();
        StreamProbe probe;
        TlsPair pair;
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

// ---------------------------------------------------------------------------------------------------
// Streams
// ---------------------------------------------------------------------------------------------------

CYT_TEST(stream_echoes_and_closes_gracefully) {
    StreamProbe aliceProbe;
    StreamProbe bobProbe;
    Accepted accepted;
    TlsPair pair;
    CYT_REQUIRE(pair.bob->registerProtocolHandler(kEcho, [&](const std::shared_ptr<IPeerSession> &session,
                                                             const std::shared_ptr<IStream> &stream) {
        CYT_CHECK(session->remotePeerId() == pair.aliceId);
        CYT_CHECK(stream->protocolId() == kEcho);
        CYT_CHECK(stream->priority() == StreamPriority::High);
        StreamCallbacks callbacks = bobProbe.callbacks();
        callbacks.onData = [&, weak = std::weak_ptr<IStream>(stream)](std::span<const std::uint8_t> data) {
            bobProbe.callbacks().onData(data);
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
    CYT_REQUIRE(stream->send(asBytes("hello ")));
    CYT_REQUIRE(stream->send(asBytes("bob")));
    CYT_REQUIRE(aliceProbe.waitReceived(9));
    CYT_CHECK(aliceProbe.received() == "hello bob");

    stream->close();
    CYT_CHECK(!stream->isOpen());
    CYT_CHECK(stream->send(asBytes("late")).error() == TransportError::StreamClosed);
    CYT_REQUIRE(aliceProbe.waitClosed());
    CYT_REQUIRE(bobProbe.waitClosed());
    CYT_CHECK(aliceProbe.closeReason() == TransportError::None);
    CYT_CHECK(bobProbe.closeReason() == TransportError::None);
    CYT_REQUIRE(accepted.wait());
    CYT_CHECK(!accepted.get()->isOpen());
}

CYT_TEST(data_and_close_sent_before_callbacks_are_installed_are_not_lost) {
    StreamProbe bobProbe;
    Accepted accepted;
    TlsPair pair;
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
    std::this_thread::sleep_for(100ms); // let the data and the Close arrive first
    accepted.get()->setCallbacks(bobProbe.callbacks());
    CYT_REQUIRE(bobProbe.waitClosed());
    CYT_CHECK(bobProbe.received() == "early");
    CYT_CHECK(bobProbe.closeReason() == TransportError::None);
}

CYT_TEST(protocols_without_a_handler_are_refused) {
    StreamProbe probe;
    TlsPair pair;
    const std::shared_ptr<IPeerSession> session = pair.connect();
    CYT_CHECK(session->openStream("").error() == TransportError::InvalidArgument);
    Result<std::shared_ptr<IStream>> opened = session->openStream("cytest/unknown/1.0");
    CYT_REQUIRE(opened);
    (*opened)->setCallbacks(probe.callbacks());
    CYT_REQUIRE(probe.waitClosed());
    CYT_CHECK(probe.closeReason() == TransportError::ProtocolNotSupported);
    CYT_CHECK(session->isConnected());
}

CYT_TEST(backpressure_refuses_a_full_stream_then_signals_writable) {
    StreamProbe aliceProbe;
    StreamProbe bobProbe;
    Accepted accepted;
    TlsOptions bobOptions;
    bobOptions.streamReceiveWindow = 4096;
    TlsPair pair({}, bobOptions);
    CYT_REQUIRE(pair.bob->registerProtocolHandler(
        kSink, [&](const std::shared_ptr<IPeerSession> &, const std::shared_ptr<IStream> &stream) {
            stream->setReadEnabled(false);
            stream->setCallbacks(bobProbe.callbacks());
            accepted.set(stream);
        }));

    const std::shared_ptr<IPeerSession> session = pair.connect();
    Result<std::shared_ptr<IStream>> opened = session->openStream(kSink);
    CYT_REQUIRE(opened);
    const std::shared_ptr<IStream> stream = *opened;
    stream->setCallbacks(aliceProbe.callbacks());

    const std::vector<std::uint8_t> chunk(1024, 0x5a);
    std::size_t acceptedBytes = 0;
    Status status;
    for (int i = 0; i < 64 && (status = stream->send(chunk)); ++i) {
        acceptedBytes += chunk.size();
    }
    CYT_REQUIRE(!status);
    CYT_CHECK(status.error() == TransportError::BufferFull);
    CYT_CHECK(acceptedBytes == 4096); // the window, in whole sends

    CYT_REQUIRE(accepted.wait());
    std::this_thread::sleep_for(50ms);
    CYT_CHECK(bobProbe.received().empty()); // reading is paused
    accepted.get()->setReadEnabled(true);
    CYT_REQUIRE(bobProbe.waitReceived(acceptedBytes));
    CYT_REQUIRE(aliceProbe.waitWritable(1));
    CYT_CHECK(stream->send(chunk));
    CYT_REQUIRE(bobProbe.waitReceived(acceptedBytes + chunk.size()));
    CYT_CHECK(aliceProbe.writableCount() == 1);
}

CYT_TEST(a_large_transfer_arrives_intact) {
    constexpr std::size_t kTotal = 8 * 1024 * 1024;
    Monitor monitor;
    std::size_t received = 0;
    std::uint64_t checksum = 0;
    bool writable = false;
    TlsPair pair;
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
    CYT_CHECK(session->metrics().bytesSent >= kTotal);
}

CYT_TEST(abort_resets_both_sides) {
    StreamProbe aliceProbe;
    StreamProbe bobProbe;
    Accepted accepted;
    TlsPair pair;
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

// ---------------------------------------------------------------------------------------------------
// Datagrams
// ---------------------------------------------------------------------------------------------------

CYT_TEST(datagrams_are_delivered_whole_to_the_handler_of_their_channel) {
    Monitor monitor;
    std::vector<std::pair<int, std::string>> bobReceived;
    std::string aliceReceived;
    TlsPair pair;
    const std::shared_ptr<IPeerSession> session = pair.connect();
    const std::shared_ptr<IPeerSession> bobSide = pair.bobSide();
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

    CYT_CHECK(session->sendDatagram(7, std::vector<std::uint8_t>(1200)));
    CYT_CHECK(session->sendDatagram(7, std::vector<std::uint8_t>(1201)).error() ==
              TransportError::MessageTooLarge);
    CYT_REQUIRE(monitor.waitFor([&] { return bobReceived.size() == 2; }));
    CYT_CHECK(monitor.read([&] { return bobReceived[1].second.size(); }) == 1200);
    CYT_CHECK(session->metrics().packetLossRatio == 0.0);
}

CYT_TEST(the_smaller_datagram_limit_of_the_two_peers_applies) {
    TlsOptions bobOptions;
    bobOptions.maxDatagramSize = 0;
    TlsPair pair({}, bobOptions);
    const std::shared_ptr<IPeerSession> session = pair.connect();
    CYT_CHECK(session->maxDatagramSize() == 0);
    CYT_CHECK(session->sendDatagram(1, asBytes("x")).error() == TransportError::NotSupported);
    CYT_CHECK(pair.bobSide()->maxDatagramSize() == 0);

    TlsOptions small;
    small.maxDatagramSize = 100;
    TlsPair other(small, {});
    CYT_CHECK(other.connect()->maxDatagramSize() == 100);
    CYT_CHECK(other.bobSide()->maxDatagramSize() == 100);
}
