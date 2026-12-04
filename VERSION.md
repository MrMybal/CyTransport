# CyTransport version notes

[English](VERSION.md) · [Français](VERSION.fr.md)

## 0.1.2 — In development

This source update adds optional debug instrumentation. The project remains MIT licensed and the
public transport API and wire protocols retain their 0.1.1 behavior.

### Debug instrumentation

- Added an opt-in application using one shared CyInsightLib runtime across Loopback, UDP,
  Channels and optional TLS, with the session owned by the application.
- Pinned the GitHub dependency to CyInsightLib `v0.1.1`; local source overrides remain available
  for testing unpublished changes.
- Added timing scopes in backend operations, stream/message delivery and callback dispatch.
- Added live snapshots, strict capture re-reading, ON/OFF checks, startup-failure handling,
  manual collection, session restart and bounded-buffer loss checks to the integration example.
- Check the runtime's scope-misuse diagnostics when available; the normal build remains
  independent of CyInsightLib. The integration currently has Windows x64 validation.
- Updated the bilingual README, source-version metadata and offline manual.

See the [integration guide](experiments/cyinsight/README.md) to build the debug application and
the [platform scope](#platform-scope) for the existing backend coverage.

## 0.1.1 — In development

This is a source version, not a published stable binary release. Interfaces may change between
minor versions. The project license is MIT.

### Changes

- Added the real-time `CyTransport::Udp` backend (`CYTRANSPORT_BUILD_UDP`, on by default), with no
  external dependency: native non-blocking Winsock 2 / BSD sockets, IPv4/IPv6 dual stack.
- UDP datagrams travel in packets of their own, ahead of stream data and outside the congestion
  window: no head-of-line blocking. The default limit of 1200 bytes keeps packets within the IPv6
  minimum MTU; `maxPacketSize` and `maxDatagramSize` are configurable.
- UDP streams: packet numbers, acknowledgements with a 64-bit selective bitmap, fast
  retransmission, adaptive probe timeout (RFC 6298 smoothing), exact `BufferFull` / `onWritable`
  flow control, strict `StreamPriority` scheduling, BBR-style congestion control and pacing.
- UDP security: Noise IK handshake with PeerId pinning (`AuthenticationFailed` on mismatch), a
  stateless anti-spoofing cookie, ChaCha20-Poly1305 with replay protection; X25519, BLAKE2s and
  ChaCha20-Poly1305 are implemented in portable C++20 and checked against the RFC test vectors.
  `UdpSecurity::PlaintextLanOnly` is an explicit, LAN-only clear mode for debugging and benchmarks.
- UDP link metrics are measured: smoothed RTT, RTT variation as jitter, loss ratio over the last
  256 packets, delivery-rate bandwidth estimate; keep-alives and a clean `Timeout` on silence.
- Added `NetworkSimConfig` (`<CyTransport/NetworkSim.hpp>`): latency, jitter, loss, duplication,
  reordering and bandwidth cap with a deterministic seed, for `CyTransport::Loopback`
  (`LoopbackOptions::networkSim`, `setLoopbackNetworkSim()`) and `CyTransport::Udp`
  (`UdpOptions::networkSim`, `UdpBackend::setNetworkSim()`), changeable at run time, free when off.
- Added the UDP conformance suite, the `UdpNetworkSimRegression` test (a stream delivers every byte
  under 10 % loss and jitter while datagrams keep the link latency), unit tests of the UDP internals,
  Loopback simulation tests, the UDP wire specification and the `Udp` package component.
- UDP datagrams up to 65535 bytes (`maxDatagramSize`): one larger than a packet is fragmented and
  delivered whole or not at all; the limit no longer depends on the packet size.
- UDP NAT traversal: a backend created with `rendezvousServer` introduces the peers registered with
  it (`rendezvousPeer`, `rendezvousAddress`), which then punch through their NATs and connect by
  PeerId alone; when that fails (`holePunchTimeout`) or by policy (`relayPolicy`), the server
  relays the session, which stays end-to-end encrypted.
- UDP congestion control measures the minimum RTT on acknowledgements only, starts with 10
  packets, and has a ProbeRTT phase every 2.5 s: competing flows converge on equal shares.
- UDP reconnection: a peer that lost its session (restart, timeout) replaces the stale one at once,
  and crossing connects retry when the preferred direction fails.
- Added `CyTransport::Channels` (`CYTRANSPORT_BUILD_CHANNELS`): message channels with the delivery
  modes of game networking, unreliable, unreliable sequenced (latest wins), reliable ordered and
  reliable unordered, over any backend.
- Added `CyTransportUdpBench`, which measures goodput, ping and link metrics between two machines,
  the `udp_game_demo` example, and a CI workflow for Linux (GCC, Clang), macOS and Windows.
- Added the optional `CyTransport::Tls` backend using OpenSSL 3, TLS 1.3 and TCP.
- Added certificate fingerprint pinning, identity generation and Syncthing identity loading.
- Added framed multiplexing, flow-control credits, per-channel datagrams and keep-alives.
- Shared the dispatcher between the Loopback and TLS implementations.
- Added TLS identity examples, TLS tests and installed-package component integration.
- Made `Result<T>` constant-expression access compatible with GCC 13.
- Added a bilingual offline manual and standardized the English/French README structure.

### Platform scope

| Platform / toolchain | Contract and Loopback | UDP backend | TLS backend |
| --- | --- | --- | --- |
| Windows x64, MSVC 19.40 and clang-cl 19 | Static and shared builds supported | MSVC static (with AddressSanitizer) and clang-cl shared builds tested; Channels too | MSVC static/shared and clang-cl builds covered with OpenSSL 3.5.2 |
| Linux x64, GCC 13.3 (Ubuntu 24.04) | Static/shared contract and Loopback coverage | All suites pass, warnings as errors; measured against Windows over a virtual network | Not yet compiled on Linux |
| Android 14 on a Meta Quest 3 (arm64-v8a), NDK r27c | All suites pass on the device | All suites pass on the device | Not built |
| Android NDK r25b, arm64-v8a and armeabi-v7a | Compilation coverage | Compilation coverage with warnings as errors | Syntax coverage only; requires an Android OpenSSL build for linking |
| macOS, AppleClang | In the CI workflow, not yet run | In the CI workflow, not yet run | Not yet compiled |

### Known limitations

- A stream closes in both directions at once; there is no half-close.
- There is no confirmation that the peer's application has consumed the data. A protocol that needs
  one acknowledges at its own level.
- Reconnection is left to the application: a lost session is not resumed.
- `TransportError` is not integrated with `std::error_code`.
- AppleClang has not been built yet.
- `CyTransport::Tls` has no NAT traversal and no relay: the listening peer must be reachable.
- `CyTransport::Tls` trusts pinned identities only: no certificate authority, no expiry or
  revocation check.
- On `CyTransport::Tls`, after a network failure, a peer that reconnects is refused until the stale
  session on the other side times out (`idleTimeout`), when that stale session is the preferred one.
- A host name resolution in progress delays `shutdown()` until the system resolver returns.
- `CyTransport::Udp` discovers no path MTU (packets stay within `maxPacketSize`) and does not
  rotate keys during a session.
- Hole punching and relaying have been tested on one host and between a host and a virtual machine,
  not through real NATs. A relayed session stays relayed: it does not switch to a direct path that
  opens later. The rendezvous server has no rate limiting and relays for any peer that has a
  session with it; it learns which peers talk to each other, but not what they say.
- `Reject` and `CookieReply` handshake messages are not authenticated: an attacker who sees an
  initiation on the path can make that connection attempt fail, as it could by dropping packets.
- A UDP responder refuses initiations whose wall-clock timestamp is not newer than the last one it
  accepted from that peer: a peer whose clock goes backwards cannot reconnect until it catches up or
  the responder restarts. The responder keeps one such record per peer that ever connected.
- `UdpSecurity::PlaintextLanOnly` authenticates nothing: a claimed PeerId is believed.
- The UDP congestion controller is a simplified BBR. It was measured on simulated bottlenecks
  (shared fairly, the queue bounded) and on a virtual network, not against TCP or other stacks on
  the Internet. Bulk transfers give up about 4 % of throughput to ProbeRTT.
- Channels: a reliable unordered message opens a stream of its own, so many of them in flight cost
  as many streams; a reliable message is copied once more, to be framed.
- Timers have the operating system's granularity. On Windows it is about 15 ms unless the process
  raises the timer resolution; simulated delays and acknowledgement timing show it.
- On `CyTransport::Loopback`, the simulator delays stream writes and turns losses into
  retransmission delays; only datagrams are actually lost, duplicated or reordered.

### Report a problem

Use the [issue tracker](https://github.com/MrMybal/CyTransport/issues) with the compiler, platform,
selected backend and a minimal reproduction. The limitations above describe current behavior
and scope; they are not a claim that every bug has been identified.

## 0.1.0 — Initial source version

- Header-only C++20 contract: peer identities, errors, byte views, sessions and streams.
- In-memory Loopback backend with flow control, channel datagrams and priorities.
- CMake package exports, unit tests and a complete Loopback demonstration.
