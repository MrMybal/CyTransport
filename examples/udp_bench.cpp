// CyTransportUdpBench: measures CyTransport::Udp on a real network, between two machines.
//
//   server:  CyTransportUdpBench server [address=0.0.0.0:7777]
//            Prints its PeerId. The identity is kept in udp_bench.identity, so the id stays the same.
//   client:  CyTransportUdpBench client <server-address> <server-peer-id> [seconds=10]
//                                [--latency ms] [--jitter ms] [--loss ratio] [--bandwidth bit/s]
//
// The client runs, at the same time, a bulk transfer on a reliable Background stream and a 50 Hz
// ping on datagrams that the server echoes. Every second it prints the goodput the server reports,
// the ping round trip (median and 95th percentile) and the link metrics of the session. The
// options apply simulated conditions on top of the real network, on the client's side.

#include <CyTransport/CyTransport.hpp>
#include <CyTransport/Udp/UdpBackend.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace cytransport;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {

constexpr std::string_view kBulk = "bench/bulk/1";
constexpr std::uint8_t kPing = 1;

udp::UdpIdentity loadOrCreateIdentity(const char *path) {
    udp::UdpIdentity identity;
    std::ifstream in(path, std::ios::binary);
    if (in.read(reinterpret_cast<char *>(identity.privateKey.data()),
                static_cast<std::streamsize>(identity.privateKey.size())) &&
        !identity.isNull()) {
        return identity;
    }
    identity = udp::generateUdpIdentity().value();
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char *>(identity.privateKey.data()),
              static_cast<std::streamsize>(identity.privateKey.size()));
    return identity;
}

void putU64(std::uint8_t *out, std::uint64_t value) {
    for (int i = 7; i >= 0; --i) {
        out[i] = static_cast<std::uint8_t>(value);
        value >>= 8;
    }
}

std::uint64_t getU64(const std::uint8_t *in) {
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value = (value << 8) | in[i];
    }
    return value;
}

double percentile(std::vector<double> values, double fraction) {
    if (values.empty()) {
        return 0.0;
    }
    std::sort(values.begin(), values.end());
    return values[static_cast<std::size_t>(fraction * static_cast<double>(values.size() - 1))];
}

// ---------------------------------------------------------------------------------------------------
// Server
// ---------------------------------------------------------------------------------------------------

int runServer(const std::string &address) {
    udp::UdpOptions options;
    options.identity = loadOrCreateIdentity("udp_bench.identity");
    options.streamReceiveWindow = 4 * 1024 * 1024;
    const std::shared_ptr<udp::UdpBackend> backend = udp::createUdpBackend(options).value();

    // The bulk stream: count, and report the total every 250 ms on the same stream.
    struct Counter {
        std::atomic<std::uint64_t> bytes{0};
        std::weak_ptr<IStream> stream;
    };
    std::mutex mutex;
    std::vector<std::shared_ptr<Counter>> counters;
    if (!backend->registerProtocolHandler(
            kBulk, [&](const std::shared_ptr<IPeerSession> &session, const std::shared_ptr<IStream> &stream) {
                auto counter = std::make_shared<Counter>();
                counter->stream = stream;
                StreamCallbacks callbacks;
                callbacks.onData = [counter](std::span<const std::uint8_t> data) {
                    counter->bytes += data.size();
                };
                stream->setCallbacks(std::move(callbacks));
                std::lock_guard lock(mutex);
                counters.push_back(counter);
                std::printf("bulk stream from %s\n", session->remotePeerId().toShortHex().c_str());
            })) {
        return 1;
    }

    // Datagram echo, on every session.
    struct Echo final : ISessionObserver {
        void onSessionOpened(const std::shared_ptr<IPeerSession> &session) override {
            std::printf("session with %s (%.*s)\n", session->remotePeerId().toShortHex().c_str(),
                        static_cast<int>(toString(session->metrics().mode).size()),
                        toString(session->metrics().mode).data());
            session->setDatagramHandler(kPing, [weak = std::weak_ptr<IPeerSession>(session)](
                                                   std::uint8_t, std::span<const std::uint8_t> payload) {
                if (const std::shared_ptr<IPeerSession> self = weak.lock()) {
                    (void)self->sendDatagram(kPing, payload);
                }
            });
        }
        void onSessionClosed(const std::shared_ptr<IPeerSession> &session, TransportError reason) override {
            std::printf("session with %s closed: %.*s\n", session->remotePeerId().toShortHex().c_str(),
                        static_cast<int>(toString(reason).size()), toString(reason).data());
        }
    };
    const auto echo = std::make_shared<Echo>();
    backend->addSessionObserver(echo);

    if (!backend->listen(address)) {
        std::fprintf(stderr, "cannot listen on %s\n", address.c_str());
        return 1;
    }
    std::printf("listening on %s\npeer id %s\n", backend->listeningAddress().c_str(),
                backend->localPeerId().toHex().c_str());
    std::fflush(stdout);
    for (;;) {
        std::this_thread::sleep_for(250ms);
        std::lock_guard lock(mutex);
        std::erase_if(counters, [](const std::shared_ptr<Counter> &counter) {
            const std::shared_ptr<IStream> stream = counter->stream.lock();
            if (!stream || !stream->isOpen()) {
                return true;
            }
            std::uint8_t report[8];
            putU64(report, counter->bytes.load());
            (void)stream->send(report);
            return false;
        });
    }
}

