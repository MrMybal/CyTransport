// Tests of CyTransport::Channels: the four delivery modes, on Loopback (with and without simulated
// network conditions) and on UDP.
//
// As in the backend tests, the state handlers touch is declared before the backends, which are shut
// down first.

#include "Probes.hpp"
#include "TestSupport.hpp"

#include <CyTransport/Channels/MessageHub.hpp>
#include <CyTransport/CyTransport.hpp>
#include <CyTransport/Loopback/LoopbackBackend.hpp>
#if defined(CYT_HAS_UDP)
#    include <CyTransport/Udp/UdpBackend.hpp>
#endif

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace cytransport;
using namespace cytransport::channels;
using namespace std::chrono_literals;
using cytest::connectAndWait;
using cytest::Monitor;

namespace {

constexpr std::uint8_t kState = 1;   // UnreliableSequenced
constexpr std::uint8_t kEffects = 2; // Unreliable
constexpr std::uint8_t kEvents = 3;  // ReliableOrdered
constexpr std::uint8_t kAssets = 4;  // ReliableUnordered

std::vector<ChannelConfig> gameChannels() {
    return {
        {kState, Delivery::UnreliableSequenced, StreamPriority::Realtime},
        {kEffects, Delivery::Unreliable, StreamPriority::Realtime},
        {kEvents, Delivery::ReliableOrdered, StreamPriority::High},
        {kAssets, Delivery::ReliableUnordered, StreamPriority::Background},
    };
}

/// What a hub received, per channel, in arrival order.
struct Inbox {
    Monitor monitor;
    std::map<std::uint8_t, std::vector<std::vector<std::uint8_t>>> messages;
    int writable = 0;

    MessageHandler handler() {
        return [this](const std::shared_ptr<IPeerSession> &, std::uint8_t channel,
                      std::span<const std::uint8_t> m) {
            monitor.update([&] { messages[channel].emplace_back(m.begin(), m.end()); });
        };
    }
    WritableHandler writableHandler() {
        return [this](const std::shared_ptr<IPeerSession> &, std::uint8_t) {
            monitor.update([&] { ++writable; });
        };
    }
    std::size_t count(std::uint8_t channel) {
        return monitor.read([&] { return messages[channel].size(); });
    }
    std::vector<std::vector<std::uint8_t>> of(std::uint8_t channel) {
        return monitor.read([&] { return messages[channel]; });
    }
};

std::vector<std::uint8_t> message(std::uint32_t number, std::size_t size = 16) {
    std::vector<std::uint8_t> bytes(std::max<std::size_t>(size, 4), static_cast<std::uint8_t>(number * 7));
    std::memcpy(bytes.data(), &number, sizeof(number));
    return bytes;
}

std::uint32_t numberOf(const std::vector<std::uint8_t> &bytes) {
    std::uint32_t number = 0;
    std::memcpy(&number, bytes.data(), sizeof(number));
    return number;
}

/// Two loopback backends, each with a hub; alice is connected to bob.
struct LoopbackHubs {
    std::shared_ptr<loopback::LoopbackHub> network = loopback::createLoopbackHub();
    std::shared_ptr<ITransportBackend> alice;
    std::shared_ptr<ITransportBackend> bob;
    std::shared_ptr<MessageHub> aliceHub;
    std::shared_ptr<MessageHub> bobHub;
    std::shared_ptr<IPeerSession> session; // alice's side

    LoopbackHubs(Inbox &aliceInbox, Inbox &bobInbox, const loopback::LoopbackOptions &aliceOptions = {},
                 const loopback::LoopbackOptions &bobOptions = {}, MessageHubOptions bobHubOptions = {}) {
        alice = loopback::createLoopbackBackend(network, loopback::makeLoopbackPeerId("alice"), aliceOptions);
        bob = loopback::createLoopbackBackend(network, loopback::makeLoopbackPeerId("bob"), bobOptions);
        MessageHubOptions hubOptions;
        hubOptions.channels = gameChannels();
        if (bobHubOptions.channels.empty()) {
            bobHubOptions.channels = gameChannels();
        }
        aliceHub =
            MessageHub::create(alice, hubOptions, aliceInbox.handler(), aliceInbox.writableHandler()).value();
        bobHub =
            MessageHub::create(bob, bobHubOptions, bobInbox.handler(), bobInbox.writableHandler()).value();
        CYT_REQUIRE(bob->listen());
        session = connectAndWait(*alice, bob->localPeerId()).value();
    }

