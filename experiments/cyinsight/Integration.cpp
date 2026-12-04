// Application-owned CyInsight session spanning the application and CyTransport libraries.
#include <CyInsightLib/Macros.hpp>
#if CYINSIGHTLIB_ENABLED
#    include <CyInsightLib/Trace.hpp>
#endif
#include <CyTransport/Bytes.hpp>
#include <CyTransport/Channels/MessageHub.hpp>
#include <CyTransport/Loopback/LoopbackBackend.hpp>
#include <CyTransport/Udp/UdpBackend.hpp>
#if defined(CYT_INSIGHT_TLS)
#    include <CyTransport/Tls/TlsBackend.hpp>
#endif

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <future>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>

using namespace cytransport;
using namespace std::chrono_literals;
static_assert(CYINSIGHTLIB_ENABLED == CYT_INSIGHT_EXPECT_ENABLED);

namespace {

constexpr unsigned kFramesPerBackend = 24;
CYI_COUNTER_DEFINE(receivedMessages, "App/ReceivedMessages", "messages");

void require(bool ok, const std::string &message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}

template <class T>
T take(Result<T> result) {
    require(static_cast<bool>(result), std::string(toString(result.error())));
    return std::move(result).value();
}

struct Pair {
    std::shared_ptr<ITransportBackend> client, server;
    std::string address;
    Pair(std::shared_ptr<ITransportBackend> a, std::shared_ptr<ITransportBackend> b, std::string where)
        : client(std::move(a)), server(std::move(b)), address(std::move(where)) {}
    Pair(const Pair &) = delete;
    Pair &operator=(const Pair &) = delete;
    ~Pair() {
        client->shutdown();
        server->shutdown(); // Join all producers before callback state or the session is destroyed.
    }
};

Pair makePair(unsigned kind) {
    if (kind == 0) {
        auto hub = loopback::createLoopbackHub();
        auto a = loopback::createLoopbackBackend(hub, loopback::makeLoopbackPeerId("insight-client"));
        auto b = loopback::createLoopbackBackend(hub, loopback::makeLoopbackPeerId("insight-server"));
        require(static_cast<bool>(b->listen()), "Loopback listen failed");
        return Pair{std::move(a), std::move(b), ""};
    }
    if (kind == 1) {
        udp::UdpOptions options;
        options.identity = take(udp::generateUdpIdentity());
        auto a = take(udp::createUdpBackend(options));
        options.identity = take(udp::generateUdpIdentity());
        auto b = take(udp::createUdpBackend(options));
        require(static_cast<bool>(b->listen("127.0.0.1:0")), "UDP listen failed");
        const auto address = b->listeningAddress();
        return Pair{std::move(a), std::move(b), address};
    }
#if defined(CYT_INSIGHT_TLS)
    tls::TlsOptions options;
    options.identity = take(tls::generateTlsIdentity("insight-client"));
    auto a = take(tls::createTlsBackend(options));
    options.identity = take(tls::generateTlsIdentity("insight-server"));
    auto b = take(tls::createTlsBackend(options));
    require(static_cast<bool>(b->listen("127.0.0.1:0")), "TLS listen failed");
    const auto address = b->listeningAddress();
    return Pair{std::move(a), std::move(b), address};
#else
    throw std::runtime_error("TLS was not built");
#endif
}

struct Inbox {
    std::mutex mutex;
    std::condition_variable changed;
    std::string expected;
    unsigned mask = 0;
    bool valid = true;
    void receive(std::uint8_t channel, std::span<const std::uint8_t> payload) {
        CYI_SCOPE("App/Receive");
        CYI_COUNTER_ADD(receivedMessages, 1);
        {
            std::lock_guard lock(mutex);
            const unsigned bit = channel < 5 ? (1U << channel) : 0;
            valid = valid && channel >= 1 && channel <= 4 && (mask & bit) == 0 &&
                    asStringView(payload) == expected;
            mask |= bit;
        }
        changed.notify_one();
    }
};

unsigned runWorkload() {
    CYI_THREAD_NAME("Application");
    unsigned frameId = 0;
    unsigned backendCount = 2;
#if defined(CYT_INSIGHT_TLS)
    backendCount = 3;
#endif
    for (unsigned kind = 0; kind < backendCount; ++kind) {
        // State is declared before the backends, so their shutdown joins callbacks first.
        Inbox inbox;
        std::promise<Result<std::shared_ptr<IPeerSession>>> connected;
        Pair peers = makePair(kind);
        channels::MessageHubOptions options;
        options.channels = {{1, channels::Delivery::Unreliable},
                            {2, channels::Delivery::UnreliableSequenced},
                            {3, channels::Delivery::ReliableOrdered},
                            {4, channels::Delivery::ReliableUnordered}};
        auto receiver = take(channels::MessageHub::create(
            peers.server, options,
            [&](const auto &, std::uint8_t channel, auto payload) { inbox.receive(channel, payload); }));
        auto sender =
            take(channels::MessageHub::create(peers.client, options, [](const auto &, auto, auto) {}));
        auto future = connected.get_future();
        ConnectOptions connect;
        connect.peer = peers.server->localPeerId();
        connect.address = peers.address;
        require(static_cast<bool>(peers.client->connect(
                    connect, [&](auto result) { connected.set_value(std::move(result)); })),
                "Connect did not start");
        require(future.wait_for(8s) == std::future_status::ready, "Connect timed out");
        auto session = take(future.get());
        for (unsigned frame = 0; frame < kFramesPerBackend; ++frame, ++frameId) {
            CYI_FRAME_BEGIN(frameId);
            {
                CYI_SCOPE("App/Exchange");
                const std::string payload = "frame-" + std::to_string(frameId) + std::string(256, 'x');
                {
                    std::lock_guard lock(inbox.mutex);
                    inbox.expected = payload;
                    inbox.mask = 0;
                }
                for (std::uint8_t channel = 1; channel <= 4; ++channel) {
                    require(static_cast<bool>(sender->send(session, channel, asBytes(payload))),
                            "Send failed");
                }
                std::unique_lock lock(inbox.mutex);
                require(inbox.changed.wait_for(lock, 8s, [&] { return inbox.mask == 0x1e; }),
                        "Messages timed out on " + std::string(peers.client->name()));
                require(inbox.valid, "Corrupted or duplicate message");
            }
            CYI_FRAME_END();
        }
        sender->close();
        receiver->close();
        std::printf("Workload OK: %.*s, %u frames, all four delivery modes\n",
                    static_cast<int>(peers.client->name().size()), peers.client->name().data(),
                    kFramesPerBackend);
    }
    CYI_LOG(Info, "App/Integration", "Transport workload completed");
    return frameId;
}

#if CYINSIGHTLIB_ENABLED
struct Capture : cyi::TraceVisitor {
    std::map<std::uint64_t, std::string> sites;
    std::set<std::string> scopes;
    std::set<std::uint32_t> threads;
    std::uint64_t events = 0, frames = 0, messages = 0;
    bool valid = true, logged = false, callbackWithFrame = false;
    void Site(const cyi::SiteInfo &site) override { sites[site.id] = site.name; }
    void Event(const cyi::TraceEvent &event) override {
        ++events;
        threads.insert(event.thread);
        const auto &name = sites[event.site];
        if (event.kind == cyi::Kind::Scope) {
            scopes.insert(name);
            valid = valid && event.end_ns >= event.timestamp_ns;
            callbackWithFrame = callbackWithFrame || (name == "App/Receive" && event.frame != cyi::NoFrame);
        }
        if (event.kind == cyi::Kind::FrameEnd) {
            ++frames;
        }
        if (event.kind == cyi::Kind::CounterAdd && name == "App/ReceivedMessages") {
            messages += static_cast<std::uint64_t>(event.value.AsSigned());
        }
        logged = logged || (event.kind == cyi::Kind::Log && event.text == "Transport workload completed");
    }
};

void checkScopes(const std::set<std::string> &scopes) {
    for (const auto *name :
         {"App/Exchange", "App/Receive", "Dispatch/Callback", "Loopback/Connect", "Loopback/StreamSend",
          "UDP/Connect", "UDP/DispatchPacket", "UDP/StreamSend", "Channels/Send", "Channels/Deliver"}) {
        require(scopes.count(name) != 0, std::string("Missing shared-runtime scope: ") + name);
    }
#    if defined(CYT_INSIGHT_TLS)
    require(scopes.count("TLS/Handshake") && scopes.count("TLS/StreamSend"), "Missing TLS scopes");
#    endif
}

template <class Diagnostics>
void validateScopeDiagnostics(const Diagnostics &diagnostics) {
    // The local update adds scope/track misuse diagnostics. Keep the published runtime usable too.
    if constexpr (requires { diagnostics.scope_errors; }) {
        require(diagnostics.scope_errors == 0, "CyInsight reported scope or track misuse");
    }
}

void validateLive(const cyi::Snapshot &snapshot, unsigned frames) {
    validateScopeDiagnostics(snapshot);
    require(snapshot.error.empty(), "Collector: " + snapshot.error);
    require(snapshot.events > 0 && snapshot.dropped == 0 && snapshot.oversized == 0 &&
                snapshot.live_dropped == 0 && snapshot.history_misses == 0 && snapshot.pending_metrics == 0,
            "Incomplete live collection");
    std::set<std::string> scopes;
    for (const auto &scope : snapshot.latest_scopes) {
        scopes.insert(scope.name);
    }
    checkScopes(scopes);
    require(snapshot.frames.size() == frames, "Missing live frames");
    for (const auto &frame : snapshot.frames) {
        require(frame.complete && frame.end_ns >= frame.begin_ns, "Incomplete live frame");
    }
    bool counter = false;
    for (const auto &value : snapshot.values) {
        counter = counter || (value.name == "App/ReceivedMessages" && value.value.AsSigned() == frames * 4);
    }
    require(counter, "Live counter differs from the delivered message count");
}

void validateFile(const std::string &path, unsigned frames) {
    Capture capture;
    cyi::TraceSummary summary;
    std::string error;
    const bool read = cyi::ReadTrace(path, capture, summary, error, false);
    require(read, "ReadTrace: " + error);
    validateScopeDiagnostics(summary);
    require(summary.complete && summary.warning.empty() && summary.dropped == 0 && summary.oversized == 0,
            "Incomplete trace file");
    require(capture.valid && capture.logged && capture.callbackWithFrame && capture.threads.size() >= 3,
            "Missing or invalid callback, thread, log or duration records");
    require(capture.events == summary.events && capture.frames == frames && capture.messages == frames * 4,
            "File event totals differ from the workload");
    checkScopes(capture.scopes);
    std::printf("Trace OK: %llu events, %zu threads, %llu messages, no lost events\n",
                static_cast<unsigned long long>(capture.events), capture.threads.size(),
                static_cast<unsigned long long>(capture.messages));
}

void validateOverflow(const std::string &path) {
    cyi::Session session;
    cyi::Config config;
    config.file = path;
    config.background_thread = false;
    config.events_per_thread = 2;
    std::string error;
    const bool started = session.Start(config, error);
    require(started, "Overflow session: " + error);
    for (unsigned i = 0; i < 20000; ++i) {
        CYI_EVENT("App/Saturation");
    }
    session.Stop();
    const auto snapshot = session.Read();
    Capture capture;
    cyi::TraceSummary summary;
    const bool read = cyi::ReadTrace(path, capture, summary, error, false);
    require(read, "Overflow ReadTrace: " + error);
    validateScopeDiagnostics(summary);
    require(summary.complete && summary.dropped > 0 && summary.dropped == snapshot.dropped &&
                summary.events == capture.events && snapshot.error.empty(),
            "Saturation was not reported consistently in the snapshot and file");
    std::printf("Saturation OK: %llu dropped events reported, complete readable file\n",
                static_cast<unsigned long long>(summary.dropped));
}

void runCapture(cyi::Session &session, const std::string &path, const std::string &mode) {
    cyi::Config config;
    config.file = path;
    config.max_threads = 64;
    config.events_per_thread = 8192;
    config.history_frames = 256;
    config.background_thread = CYT_INSIGHT_BACKGROUND != 0 && mode != "--manual";
    std::string error;
    const bool tracing = session.Start(config, error);
    if (!tracing) {
        std::fprintf(stderr, "Tracing unavailable: %s\n", error.c_str());
    }
    const unsigned frames = runWorkload(); // Work still runs if Session::Start failed.
    if (tracing) {
        session.Pump();
        validateLive(session.Read(), frames);
    }
    session.Stop();
    require(tracing != (mode == "--expect-start-failure"), "Unexpected Session::Start result");
    if (tracing) {
        validateLive(session.Read(), frames);
        if (!path.empty()) {
            validateFile(path, frames);
        }
    }
}
#endif

} // namespace

int main(int argc, char **argv) {
    const std::string path = argc > 1 ? argv[1] : "integration.cytrace";
    const std::string mode = argc > 2 ? argv[2] : "";
    try {
#if CYINSIGHTLIB_ENABLED
        if (mode == "--overflow") {
            validateOverflow(path);
            return 0;
        }
        cyi::Session session; // Outlives every backend and its workers, including on failure.
        const unsigned runs = mode == "--restart" ? 2 : 1;
        for (unsigned run = 0; run < runs; ++run) {
            runCapture(session, run == 0 ? path : path + ".restart.cytrace", mode);
        }
#else
        // Disabled macros must discard their arguments, even if they refer to unavailable names.
        int sideEffects = 0;
        CYI_COUNTER_ADD(unavailableCounter, ++sideEffects);
        require(sideEffects == 0, "Disabled macro evaluated its argument");
        require(!std::filesystem::exists(path), "OFF run needs a fresh output path");
        (void)runWorkload();
        require(mode.empty() && !std::filesystem::exists(path),
                "OFF run wrote a trace or received an ON mode");
        std::puts("Trace OFF: same workload, no capture and no argument evaluation");
#endif
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "Integration failed: %s\n", error.what());
        return 1;
    }
}