// ---------------------------------------------------------------------------------------------------
// Client
// ---------------------------------------------------------------------------------------------------

int runClient(int argc, char **argv) {
    if (argc < 4) {
        return 2;
    }
    const std::string address = argv[2];
    const std::optional<PeerId> server = PeerId::fromHex(argv[3]);
    if (!server) {
        std::fprintf(stderr, "the peer id must be 64 hexadecimal digits\n");
        return 2;
    }
    int seconds = 10;
    udp::UdpOptions options;
    options.identity = udp::generateUdpIdentity().value();
    for (int i = 4; i < argc; ++i) {
        const std::string_view arg = argv[i];
        const bool hasValue = i + 1 < argc;
        if (arg == "--latency" && hasValue) {
            options.networkSim.enabled = true;
            options.networkSim.latencyMs = std::atof(argv[++i]);
        } else if (arg == "--jitter" && hasValue) {
            options.networkSim.enabled = true;
            options.networkSim.jitterMs = std::atof(argv[++i]);
        } else if (arg == "--loss" && hasValue) {
            options.networkSim.enabled = true;
            options.networkSim.packetLossRatio = std::atof(argv[++i]);
        } else if (arg == "--bandwidth" && hasValue) {
            options.networkSim.enabled = true;
            options.networkSim.bandwidthLimitBps = std::strtoull(argv[++i], nullptr, 10);
        } else {
            seconds = std::max(1, std::atoi(argv[i]));
        }
    }
    const std::shared_ptr<udp::UdpBackend> backend = udp::createUdpBackend(options).value();

    std::mutex mutex;
    std::condition_variable changed;
    std::shared_ptr<IPeerSession> session;
    TransportError failure = TransportError::None;
    bool done = false;
    ConnectOptions connect;
    connect.peer = *server;
    connect.address = address;
    if (!backend->connect(connect, [&](Result<std::shared_ptr<IPeerSession>> result) {
            std::lock_guard lock(mutex);
            if (result) {
                session = std::move(result).value();
            } else {
                failure = result.error();
            }
            done = true;
            changed.notify_all();
        })) {
        std::fprintf(stderr, "invalid address\n");
        return 2;
    }
    {
        std::unique_lock lock(mutex);
        changed.wait(lock, [&] { return done; });
    }
    if (!session) {
        std::fprintf(stderr, "cannot connect: %.*s\n", static_cast<int>(toString(failure).size()),
                     toString(failure).data());
        return 1;
    }
    std::printf("connected to %s, %.*s path\n", address.c_str(),
                static_cast<int>(toString(session->metrics().mode).size()),
                toString(session->metrics().mode).data());

    const Clock::time_point origin = Clock::now();
    std::vector<double> pings;
    std::uint64_t delivered = 0;
    session->setDatagramHandler(kPing, [&](std::uint8_t, std::span<const std::uint8_t> payload) {
        if (payload.size() >= 8) {
            const auto sent = static_cast<double>(getU64(payload.data()));
            const double now = std::chrono::duration<double, std::micro>(Clock::now() - origin).count();
            std::lock_guard lock(mutex);
            pings.push_back((now - sent) / 1000.0);
        }
    });

    const std::shared_ptr<IStream> bulk = session->openStream(kBulk, StreamPriority::Background).value();
    std::vector<std::uint8_t> reports; // 8-byte totals, possibly split or merged by the stream
    StreamCallbacks callbacks;
    callbacks.onData = [&](std::span<const std::uint8_t> data) {
        std::lock_guard lock(mutex);
        reports.insert(reports.end(), data.begin(), data.end());
        const std::size_t whole = reports.size() / 8 * 8;
        if (whole > 0) {
            delivered = getU64(reports.data() + whole - 8); // the latest report
            reports.erase(reports.begin(), reports.begin() + static_cast<std::ptrdiff_t>(whole));
        }
    };
    callbacks.onWritable = [&] { changed.notify_all(); };
    bulk->setCallbacks(std::move(callbacks));

    std::atomic<bool> stop{false};
    std::thread writer([&] {
        const std::vector<std::uint8_t> chunk(16 * 1024, 0x42);
        while (!stop.load()) {
            if (!bulk->send(chunk)) {
                std::unique_lock lock(mutex);
                changed.wait_for(lock, 5ms);
            }
        }
    });
    std::thread pinger([&] {
        while (!stop.load()) {
            std::uint8_t payload[64] = {};
            putU64(payload,
                   static_cast<std::uint64_t>(
                       std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - origin).count()));
            (void)session->sendDatagram(kPing, payload);
            std::this_thread::sleep_for(20ms);
        }
    });

    std::printf("  s   goodput Mbit/s   ping p50/p95 ms   rtt ms  jitter ms  loss %%  estimate Mbit/s\n");
    std::uint64_t previous = 0;
    std::vector<double> allPings;
    for (int second = 1; second <= seconds && session->isConnected(); ++second) {
        std::this_thread::sleep_for(1s);
        std::uint64_t now = 0;
        std::vector<double> window;
        {
            std::lock_guard lock(mutex);
            now = delivered;
            window.swap(pings);
        }
        allPings.insert(allPings.end(), window.begin(), window.end());
        const LinkMetrics metrics = session->metrics();
        std::printf("%3d   %14.2f   %7.1f / %-7.1f  %6.1f  %9.1f  %6.2f  %15.2f\n", second,
                    static_cast<double>(now - previous) * 8.0 / 1e6, percentile(window, 0.5),
                    percentile(window, 0.95), metrics.rttMs, metrics.jitterMs,
                    100.0 * metrics.packetLossRatio,
                    static_cast<double>(metrics.estimatedBandwidthBps) / 1e6);
        std::fflush(stdout);
        previous = now;
    }
    stop.store(true);
    changed.notify_all();
    writer.join();
    pinger.join();
    std::printf("total: %.2f MB delivered in %d s, ping p50 %.1f ms, p95 %.1f ms, p99 %.1f ms\n",
                static_cast<double>(previous) / 1e6, seconds, percentile(allPings, 0.5),
                percentile(allPings, 0.95), percentile(allPings, 0.99));
    backend->shutdown();
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    const std::string_view mode = argc > 1 ? argv[1] : "";
    if (mode == "server") {
        return runServer(argc > 2 ? argv[2] : "0.0.0.0:7777");
    }
    if (mode == "client") {
        const int result = runClient(argc, argv);
        if (result != 2) {
            return result;
        }
    }
    std::fprintf(stderr,
                 "usage: %s server [address]\n"
                 "       %s client <server-address> <server-peer-id> [seconds] [--latency ms]\n"
                 "                 [--jitter ms] [--loss ratio] [--bandwidth bit/s]\n",
                 argv[0], argv[0]);
    return 2;
}
