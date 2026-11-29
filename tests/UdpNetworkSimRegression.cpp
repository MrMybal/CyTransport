// UdpNetworkSimRegression: CyTransport::Udp under simulated WAN conditions.
//
// Both peers send through a lossy, jittery simulated link (NetworkSimConfig). A reliable stream must
// deliver every byte, intact and in order, while real-time datagrams sent at the same time keep the
// latency of the link itself: a datagram never waits for a stream retransmission (no head-of-line
// blocking). The stream bytes and the datagrams share the same packets, sockets and simulator.

#include "Probes.hpp"
#include "TestSupport.hpp"

#include <CyTransport/CyTransport.hpp>
#include <CyTransport/Udp/UdpBackend.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <thread>
#include <vector>

using namespace cytransport;
using namespace cytransport::udp;
using namespace std::chrono_literals;
using cytest::connectAndWait;
using cytest::Monitor;

namespace {

using SteadyClock = std::chrono::steady_clock;

constexpr std::string_view kBulk = "cytest/bulk/1.0";
constexpr double kLatencyMs = 30.0; // one way, on each side: about 60 ms of round trip
constexpr double kJitterMs = 10.0;
constexpr double kLoss = 0.10;

std::shared_ptr<UdpBackend> makeBackend(std::uint64_t seed) {
    UdpOptions options;
    options.identity = generateUdpIdentity().value();
    options.networkSim.enabled = true;
    options.networkSim.latencyMs = kLatencyMs;
    options.networkSim.jitterMs = kJitterMs;
    options.networkSim.packetLossRatio = kLoss;
    options.networkSim.seed = seed;
    Result<std::shared_ptr<UdpBackend>> backend = createUdpBackend(options);
    CYT_REQUIRE(backend);
    return std::move(backend).value();
}

double percentile(std::vector<double> values, double fraction) {
    if (values.empty()) {
        return 0.0;
    }
    std::sort(values.begin(), values.end());
    const auto index = static_cast<std::size_t>(fraction * static_cast<double>(values.size() - 1));
    return values[index];
}

} // namespace