    ~LoopbackHubs() {
        alice->shutdown();
        bob->shutdown();
    }

    std::shared_ptr<IPeerSession> bobSide() { return bob->findSession(alice->localPeerId()); }
};

} // namespace

CYT_TEST(the_four_delivery_modes_work_both_ways) {
    Inbox aliceInbox;
    Inbox bobInbox;
    LoopbackHubs hubs(aliceInbox, bobInbox);
    for (std::uint32_t i = 0; i < 20; ++i) {
        CYT_CHECK(hubs.aliceHub->send(hubs.session, kState, message(i)));
        CYT_CHECK(hubs.aliceHub->send(hubs.session, kEffects, message(i)));
        CYT_CHECK(hubs.aliceHub->send(hubs.session, kEvents, message(i, 1000)));
        CYT_CHECK(hubs.aliceHub->send(hubs.session, kAssets, message(i, 3000)));
    }
    CYT_REQUIRE(bobInbox.monitor.waitFor([&] {
        return bobInbox.messages[kState].size() == 20 && bobInbox.messages[kEffects].size() == 20 &&
               bobInbox.messages[kEvents].size() == 20 && bobInbox.messages[kAssets].size() == 20;
    }));
    const auto events = bobInbox.of(kEvents);
    for (std::uint32_t i = 0; i < 20; ++i) {
        CYT_CHECK(events[i] == message(i, 1000)); // in order, intact
    }
    std::set<std::uint32_t> assets;
    for (const auto &asset : bobInbox.of(kAssets)) {
        CYT_CHECK(asset.size() == 3000);
        assets.insert(numberOf(asset));
    }
    CYT_CHECK(assets.size() == 20);

    // And back, on the session bob got.
    const std::shared_ptr<IPeerSession> bobSide = hubs.bobSide();
    CYT_REQUIRE(bobSide != nullptr);
    CYT_CHECK(hubs.bobHub->send(bobSide, kEvents, message(7)));
    CYT_REQUIRE(aliceInbox.monitor.waitFor([&] { return aliceInbox.messages[kEvents].size() == 1; }));
    CYT_CHECK(aliceInbox.of(kEvents)[0] == message(7));

    CYT_CHECK(hubs.aliceHub->maxMessageSize(hubs.session, kState) == 1198);
    CYT_CHECK(hubs.aliceHub->maxMessageSize(hubs.session, kEffects) == 1200);
    CYT_CHECK(hubs.aliceHub->maxMessageSize(hubs.session, kEvents) == 16 * 1024 * 1024);
    CYT_CHECK(hubs.aliceHub->maxMessageSize(hubs.session, 99) == 0);
}

CYT_TEST(sequenced_messages_never_go_back_in_time) {
    Inbox aliceInbox;
    Inbox bobInbox;
    loopback::LoopbackOptions aliceOptions;
    aliceOptions.networkSim.enabled = true;
    aliceOptions.networkSim.latencyMs = 5;
    aliceOptions.networkSim.reorderRatio = 0.4;
    aliceOptions.networkSim.duplicateRatio = 0.3;
    LoopbackHubs hubs(aliceInbox, bobInbox, aliceOptions);
    for (std::uint32_t i = 0; i < 200; ++i) {
        CYT_CHECK(hubs.aliceHub->send(hubs.session, kState, message(i)));
        CYT_CHECK(hubs.aliceHub->send(hubs.session, kEffects, message(i)));
    }
    std::this_thread::sleep_for(300ms);
    const auto states = bobInbox.of(kState);
    CYT_CHECK(!states.empty());
    for (std::size_t i = 1; i < states.size(); ++i) {
        CYT_CHECK(numberOf(states[i]) > numberOf(states[i - 1])); // stale and duplicated ones dropped
    }
    CYT_CHECK(states.size() < 200);
    // The plain unreliable channel lets the network show through: duplicates and reordering.
    const auto effects = bobInbox.of(kEffects);
    CYT_CHECK(effects.size() > 200);
}

