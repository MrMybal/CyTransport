#pragma once

/// @file LoopbackBackend.hpp
/// CyTransport::Loopback: an in-memory ITransportBackend for unit tests and local wiring.
///
/// Backends created on the same LoopbackHub reach each other by PeerId, without sockets, TLS or any
/// external dependency. The loopback implements the full contract: multiplexed streams with
/// bounded buffers and backpressure, unreliable datagrams with a bounded queue, link metrics and
/// priority-ordered delivery. Code that behaves correctly on it relies only on what the contract
/// guarantees.
///
/// Each backend owns one dispatch thread, on which all of its callbacks run.

#include <CyTransport/ITransportBackend.hpp>
#include <CyTransport/Loopback/Export.hpp>
#include <CyTransport/Types.hpp>

#include <cstddef>
#include <memory>
#include <string_view>

namespace cytransport::loopback {

/// Tunables of one loopback backend. The defaults suit most tests; shrink the buffers to exercise
/// backpressure and datagram loss quickly.
struct LoopbackOptions {
    /// Receive buffer of each stream, in bytes. A peer's IStream::send() is accepted while fewer
    /// bytes than this are waiting to be read, and returns BufferFull otherwise.
    std::size_t streamReceiveWindow = 64 * 1024;

    /// Value reported by IPeerSession::maxDatagramSize(). 0 simulates a stack without datagram
    /// support: sendDatagram() then returns NotSupported.
    std::size_t maxDatagramSize = 1200;

    /// Number of received datagrams a session queues before dropping new ones. Drops are silent for
    /// the sender, as on a real network, and are reported by its LinkMetrics::packetLossRatio.
    std::size_t datagramQueueCapacity = 256;
};

/// The in-memory "network" that loopback backends are attached to. Opaque: create one with
/// createLoopbackHub() and share it between the backends that must reach each other. Separate hubs
/// are fully isolated, which keeps concurrent tests independent.
class LoopbackHub;

/// Creates an empty hub.
[[nodiscard]] CYTRANSPORT_LOOPBACK_API std::shared_ptr<LoopbackHub> createLoopbackHub();

/// Creates a backend attached to `hub` under the identity `localId`.
///
/// A backend becomes reachable by ITransportBackend::connect() once it has called listen(); the
/// address arguments of listen() and connect() are ignored, peers are found by id. One identity can
/// listen at most once per hub.
///
/// @param hub     The hub to attach to. A null pointer attaches the backend to a private hub.
/// @param localId Identity of the backend. Must not be the null id.
[[nodiscard]] CYTRANSPORT_LOOPBACK_API std::shared_ptr<ITransportBackend>
createLoopbackBackend(std::shared_ptr<LoopbackHub> hub, const PeerId &localId,
                      const LoopbackOptions &options = {});

/// Derives a stable, non-null PeerId from a label such as "alice". For tests and examples only: the
/// result is not a cryptographic identity.
[[nodiscard]] CYTRANSPORT_LOOPBACK_API PeerId makeLoopbackPeerId(std::string_view label) noexcept;

} // namespace cytransport::loopback