CYT_TEST(udp_stream_survives_ten_percent_loss_while_datagrams_keep_link_latency) {
    constexpr std::size_t kTotal = 2 * 1024 * 1024;
    constexpr int kDatagramIntervalMs = 5;

    struct Received {
        Monitor monitor;
        std::size_t bytes = 0;
        std::uint64_t checksum = 0;
        bool closed = false;
        TransportError reason = TransportError::InternalError;
        std::vector<double> datagramDelaysMs;
        std::vector<int> sequences;
    } received;
    bool writable = false;
    Monitor writer;

    const std::shared_ptr<UdpBackend> alice = makeBackend(11);
    const std::shared_ptr<UdpBackend> bob = makeBackend(22);
    const SteadyClock::time_point origin = SteadyClock::now();
    CYT_REQUIRE(bob->registerProtocolHandler(
        kBulk, [&](const std::shared_ptr<IPeerSession> &, const std::shared_ptr<IStream> &stream) {
            StreamCallbacks callbacks;
            callbacks.onData = [&](std::span<const std::uint8_t> data) {
                received.monitor.update([&] {
                    for (const std::uint8_t byte : data) {
                        received.checksum = received.checksum * 131 + byte;
                    }
                    received.bytes += data.size();
                });
            };
            callbacks.onClosed = [&](TransportError reason) {
                received.monitor.update([&] {
                    received.closed = true;
                    received.reason = reason;
                });
            };
            stream->setCallbacks(std::move(callbacks));
        }));
    CYT_REQUIRE(bob->listen("127.0.0.1:0"));

    ConnectOptions toBob;
    toBob.peer = bob->localPeerId();
    toBob.address = bob->listeningAddress();
    Result<std::shared_ptr<IPeerSession>> connected = connectAndWait(*alice, toBob);
    CYT_REQUIRE(connected);
    const std::shared_ptr<IPeerSession> session = *connected;
    const std::shared_ptr<IPeerSession> bobSide = bob->findSession(alice->localPeerId());
    CYT_REQUIRE(bobSide != nullptr);
    bobSide->setDatagramHandler(1, [&](std::uint8_t, std::span<const std::uint8_t> payload) {
        int sequence = 0;
        std::int64_t sentMicros = 0;
        std::memcpy(&sequence, payload.data(), sizeof(sequence));
        std::memcpy(&sentMicros, payload.data() + sizeof(sequence), sizeof(sentMicros));
        const double nowMs = std::chrono::duration<double, std::milli>(SteadyClock::now() - origin).count();
        received.monitor.update([&] {
            received.datagramDelaysMs.push_back(nowMs - static_cast<double>(sentMicros) / 1000.0);
            received.sequences.push_back(sequence);
        });
    });

    // Real-time datagrams, every 5 ms, for as long as the bulk transfer runs.
    std::atomic<bool> transferDone{false};
    std::atomic<int> datagramsSent{0};
    std::thread ticker([&] {
        for (int sequence = 0; !transferDone.load(); ++sequence) {
            std::array<std::uint8_t, 64> payload{};
            const std::int64_t sentMicros =
                std::chrono::duration_cast<std::chrono::microseconds>(SteadyClock::now() - origin).count();
            std::memcpy(payload.data(), &sequence, sizeof(sequence));
            std::memcpy(payload.data() + sizeof(sequence), &sentMicros, sizeof(sentMicros));
            if (session->sendDatagram(1, payload)) {
                datagramsSent.fetch_add(1);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{kDatagramIntervalMs});
        }
    });

    // The bulk transfer, on a reliable stream, with the contract's backpressure.
    Result<std::shared_ptr<IStream>> opened = session->openStream(kBulk, StreamPriority::Background);
    CYT_REQUIRE(opened);
    const std::shared_ptr<IStream> stream = *opened;
    StreamCallbacks callbacks;
    callbacks.onWritable = [&] { writer.update([&] { writable = true; }); };
    stream->setCallbacks(std::move(callbacks));

    const SteadyClock::time_point start = SteadyClock::now();
    std::vector<std::uint8_t> chunk(16 * 1024);
    std::uint64_t expected = 0;
    std::size_t sent = 0;
    while (sent < kTotal) {
        for (std::size_t i = 0; i < chunk.size(); ++i) {
            chunk[i] = static_cast<std::uint8_t>((sent + i) * 13 + 5);
        }
        const Status status = stream->send(chunk);
        if (!status) {
            CYT_REQUIRE(status.error() == TransportError::BufferFull);
            CYT_REQUIRE(writer.waitFor([&] { return writable; }, 60s));
            writer.update([&] { writable = false; });
            continue;
        }
        for (const std::uint8_t byte : chunk) {
            expected = expected * 131 + byte;
        }
        sent += chunk.size();
    }
    stream->close();

    const bool delivered = received.monitor.waitFor([&] { return received.closed; }, 120s);
    const double seconds = std::chrono::duration<double>(SteadyClock::now() - start).count();
    transferDone.store(true);
    ticker.join();
    CYT_REQUIRE(delivered);

    // 100 % of the bytes, intact, then the graceful close.
    CYT_CHECK(received.monitor.read([&] { return received.bytes; }) == kTotal);
    CYT_CHECK(received.monitor.read([&] { return received.checksum; }) == expected);
    CYT_CHECK(received.monitor.read([&] { return received.reason; }) == TransportError::None);

    // The datagrams kept the latency of the link: one way, latency + jitter at most, plus scheduling
    // slack. A datagram that had waited for a stream retransmission would show at least one more
    // round trip (about 60 ms).
    std::this_thread::sleep_for(std::chrono::milliseconds{static_cast<int>(kLatencyMs + kJitterMs) + 100});
    const std::vector<double> delays = received.monitor.read([&] { return received.datagramDelaysMs; });
    const int datagramCount = datagramsSent.load();
    const double deliveredRatio = static_cast<double>(delays.size()) / static_cast<double>(datagramCount);
    const double p50 = percentile(delays, 0.50);
    const double p95 = percentile(delays, 0.95);
    const double worst = percentile(delays, 1.0);
    const LinkMetrics metrics = session->metrics();
    std::printf("    %zu bytes in %.2f s (%.0f KiB/s); %d datagrams sent, %.1f %% delivered; one-way delay "
                "p50 %.1f ms, p95 %.1f ms, max %.1f ms; rtt %.1f ms, jitter %.1f ms, loss %.3f, bandwidth "
                "%llu bit/s\n",
                kTotal, seconds, static_cast<double>(kTotal) / 1024.0 / seconds, datagramCount,
                100.0 * deliveredRatio, p50, p95, worst, metrics.rttMs, metrics.jitterMs,
                metrics.packetLossRatio, static_cast<unsigned long long>(metrics.estimatedBandwidthBps));

    CYT_CHECK(datagramCount > 20);
    CYT_CHECK(deliveredRatio > 1.0 - kLoss - 0.08); // about 10 % lost, never retransmitted
    CYT_CHECK(deliveredRatio < 1.0 - kLoss + 0.08);
    CYT_CHECK(p50 >= kLatencyMs - kJitterMs - 1.0);
    CYT_CHECK(p50 < kLatencyMs + kJitterMs + 15.0);
    CYT_CHECK(p95 < kLatencyMs + kJitterMs + 30.0);

    // The link metrics measured the simulated path.
    CYT_CHECK(metrics.rttMs > 2 * (kLatencyMs - kJitterMs));
    CYT_CHECK(metrics.rttMs < 2 * (kLatencyMs + kJitterMs) + 60.0);
    CYT_CHECK(metrics.packetLossRatio > 0.04);
    CYT_CHECK(metrics.packetLossRatio < 0.2);
    CYT_CHECK(metrics.estimatedBandwidthBps > 0);

    alice->shutdown();
    bob->shutdown();
}