CYT_TEST(reliable_channels_survive_a_lossy_network) {
    Inbox aliceInbox;
    Inbox bobInbox;
    loopback::LoopbackOptions aliceOptions;
    aliceOptions.networkSim.enabled = true;
    aliceOptions.networkSim.latencyMs = 10;
    aliceOptions.networkSim.jitterMs = 5;
    aliceOptions.networkSim.packetLossRatio = 0.2;
    LoopbackHubs hubs(aliceInbox, bobInbox, aliceOptions);
    for (std::uint32_t i = 0; i < 300; ++i) {
        Status sent = hubs.aliceHub->send(hubs.session, kEvents, message(i, 100 + i % 500));
        while (sent.error() == TransportError::BufferFull) {
            std::this_thread::sleep_for(1ms);
            sent = hubs.aliceHub->send(hubs.session, kEvents, message(i, 100 + i % 500));
        }
        CYT_CHECK(sent);
        CYT_CHECK(hubs.aliceHub->send(hubs.session, kAssets, message(i, 64)));
    }
    CYT_REQUIRE(bobInbox.monitor.waitFor(
        [&] { return bobInbox.messages[kEvents].size() == 300 && bobInbox.messages[kAssets].size() == 300; },
        30s));
    const auto events = bobInbox.of(kEvents);
    for (std::uint32_t i = 0; i < 300; ++i) {
        CYT_CHECK(events[i] == message(i, 100 + i % 500));
    }
}

CYT_TEST(an_ordered_channel_pushes_back_then_signals_writable) {
    struct Gate {
        Monitor monitor;
        bool open = false;
        bool entered = false;
        int delivered = 0;
    } gate;
    Inbox aliceInbox;
    std::shared_ptr<loopback::LoopbackHub> network = loopback::createLoopbackHub();
    loopback::LoopbackOptions bobOptions;
    bobOptions.streamReceiveWindow = 4096;
    const auto alice = loopback::createLoopbackBackend(network, loopback::makeLoopbackPeerId("alice"));
    const auto bob =
        loopback::createLoopbackBackend(network, loopback::makeLoopbackPeerId("bob"), bobOptions);
    MessageHubOptions options;
    options.channels = gameChannels();
    const auto aliceHub =
        MessageHub::create(alice, options, aliceInbox.handler(), aliceInbox.writableHandler()).value();
    // Bob's handler holds his dispatch thread on the first message: his stream fills up.
    const auto bobHub = MessageHub::create(bob, options,
                                           [&](const std::shared_ptr<IPeerSession> &, std::uint8_t,
                                               std::span<const std::uint8_t>) {
                                               bool first = false;
                                               gate.monitor.update([&] {
                                                   first = gate.delivered++ == 0;
                                                   gate.entered = true;
                                               });
                                               if (first) {
                                                   CYT_CHECK(gate.monitor.waitFor([&] { return gate.open; }));
                                               }
                                           })
                            .value();
    CYT_REQUIRE(bob->listen());
    const auto session = connectAndWait(*alice, bob->localPeerId()).value();
    CYT_REQUIRE(aliceHub->send(session, kEvents, message(0)));
    CYT_REQUIRE(gate.monitor.waitFor([&] { return gate.entered; }));

    int accepted = 1;
    Status status;
    while ((status = aliceHub->send(session, kEvents, message(1, 1000)))) {
        ++accepted;
        CYT_REQUIRE(accepted < 100);
    }
    CYT_CHECK(status.error() == TransportError::BufferFull);
    gate.monitor.update([&] { gate.open = true; });
    CYT_REQUIRE(aliceInbox.monitor.waitFor([&] { return aliceInbox.writable >= 1; }));
    CYT_CHECK(aliceHub->send(session, kEvents, message(2)));
    CYT_REQUIRE(gate.monitor.waitFor([&] { return gate.delivered == accepted + 1; }));
    alice->shutdown();
    bob->shutdown();
}

