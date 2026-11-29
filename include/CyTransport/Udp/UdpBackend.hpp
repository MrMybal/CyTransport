#pragma once

/// @file UdpBackend.hpp
/// CyTransport::Udp: a real-time ITransportBackend over UDP, with no dependency beyond the
/// operating system's sockets.
///
/// Datagrams. sendDatagram() puts the payload in a UDP packet of its own, sent ahead of any
/// stream traffic and never retransmitted: a lost or delayed stream packet never holds a datagram
/// back (no head-of-line blocking). maxDatagramSize() is 1200 bytes by default, so that a packet
/// fits the IPv6 minimum MTU on any path. Up to 65535 bytes can be allowed (maxDatagramSize): a
/// datagram larger than a packet is cut into fragments and delivered whole, or not at all.
///
/// Streams. Reliable streams are multiplexed over the same packets: numbered packets, ACKs with a
/// 64-packet selective bitmap, fast retransmission on reordering threshold, an adaptive
/// retransmission timeout (RFC 6298 smoothing), per-stream flow control with the exact
/// BufferFull / onWritable semantics of the contract, and strict priority between the
/// StreamPriority classes. A delay-based congestion controller (estimated bottleneck bandwidth and
/// minimum RTT) paces the stream packets and is not fooled by random loss.
///
/// Security. Sessions are established with the Noise_IK_25519_ChaChaPoly_BLAKE2s handshake and
/// every packet is then encrypted and authenticated with ChaCha20-Poly1305; replayed packets are
/// discarded. The identity of a backend is an X25519 key pair and its PeerId is the public key, so
/// pinning (ConnectOptions::peer, mandatory) is verified cryptographically in one round trip. A
/// stateless cookie (as in WireGuard and DTLS) makes the responder prove the initiator's address
/// before it spends anything on a handshake. UdpSecurity::PlaintextLanOnly turns encryption off for
/// debugging and benchmarks on a local network only.
///
/// NAT traversal. A backend configured with a rendezvous server (another UdpBackend created with
/// `rendezvousServer = true`, reachable on a public address) keeps a session with it. connect()
/// with an empty address then asks the server to introduce the peer: both sides learn each other's
/// public address, punch a hole through their NATs and handshake directly. When that fails within
/// `holePunchTimeout`, or when `relayPolicy` says so, the handshake and the whole session go
/// through the server, which forwards packets it cannot read: sessions stay end-to-end encrypted
/// and authenticated by PeerId either way.
///
/// Threads. Each backend owns an I/O thread, which runs no application code, and a dispatch
/// thread, on which every callback runs, exactly like CyTransport::Loopback. Host name resolution,
/// when an address is not numeric, runs on a third thread started on first use.

#include <CyTransport/ITransportBackend.hpp>
#include <CyTransport/NetworkSim.hpp>
#include <CyTransport/Result.hpp>
#include <CyTransport/Types.hpp>
#include <CyTransport/Udp/Export.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace cytransport::udp {

/// The long-term identity of a UDP backend: an X25519 private key. Keep it secret; store its 32
/// bytes to keep the same PeerId across runs.
struct UdpIdentity {
    std::array<std::uint8_t, 32> privateKey{};

    /// True when the key is all zeroes, which is not a usable identity.
    [[nodiscard]] bool isNull() const noexcept {
        for (const std::uint8_t byte : privateKey) {
            if (byte != 0) {
                return false;
            }
        }
        return true;
    }
};

/// When a session found through the rendezvous server goes through it instead of directly.
enum class RelayPolicy : std::uint8_t {
    Fallback, ///< Direct first; through the server when hole punching does not work in time.
    Always,   ///< Always through the server (strict NATs, or to hide addresses from peers).
    Never,    ///< Direct only.
};

/// Protection of the traffic of a backend. Both peers of a session must use the same mode.
enum class UdpSecurity : std::uint8_t {
    /// Noise IK handshake, ChaCha20-Poly1305 on every packet. The default.
    Encrypted,

    /// No encryption and no authentication: the PeerId a peer claims is believed. For debugging
    /// and benchmarks only, and only with peers on the same host or a private network: sessions
    /// with a public address are refused (connect() fails with InvalidArgument, incoming
    /// handshakes are dropped).
    PlaintextLanOnly,
};

/// Tunables of one UDP backend.
struct UdpOptions {
    /// The identity this backend presents. Required: see generateUdpIdentity().
    UdpIdentity identity;

    UdpSecurity security = UdpSecurity::Encrypted;

    /// Receive buffer of each stream, in bytes, announced to the peer as its flow-control window.
    /// The peer's IStream::send() returns BufferFull while this many bytes are in flight.
    std::size_t streamReceiveWindow = 256 * 1024;

