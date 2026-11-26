// Two peers in one process, wired through the loopback backend.
//
// Bob serves an echo protocol on a reliable stream and answers datagrams. Alice connects, exchanges
// one message of each kind, then prints the link metrics. Replace createLoopbackBackend() with any
// other ITransportBackend and the rest of this file stays the same: that is the point of CyTransport.

#include <CyTransport/CyTransport.hpp>
#include <CyTransport/Loopback/LoopbackBackend.hpp>

#include <chrono>
#include <cstdio>
#include <future>
#include <memory>
#include <string>

using namespace cytransport;

namespace {

constexpr std::string_view kEchoProtocol = "demo/echo/1.0";
constexpr std::uint8_t kPingChannel = 1;
constexpr std::chrono::seconds kTimeout{5};

/// Bob's side of the echo protocol: send back whatever arrives.
void serveEcho(const std::shared_ptr<IPeerSession> &session, const std::shared_ptr<IStream> &stream) {
    std::printf("[bob]   stream \"%.*s\" opened by %s\n", static_cast<int>(stream->protocolId().size()),
                stream->protocolId().data(), session->remotePeerId().toShortHex().c_str());

    // The stream owns its callbacks: capture it weakly to avoid a reference cycle.
    StreamCallbacks callbacks;
    callbacks.onData = [weak = std::weak_ptr<IStream>(stream)](std::span<const std::uint8_t> data) {
        if (const std::shared_ptr<IStream> echo = weak.lock()) {
            if (!echo->send(data)) {
                // A real protocol would keep the data and retry from onWritable.
                std::printf("[bob]   echo refused\n");
            }
        }
    };
    callbacks.onClosed = [](TransportError reason) {
        std::printf("[bob]   stream closed (%s)\n", std::string(toString(reason)).c_str());
    };
    stream->setCallbacks(std::move(callbacks));
}

/// Bob answers every datagram of the ping channel on the session it arrived on.
class PingResponder final : public ISessionObserver {
public:
    void onSessionOpened(const std::shared_ptr<IPeerSession> &session) override {
        session->setDatagramHandler(
            kPingChannel, [weak = std::weak_ptr<IPeerSession>(session)](
                              std::uint8_t channelId, std::span<const std::uint8_t> payload) {
                if (const std::shared_ptr<IPeerSession> reply = weak.lock()) {
                    (void)reply->sendDatagram(channelId, payload); // unreliable by design: no retry
                }
            });
    }
    void onSessionClosed(const std::shared_ptr<IPeerSession> &session, TransportError reason) override {
        std::printf("[bob]   session with %s closed (%s)\n", session->remotePeerId().toShortHex().c_str(),
                    std::string(toString(reason)).c_str());
    }
};

template <class T>
bool ready(std::future<T> &future) {
    return future.wait_for(kTimeout) == std::future_status::ready;
}

} // namespace

int main() {
    const auto hub = loopback::createLoopbackHub();
    const PeerId aliceId = loopback::makeLoopbackPeerId("alice");
    const PeerId bobId = loopback::makeLoopbackPeerId("bob");

    // Promises are declared before the backends, which are destroyed (and shut down) first.
    std::promise<Result<std::shared_ptr<IPeerSession>>> connected;
    std::promise<std::string> echoed;
    std::promise<std::string> ponged;
    const auto responder = std::make_shared<PingResponder>();

    const std::shared_ptr<ITransportBackend> bob = loopback::createLoopbackBackend(hub, bobId);
    const std::shared_ptr<ITransportBackend> alice = loopback::createLoopbackBackend(hub, aliceId);

    // --- Bob: a server for the echo protocol ---
    bob->addSessionObserver(responder);
    if (!bob->registerProtocolHandler(kEchoProtocol, serveEcho) || !bob->listen()) {
        std::fprintf(stderr, "bob could not start\n");
        return 1;
    }

    // --- Alice: connect ---
    ConnectOptions options;
    options.peer = bobId;
    const Status started = alice->connect(options, [&](Result<std::shared_ptr<IPeerSession>> result) {
        connected.set_value(std::move(result));
    });
    auto connectedFuture = connected.get_future();
    if (!started || !ready(connectedFuture)) {
        std::fprintf(stderr, "connect did not start or timed out\n");
        return 1;
    }
    const Result<std::shared_ptr<IPeerSession>> connection = connectedFuture.get();
    if (!connection) {
        std::fprintf(stderr, "connect failed: %s\n", std::string(toString(connection.error())).c_str());
        return 1;
    }
    const std::shared_ptr<IPeerSession> session = *connection;
    std::printf("[alice] connected to %s\n", session->remotePeerId().toShortHex().c_str());

    // --- Alice: a reliable stream ---
    Result<std::shared_ptr<IStream>> opened = session->openStream(kEchoProtocol, StreamPriority::High);
    if (!opened) {
        std::fprintf(stderr, "openStream failed: %s\n", std::string(toString(opened.error())).c_str());
        return 1;
    }
    const std::shared_ptr<IStream> stream = *opened;
    StreamCallbacks callbacks;
    callbacks.onData = [&, done = false](std::span<const std::uint8_t> data) mutable {
        if (!std::exchange(done, true)) {
            echoed.set_value(std::string(asStringView(data)));
        }
    };
    stream->setCallbacks(std::move(callbacks));
    if (!stream->send(asBytes("hello over a stream"))) {
        std::fprintf(stderr, "send failed\n");
        return 1;
    }
    auto echoedFuture = echoed.get_future();
    if (!ready(echoedFuture)) {
        std::fprintf(stderr, "no echo\n");
        return 1;
    }
    std::printf("[alice] stream echo:   \"%s\"\n", echoedFuture.get().c_str());
    stream->close();

    // --- Alice: an unreliable datagram ---
    session->setDatagramHandler(
        kPingChannel, [&, done = false](std::uint8_t, std::span<const std::uint8_t> payload) mutable {
            if (!std::exchange(done, true)) {
                ponged.set_value(std::string(asStringView(payload)));
            }
        });
    if (!session->sendDatagram(kPingChannel, asBytes("hello over a datagram"))) {
        std::fprintf(stderr, "sendDatagram failed\n");
        return 1;
    }
    auto pongedFuture = ponged.get_future();
    if (!ready(pongedFuture)) {
        std::fprintf(stderr, "no datagram reply\n");
        return 1;
    }
    std::printf("[alice] datagram echo: \"%s\" (max datagram size %zu bytes)\n", pongedFuture.get().c_str(),
                session->maxDatagramSize());

    // --- Link metrics ---
    const LinkMetrics metrics = session->metrics();
    std::printf("[alice] link: mode=%s rtt=%.1f ms loss=%.0f %% sent=%llu B received=%llu B\n",
                std::string(toString(metrics.mode)).c_str(), metrics.rttMs, metrics.packetLossRatio * 100.0,
                static_cast<unsigned long long>(metrics.bytesSent),
                static_cast<unsigned long long>(metrics.bytesReceived));

    // shutdown() returns once every callback has run: nothing touches the promises afterwards.
    alice->shutdown();
    bob->shutdown();
    return 0;
}