CYT_TEST(limits_and_configuration_errors_are_reported) {
    Inbox aliceInbox;
    Inbox bobInbox;
    MessageHubOptions bobHubOptions;
    bobHubOptions.channels = gameChannels();
    bobHubOptions.maxMessageSize = 100; // bob refuses larger reliable messages
    LoopbackHubs hubs(aliceInbox, bobInbox, {}, {}, bobHubOptions);

    CYT_CHECK(hubs.aliceHub->send(hubs.session, 99, message(0)).error() == TransportError::InvalidArgument);
    CYT_CHECK(hubs.aliceHub->send(nullptr, kEvents, message(0)).error() == TransportError::InvalidArgument);
    CYT_CHECK(hubs.aliceHub->send(hubs.session, kState, std::vector<std::uint8_t>(1199)).error() ==
              TransportError::MessageTooLarge);

    // A peer that breaks the receiver's limit loses its stream; the channel recovers on a new one.
    CYT_CHECK(hubs.aliceHub->send(hubs.session, kEvents, message(1, 500)));
    std::this_thread::sleep_for(100ms);
    CYT_CHECK(bobInbox.count(kEvents) == 0);
    CYT_CHECK(hubs.aliceHub->send(hubs.session, kEvents, message(2, 50))); // on a new stream
    CYT_REQUIRE(bobInbox.monitor.waitFor([&] { return bobInbox.messages[kEvents].size() == 1; }));
    CYT_CHECK(bobInbox.of(kEvents)[0] == message(2, 50));

    // Repeated channel numbers, an empty handler, a protocol id taken twice.
    MessageHubOptions twice;
    twice.channels = {{5, Delivery::Unreliable, StreamPriority::Normal},
                      {5, Delivery::ReliableOrdered, StreamPriority::Normal}};
    CYT_CHECK(MessageHub::create(hubs.alice, twice, aliceInbox.handler()).error() ==
              TransportError::InvalidArgument);
    MessageHubOptions same;
    same.channels = gameChannels();
    CYT_CHECK(MessageHub::create(hubs.alice, same, nullptr).error() == TransportError::InvalidArgument);
    CYT_CHECK(MessageHub::create(hubs.alice, same, aliceInbox.handler()).error() ==
              TransportError::AlreadyExists);
    hubs.aliceHub->close();
    hubs.aliceHub->close(); // idempotent
    CYT_CHECK(MessageHub::create(hubs.alice, same, aliceInbox.handler()));
}

#if defined(CYT_HAS_UDP)
CYT_TEST(the_four_modes_over_udp_with_loss) {
    Inbox aliceInbox;
    Inbox bobInbox;
    udp::UdpOptions aliceOptions;
    aliceOptions.identity = udp::generateUdpIdentity().value();
    aliceOptions.maxDatagramSize = 8000; // large snapshots, fragmented
    aliceOptions.networkSim.enabled = true;
    aliceOptions.networkSim.latencyMs = 10;
    aliceOptions.networkSim.packetLossRatio = 0.05;
    udp::UdpOptions bobOptions;
    bobOptions.identity = udp::generateUdpIdentity().value();
    bobOptions.maxDatagramSize = 8000;
    const auto alice = udp::createUdpBackend(aliceOptions).value();
    const auto bob = udp::createUdpBackend(bobOptions).value();
    MessageHubOptions options;
    options.channels = gameChannels();
    const auto aliceHub = MessageHub::create(alice, options, aliceInbox.handler()).value();
    const auto bobHub = MessageHub::create(bob, options, bobInbox.handler()).value();
    CYT_REQUIRE(bob->listen("127.0.0.1:0"));
    ConnectOptions toBob;
    toBob.peer = bob->localPeerId();
    toBob.address = bob->listeningAddress();
    const auto session = connectAndWait(*alice, toBob).value();
    CYT_CHECK(aliceHub->maxMessageSize(session, kState) == 7998);

    for (std::uint32_t i = 0; i < 100; ++i) {
        CYT_CHECK(aliceHub->send(session, kState, message(i, 5000)));
        CYT_CHECK(aliceHub->send(session, kEvents, message(i, 200)));
        CYT_CHECK(aliceHub->send(session, kAssets, message(i, 2000)));
        std::this_thread::sleep_for(1ms);
    }
    CYT_REQUIRE(bobInbox.monitor.waitFor(
        [&] { return bobInbox.messages[kEvents].size() == 100 && bobInbox.messages[kAssets].size() == 100; },
        30s));
    const auto events = bobInbox.of(kEvents);
    for (std::uint32_t i = 0; i < 100; ++i) {
        CYT_CHECK(events[i] == message(i, 200));
    }
    const auto states = bobInbox.of(kState);
    CYT_CHECK(!states.empty());
    for (std::size_t i = 1; i < states.size(); ++i) {
        CYT_CHECK(numberOf(states[i]) > numberOf(states[i - 1]));
        CYT_CHECK(states[i].size() == 5000);
    }
    alice->shutdown();
    bob->shutdown();
}
#endif