    /// Largest UDP payload this backend sends or accepts, in bytes. The default fits the IPv6
    /// minimum MTU (1280) less the IPv6 and UDP headers. A session uses the smaller of the two
    /// peers' values. Valid range: 576 to 65507.
    std::size_t maxPacketSize = 1232;

    /// Largest datagram this backend accepts, up to 65535. A session uses the smaller of the two
    /// peers' values; 0 disables datagrams. A datagram that does not fit in one packet is
    /// fragmented: allow more than 1200 bytes for large snapshots, and expect such a datagram to be
    /// lost more often (it is lost when any of its fragments is).
    std::size_t maxDatagramSize = 1200;

    /// Datagrams queued for sending, and received but not yet delivered, beyond which new ones are
    /// dropped. Send-side drops are reported by LinkMetrics::packetLossRatio.
    std::size_t datagramQueueCapacity = 256;

    /// When true, an incoming handshake is processed only once its initiator has echoed a
    /// stateless cookie bound to its address, which costs one more round trip per connection but
    /// keeps spoofed packets from consuming any state or cryptographic work.
    bool requireHandshakeCookie = true;

    /// A session that has received nothing for this long sends a keep-alive, which also measures
    /// LinkMetrics::rttMs and keeps NAT bindings open.
    std::chrono::milliseconds keepAliveInterval{std::chrono::seconds{10}};

    /// A session that receives nothing for this long is closed with Timeout.
    std::chrono::milliseconds idleTimeout{std::chrono::seconds{30}};

    /// Requested size of the kernel send and receive buffers of each socket, in bytes.
    std::size_t socketBufferSize = 4 * 1024 * 1024;

    /// Network conditions applied to every packet this backend sends. Disabled by default; change
    /// it at run time with UdpBackend::setNetworkSim().
    NetworkSimConfig networkSim{};

    // --- NAT traversal -------------------------------------------------------------------------------

    /// This backend acts as a rendezvous server for the peers that have a session with it: it
    /// introduces them to each other and relays their packets. It must listen on a public address.
    bool rendezvousServer = false;

    /// The rendezvous server this backend registers with, by identity and address ("host:port").
    /// When set, the backend connects to it at creation (the session is an ordinary one, reported
    /// to observers), and connect() with an empty address finds peers through it. Encrypted mode
    /// only.
    PeerId rendezvousPeer;
    std::string rendezvousAddress;

    RelayPolicy relayPolicy = RelayPolicy::Fallback;

    /// How long a direct handshake through the NATs is tried before the server relays it.
    std::chrono::milliseconds holePunchTimeout{std::chrono::milliseconds{1500}};
};

/// The UDP backend. Adds to ITransportBackend what only a socket-based stack has.
///
/// Addresses are "host:port". Hosts are IPv4 literals, bracketed IPv6 literals ("[::1]:22100") or
/// names, resolved with the system resolver. listen("") listens on all interfaces, IPv6 and IPv4
/// (dual stack), on a port chosen by the system; listeningAddress() tells which. A backend that
/// connects without listening sends from a dual-stack socket on an ephemeral port.
///
/// A backend that listens also sends its outgoing handshakes from the listening socket, so that a
/// peer behind a NAT sees one address per backend.
///
/// When two peers connect to each other at the same time, both keep the session initiated by the
/// peer with the smaller PeerId: each side ends up with one session and both connect() calls
/// receive it.
class UdpBackend : public ITransportBackend {
public:
    /// The address the backend actually listens on, for example "[::]:51234", or an empty string
    /// when it does not listen.
    [[nodiscard]] virtual std::string listeningAddress() const = 0;

    /// Replaces the simulated network conditions. Applies to the packets sent from now on.
    virtual void setNetworkSim(const NetworkSimConfig &config) = 0;

    /// The simulated network conditions in force.
    [[nodiscard]] virtual NetworkSimConfig networkSim() const = 0;

protected:
    UdpBackend() = default;
};

/// Creates a backend presenting `options.identity`.
///
/// @return the backend, or InvalidArgument when the identity is null, a size option is out of
///         range or the rendezvous settings are inconsistent, or InternalError when the socket library or the
///         random generator cannot be initialized.
[[nodiscard]] CYTRANSPORT_UDP_API Result<std::shared_ptr<UdpBackend>>
createUdpBackend(const UdpOptions &options);

/// Generates a fresh identity from the operating system's random generator.
/// @return the identity, or InternalError when no random bytes are available.
[[nodiscard]] CYTRANSPORT_UDP_API Result<UdpIdentity> generateUdpIdentity();

/// PeerId of an identity: its X25519 public key.
/// @return the id, or InvalidArgument for the null identity.
[[nodiscard]] CYTRANSPORT_UDP_API Result<PeerId> peerIdOf(const UdpIdentity &identity);

} // namespace cytransport::udp