CYT_TEST(udp_network_sim_can_be_changed_at_run_time) {
    Monitor monitor;
    int received = 0;
    UdpOptions options;
    options.identity = generateUdpIdentity().value();
    const std::shared_ptr<UdpBackend> alice = createUdpBackend(options).value();
    options.identity = generateUdpIdentity().value();
    const std::shared_ptr<UdpBackend> bob = createUdpBackend(options).value();
    CYT_REQUIRE(bob->listen("127.0.0.1:0"));
    ConnectOptions toBob;
    toBob.peer = bob->localPeerId();
    toBob.address = bob->listeningAddress();
    const std::shared_ptr<IPeerSession> session = connectAndWait(*alice, toBob).value();
    const std::shared_ptr<IPeerSession> bobSide = bob->findSession(alice->localPeerId());
    CYT_REQUIRE(bobSide != nullptr);
    bobSide->setDatagramHandler(
        1, [&](std::uint8_t, std::span<const std::uint8_t>) { monitor.update([&] { ++received; }); });

    // A dead link: nothing arrives, the session stays up.
    NetworkSimConfig dead;
    dead.enabled = true;
    dead.packetLossRatio = 1.0;
    alice->setNetworkSim(dead);
    CYT_CHECK(alice->networkSim().packetLossRatio == 1.0);
    for (int i = 0; i < 20; ++i) {
        CYT_CHECK(session->sendDatagram(1, asBytes("lost")));
    }
    std::this_thread::sleep_for(100ms);
    CYT_CHECK(monitor.read([&] { return received; }) == 0);

    // A 150 ms link, then healed.
    NetworkSimConfig slow;
    slow.enabled = true;
    slow.latencyMs = 150;
    alice->setNetworkSim(slow);
    const SteadyClock::time_point sentAt = SteadyClock::now();
    CYT_CHECK(session->sendDatagram(1, asBytes("slow")));
    CYT_REQUIRE(monitor.waitFor([&] { return received == 1; }));
    CYT_CHECK(SteadyClock::now() - sentAt >= 140ms);

    alice->setNetworkSim(NetworkSimConfig{});
    const SteadyClock::time_point fastAt = SteadyClock::now();
    CYT_CHECK(session->sendDatagram(1, asBytes("fast")));
    CYT_REQUIRE(monitor.waitFor([&] { return received == 2; }));
    CYT_CHECK(SteadyClock::now() - fastAt < 100ms);
    CYT_CHECK(session->isConnected());

    alice->shutdown();
    bob->shutdown();
}

namespace {

/// Counts what arrives on a stream.
struct Sink {
    std::atomic<std::uint64_t> bytes{0};
};

} // namespace

