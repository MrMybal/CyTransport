#pragma once

/// @file NetworkSim.hpp
/// Network condition simulation for tests: added latency, jitter, loss, duplication, reordering
/// and a bandwidth cap, applied by a backend to the traffic it sends.
///
/// Backends that support it (CyTransport::Loopback, CyTransport::Udp) take a NetworkSimConfig at
/// creation and accept a new one at run time. A disabled simulator costs one relaxed atomic load
/// per packet.

#include <cstdint>

namespace cytransport {

/// Conditions a backend imposes on its outgoing traffic.
///
/// Every field applies to the packets the configured backend *sends*. To simulate a symmetric path,
/// configure both peers: two backends with `latencyMs = 60` see a round-trip time of about 120 ms.
///
/// Unreliable traffic (datagrams, and every packet of a network backend) is subject to all the
/// parameters. On CyTransport::Loopback, whose streams have no packets, a stream write is delayed
/// by the latency, the jitter and the bandwidth cap, and each simulated loss adds a retransmission
/// delay; stream bytes are never lost, duplicated or reordered, as on a real reliable transport.
///
/// The decisions are drawn from a pseudo-random generator seeded with `seed` each time the
/// configuration is applied, so a test that sends the same packets in the same order sees the same
/// losses.
struct NetworkSimConfig {
    /// Master switch. Nothing is simulated while it is false, whatever the other fields hold.
    bool enabled{false};

    /// One-way delay added to every packet, in milliseconds.
    double latencyMs{0.0};

    /// Random variation of the delay, in milliseconds: each packet gets latencyMs plus a value drawn
    /// uniformly from [-jitterMs, +jitterMs], never less than zero. Jitter alone keeps packets in
    /// order: a packet is never delivered before the one sent before it. Use reorderRatio to
    /// reorder.
    double jitterMs{0.0};

    /// Probability, in [0, 1], that a packet is dropped.
    double packetLossRatio{0.0};

    /// Probability, in [0, 1], that a packet is delivered twice.
    double duplicateRatio{0.0};

    /// Probability, in [0, 1], that a packet is held back by an extra 5 to 20 ms plus up to twice
    /// the jitter, so that packets sent after it overtake it.
    double reorderRatio{0.0};

    /// Capacity of the simulated bottleneck, in bits per second; 0 means unlimited. Packets queue
    /// behind it in order; a packet that would wait more than one second is dropped, as by a
    /// router whose buffer is full.
    std::uint64_t bandwidthLimitBps{0};

    /// Seed of the pseudo-random generator.
    std::uint64_t seed{0x6379'7472'616e'7370ULL};

    /// True when the configuration changes anything.
    [[nodiscard]] constexpr bool isActive() const noexcept {
        return enabled && (latencyMs > 0.0 || jitterMs > 0.0 || packetLossRatio > 0.0 ||
                           duplicateRatio > 0.0 || reorderRatio > 0.0 || bandwidthLimitBps > 0);
    }
};

} // namespace cytransport
