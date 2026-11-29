// A game client and server over CyTransport::Udp, under simulated WAN conditions.
//
// The server streams state snapshots as datagrams (unreliable, never delayed by retransmissions)
// and the client sends chat lines on a reliable stream. Both sides run behind a simulated link of
// 120 ms round trip with 5 % loss, as a test of a game's netcode would. At the end, the client
// prints what it received and the link metrics the backend measured.

#include <CyTransport/CyTransport.hpp>
#include <CyTransport/Udp/UdpBackend.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>

using namespace cytransport;
using namespace std::chrono_literals;

namespace {

constexpr std::uint8_t kSnapshotChannel = 1;
constexpr std::string_view kChat = "demo/chat/1.0";

std::shared_ptr<udp::UdpBackend> makePeer(std::uint64_t seed) {
    udp::UdpOptions options;
    options.identity = udp::generateUdpIdentity().value();
    // Half of a 120 ms round trip on each side, 5 % loss and a little jitter.
    options.networkSim.enabled = true;
    options.networkSim.latencyMs = 60;
    options.networkSim.jitterMs = 5;
    options.networkSim.packetLossRatio = 0.05;
    options.networkSim.seed = seed;
    Result<std::shared_ptr<udp::UdpBackend>> backend = udp::createUdpBackend(options);
    if (!backend) {
        std::fprintf(stderr, "cannot create a UDP backend: %s\n", toString(backend.error()).data());
        std::exit(1);
    }
    return std::move(backend).value();
}

} // namespace

int main() {
    // State touched by callbacks is declared before the backends, which are shut down first.
    std::mutex mutex;
    std::condition_variable changed;
    int snapshots = 0;
    std::uint32_t lastTick = 0;
    std::string chat;

    const std::shared_ptr<udp::UdpBackend> server = makePeer(1);
    const std::shared_ptr<udp::UdpBackend> client = makePeer(2);

    // Server: prints the chat lines it receives.
    const Status registered = server->registerProtocolHandler(
        kChat, [&](const std::shared_ptr<IPeerSession> &, const std::shared_ptr<IStream> &stream) {
            StreamCallbacks callbacks;
            callbacks.onData = [&](std::span<const std::uint8_t> data) {
                std::lock_guard lock(mutex);
                chat.append(asStringView(data));
                changed.notify_all();
            };
            stream->setCallbacks(std::move(callbacks));
        });
    if (!registered || !server->listen("127.0.0.1:0")) {
        std::fprintf(stderr, "the server cannot listen\n");
        return 1;
    }

    // Client: connects with the server's identity pinned.
    std::shared_ptr<IPeerSession> session;
    {
        std::mutex connectMutex;
        std::condition_variable connected;
        bool done = false;
        ConnectOptions options;
        options.peer = server->localPeerId();
        options.address = server->listeningAddress();
        const Status started = client->connect(options, [&](Result<std::shared_ptr<IPeerSession>> result) {
            std::lock_guard lock(connectMutex);
            if (result) {
                session = std::move(result).value();
            }
            done = true;
            connected.notify_all();
        });
        std::unique_lock lock(connectMutex);
        connected.wait(lock, [&] { return done || !started; });
    }
    if (!session) {
        std::fprintf(stderr, "the client could not connect\n");
        return 1;
    }
    session->setDatagramHandler(kSnapshotChannel, [&](std::uint8_t, std::span<const std::uint8_t> payload) {
        std::uint32_t tick = 0;
        std::memcpy(&tick, payload.data(), sizeof(tick));
        std::lock_guard lock(mutex);
        ++snapshots;
        lastTick = tick; // a game keeps the newest snapshot and interpolates
    });

    // Server: 60 snapshots per second for two seconds.
    const std::shared_ptr<IPeerSession> serverSide = server->findSession(client->localPeerId());
    std::thread ticker([&] {
        for (std::uint32_t tick = 1; tick <= 120; ++tick) {
            std::uint8_t snapshot[256] = {};
            std::memcpy(snapshot, &tick, sizeof(tick));
            (void)serverSide->sendDatagram(kSnapshotChannel, snapshot);
            std::this_thread::sleep_for(16ms);
        }
    });

    // Client: a few chat lines on a reliable stream, which must all arrive.
    Result<std::shared_ptr<IStream>> stream = session->openStream(kChat, StreamPriority::Normal);
    if (stream) {
        for (const char *line : {"gl hf\n", "rush B\n", "gg\n"}) {
            (void)(*stream)->send(asBytes(std::string_view(line)));
        }
    }
    {
        std::unique_lock lock(mutex);
        changed.wait_for(lock, 10s, [&] { return chat.size() >= 17; });
    }
    ticker.join();
    std::this_thread::sleep_for(200ms);

    const LinkMetrics metrics = session->metrics();
    {
        std::lock_guard lock(mutex);
        std::printf("snapshots received: %d of 120 (last tick %u)\n", snapshots, lastTick);
        std::printf("chat received by the server, complete and in order:\n%s", chat.c_str());
    }
    std::printf("link: rtt %.1f ms, jitter %.1f ms, loss %.1f %%, estimated bandwidth %llu bit/s\n",
                metrics.rttMs, metrics.jitterMs, 100.0 * metrics.packetLossRatio,
                static_cast<unsigned long long>(metrics.estimatedBandwidthBps));

    client->shutdown();
    server->shutdown();
    return 0;
}