CYT_TEST(udp_flows_share_a_bottleneck_without_filling_its_queue) {
    // One sender, two receivers, one 8 Mbit/s uplink with 20 ms of latency: two bulk streams compete
    // for it while a datagram flow measures how much the bottleneck queue grows.
    constexpr std::uint64_t kCapacityBps = 8'000'000;
    constexpr double kBottleneckLatencyMs = 20.0;
    Sink toBob;
    Sink toCarol;
    Monitor monitor;
    std::vector<double> delaysMs;
    const SteadyClock::time_point origin = SteadyClock::now();

    UdpOptions senderOptions;
    senderOptions.identity = generateUdpIdentity().value();
    senderOptions.networkSim.enabled = true;
    senderOptions.networkSim.latencyMs = kBottleneckLatencyMs;
    senderOptions.networkSim.bandwidthLimitBps = kCapacityBps;
    const std::shared_ptr<UdpBackend> alice = createUdpBackend(senderOptions).value();
    std::vector<std::shared_ptr<UdpBackend>> receivers;
    std::vector<std::shared_ptr<IPeerSession>> sessions;
    for (Sink *sink : {&toBob, &toCarol}) {
        UdpOptions options;
        options.identity = generateUdpIdentity().value();
        options.streamReceiveWindow =
            4 * 1024 * 1024; // flow control out of the way: congestion control decides
        const std::shared_ptr<UdpBackend> receiver = createUdpBackend(options).value();
        CYT_REQUIRE(receiver->registerProtocolHandler(
            kBulk, [sink](const std::shared_ptr<IPeerSession> &, const std::shared_ptr<IStream> &stream) {
                StreamCallbacks callbacks;
                callbacks.onData = [sink](std::span<const std::uint8_t> data) { sink->bytes += data.size(); };
                stream->setCallbacks(std::move(callbacks));
            }));
        CYT_REQUIRE(receiver->listen("127.0.0.1:0"));
        ConnectOptions to;
        to.peer = receiver->localPeerId();
        to.address = receiver->listeningAddress();
        sessions.push_back(connectAndWait(*alice, to).value());
        receivers.push_back(receiver);
    }
    const std::shared_ptr<IPeerSession> probeSide = receivers[0]->findSession(alice->localPeerId());
    CYT_REQUIRE(probeSide != nullptr);
    probeSide->setDatagramHandler(1, [&](std::uint8_t, std::span<const std::uint8_t> payload) {
        std::int64_t sentMicros = 0;
        std::memcpy(&sentMicros, payload.data(), sizeof(sentMicros));
        const double nowMs = std::chrono::duration<double, std::milli>(SteadyClock::now() - origin).count();
        monitor.update([&] { delaysMs.push_back(nowMs - static_cast<double>(sentMicros) / 1000.0); });
    });

    std::atomic<bool> stop{false};
    std::vector<std::thread> writers;
    for (const std::shared_ptr<IPeerSession> &session : sessions) {
        writers.emplace_back([&stop, session] {
            const std::shared_ptr<IStream> stream =
                session->openStream(kBulk, StreamPriority::Background).value();
            const std::vector<std::uint8_t> chunk(16 * 1024, 0x5a);
            while (!stop.load()) {
                if (!stream->send(chunk)) {
                    std::this_thread::sleep_for(1ms); // the window is full: the network is the limit
                }
            }
        });
    }
    std::thread prober([&] {
        while (!stop.load()) {
            std::array<std::uint8_t, 32> payload{};
            const std::int64_t sentMicros =
                std::chrono::duration_cast<std::chrono::microseconds>(SteadyClock::now() - origin).count();
            std::memcpy(payload.data(), &sentMicros, sizeof(sentMicros));
            (void)sessions[0]->sendDatagram(1, payload);
            std::this_thread::sleep_for(10ms);
        }
    });

    // Warm-up, then measurement.
    std::this_thread::sleep_for(2s);
    const std::uint64_t bobStart = toBob.bytes.load();
    const std::uint64_t carolStart = toCarol.bytes.load();
    const std::size_t probesStart = monitor.read([&] { return delaysMs.size(); });
    const SteadyClock::time_point measureStart = SteadyClock::now();
    std::this_thread::sleep_for(3s);
    const double seconds = std::chrono::duration<double>(SteadyClock::now() - measureStart).count();
    const auto bob = static_cast<double>(toBob.bytes.load() - bobStart);
    const auto carol = static_cast<double>(toCarol.bytes.load() - carolStart);
    std::vector<double> delays = monitor.read([&] { return delaysMs; });
    stop.store(true);
    for (std::thread &writer : writers) {
        writer.join();
    }
    prober.join();
    delays.erase(delays.begin(), delays.begin() + static_cast<std::ptrdiff_t>(probesStart));

    const double utilisation = (bob + carol) * 8.0 / seconds / static_cast<double>(kCapacityBps);
    const double fairness = std::min(bob, carol) / std::max(bob, carol);
    const double p50 = percentile(delays, 0.5);
    const double p95 = percentile(delays, 0.95);
    std::printf(
        "    bottleneck %.0f %% used; flows %.0f / %.0f KiB/s (fairness %.2f); queueing delay p50 %.1f ms, "
        "p95 %.1f ms over %.0f ms of latency; rtt %.1f / %.1f ms, bandwidth estimate %llu / %llu bit/s\n",
        100.0 * utilisation, bob / 1024.0 / seconds, carol / 1024.0 / seconds, fairness,
        p50 - kBottleneckLatencyMs, p95 - kBottleneckLatencyMs, kBottleneckLatencyMs,
        sessions[0]->metrics().rttMs, sessions[1]->metrics().rttMs,
        static_cast<unsigned long long>(sessions[0]->metrics().estimatedBandwidthBps),
        static_cast<unsigned long long>(sessions[1]->metrics().estimatedBandwidthBps));

    CYT_CHECK(utilisation > 0.6);                  // the link is used...
    CYT_CHECK(utilisation < 1.05);                 // ...within its capacity
    CYT_CHECK(fairness > 0.5);                     // the flows converge on equal shares (ProbeRTT)
    CYT_CHECK(p95 < kBottleneckLatencyMs + 250.0); // the queue stays far from the simulated 1 s buffer

    alice->shutdown();
    for (const std::shared_ptr<UdpBackend> &receiver : receivers) {
        receiver->shutdown();
    }
}
