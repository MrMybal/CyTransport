<table width="100%">
  <tr>
    <td width="300" align="left" valign="top">
      <a href="Documentation/Documentation.html#/en/overview">Manual</a><br>
      <a href="https://github.com/MrMybal/CyTransport">GitHub</a><br><br>
      <sub>README</sub><br>
      <a href="README.md">English</a> · <a href="README.fr.md">Français</a>
    </td>
    <td width="400" align="center" valign="middle">
      <strong>CyTransport</strong><br><sub>C++20</sub>
    </td>
    <td width="300" align="right" valign="top">
      <p><sub>Library license</sub><br><a href="LICENSE"><strong>MIT</strong></a></p>
      <p><sub>Version</sub><br><a href="VERSION.md"><strong>0.1.2</strong></a><br><strong>IN DEVELOPMENT</strong></p>
    </td>
  </tr>
</table>

<h1 align="center">CyTransport</h1>


CyTransport is a general-purpose C++20 networking library for peer-to-peer and client/server
applications. It combines encrypted UDP transport, reliable multiplexed streams, configurable
message channels and network simulation behind a shared transport interface.

Choose real-time UDP, optional TLS 1.3 over TCP, or in-memory Loopback for local communication
and tests. The shared interfaces are header-only and use the standard library alone.

> **IN DEVELOPMENT · 0.1.2**
>
> Interfaces may change between minor versions. Read the [changes and known limitations](VERSION.md)
> before integrating this source version.

## Typical uses

- Real-time applications: exchange live state, commands and media with a delivery mode suited to each.
- Services and distributed tools: carry messages, events and data chunks over a shared session.
- Peer-to-peer applications: connect directly, use NAT rendezvous or fall back to an encrypted relay.
- Protocol development: test in memory and reproduce latency, loss and bandwidth limits.

## What it provides

| CMake target | Role | Dependencies |
| --- | --- | --- |
| `CyTransport::CyTransport` | Header-only interfaces and value types | C++20 standard library |
| `CyTransport::Loopback` | In-memory transport for local wiring and protocol tests | Contract, threads |
| `CyTransport::Udp` | Real-time UDP transport: datagrams without head-of-line blocking, reliable streams, built-in encryption, NAT traversal and relay | Contract, threads, system sockets |
| `CyTransport::Channels` | Message channels over any backend: unreliable, sequenced, reliable ordered, reliable unordered | Contract |
| `CyTransport::Tls` | Optional TLS 1.3 over TCP transport | Contract, OpenSSL 3, threads |

- Multiplex reliable streams with protocol IDs, priorities and flow control.
- Handle all-or-nothing sends through `BufferFull` and `onWritable`.
- Share a session between datagram users through per-channel handlers.
- Select Loopback without sockets, UDP for real-time traffic, or TLS with certificate pinning.
- Send UDP datagrams in packets of their own, never delayed by stream retransmissions.
- Authenticate UDP peers by their X25519 key with the Noise IK handshake, a stateless anti-spoofing
  cookie and ChaCha20-Poly1305, implemented in portable C++20 without OpenSSL.
- Measure real link metrics on UDP: smoothed RTT, jitter, loss ratio and bandwidth estimate.
- Simulate WAN conditions on Loopback and UDP at run time: latency, jitter, loss, duplication,
  reordering and a bandwidth cap, with a deterministic seed.
- Send UDP datagrams up to 65,535 bytes: payloads exceeding one packet are fragmented, then
  reassembled whole or dropped.
- Reach peers behind NATs through a rendezvous server: introductions, hole punching, and an
  end-to-end encrypted relay when a direct path cannot be opened.
- Pick a delivery mode per message channel on any backend.
- Reuse a Syncthing certificate/key pair to keep the same peer identity over TLS.

TLS datagrams are framed in TCP and share its head-of-line blocking; use `CyTransport::Udp` for
real-time payloads. QUIC and Syncthing tunnel backends are separate projects.

## Real-time UDP and network simulation

`CyTransport::Udp` is built by default (`CYTRANSPORT_BUILD_UDP`) and needs nothing but the system's
sockets: Winsock 2 on Windows, BSD sockets on Linux, macOS and Android, IPv4 and IPv6 dual stack.

```cpp
#include <CyTransport/Udp/UdpBackend.hpp>

using namespace cytransport;

udp::UdpOptions options;
options.identity = udp::generateUdpIdentity().value(); // store the 32 bytes to keep the PeerId
// A 120 ms ping with 5 % loss, applied to what this backend sends (configure both peers):
options.networkSim = {.enabled = true, .latencyMs = 60, .jitterMs = 5, .packetLossRatio = 0.05};
std::shared_ptr<udp::UdpBackend> backend = udp::createUdpBackend(options).value();
backend->listen("[::]:7777");
backend->connect({.peer = serverId, .address = "203.0.113.7:7777"}, onConnected);
backend->setNetworkSim({}); // back to the real network, at run time
```

The same `NetworkSimConfig` drives `CyTransport::Loopback` through `LoopbackOptions::networkSim`
and `loopback::setLoopbackNetworkSim()`. The [UDP wire specification](docs/UdpWireProtocol.md)
describes the packets, the handshake, the loss recovery, fragmentation and the rendezvous rules.

Peers behind NATs register with a rendezvous server, an ordinary backend with a public address,
and connect to each other by PeerId alone:

```cpp
udp::UdpOptions server;                          // on a public host
server.identity = serverIdentity;
server.rendezvousServer = true;                  // introduces and relays, cannot read the traffic

udp::UdpOptions peerOptions;                          // on each peer's machine
peerOptions.identity = localIdentity;
peerOptions.rendezvousPeer = serverId;
peerOptions.rendezvousAddress = "203.0.113.7:7777";
peerOptions.relayPolicy = udp::RelayPolicy::Fallback; // direct when hole punching works
peerOptions.maxDatagramSize = 16 * 1024;              // larger payloads are fragmented
auto backend = udp::createUdpBackend(peerOptions).value();
backend->connect({.peer = remotePeerId}, onConnected); // no address: found through the server
```

`CyTransport::Channels` adds four delivery modes on top of any session: unreliable,
unreliable sequenced, reliable ordered and reliable unordered.

```cpp
#include <CyTransport/Channels/MessageHub.hpp>

channels::MessageHubOptions hubOptions;
hubOptions.channels = {{1, channels::Delivery::UnreliableSequenced}, // live state: latest wins
                       {2, channels::Delivery::ReliableOrdered},     // commands, chat, events
                       {3, channels::Delivery::ReliableUnordered}};  // independent data chunks
auto hub = channels::MessageHub::create(backend, hubOptions, onMessage).value();
hub->send(session, 1, snapshot);
```

`CyTransportUdpBench` (built with the examples) measures goodput, ping and link metrics between two
real machines: `CyTransportUdpBench server` on one, `CyTransportUdpBench client <address>
<peer-id>` on the other, optionally with simulated conditions on top.

## Debug instrumentation

The optional [CyInsightLib integration](experiments/cyinsight/README.md) collects application,
backend, message-channel and callback timings in one application-owned session. It fetches
CyInsightLib `v0.1.1` from GitHub and supports live snapshots and `.cytrace` captures. A common ON/OFF
switch controls every instrumented component; the normal CyTransport build needs no CyInsight runtime.

## Manual

Open [Documentation/Documentation.html](Documentation/Documentation.html#/en/overview) from a local
checkout. Keep the complete `Documentation/` folder together. The searchable reader includes
English and French guides, public API reference, flow-control rules, TLS identity setup and the
wire protocol. Guided reading paths, section-aware search, expandable diagrams and a text-accessible
API object graph help you find the right explanation; reading needs no server or Node.js.

---

## Installation

CyTransport is currently distributed as source. Use a C++20 compiler and CMake 3.24 or newer.
The contract, Loopback and UDP need no external library. Install OpenSSL 3 separately to enable
TLS; CMake configuration does not download dependencies.

Current platform coverage includes Windows x64, Linux x64 and Android arm64. TLS is covered on
Windows; macOS remains unverified. See the [platform scope](VERSION.md#platform-scope) for the
toolchains, backend coverage and Android limits.

## Source, build and integration

```sh
git clone https://github.com/MrMybal/CyTransport.git
cd CyTransport
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
```

To include TLS, install a matching OpenSSL 3 build and configure with:

```sh
cmake --preset dev -DCYTRANSPORT_BUILD_TLS=ON
```

If needed, supply `OPENSSL_ROOT_DIR`, `CMAKE_PREFIX_PATH` or a vcpkg toolchain. TLS stays off by
default. Link only the components your application uses:

```cmake
add_subdirectory(external/CyTransport)
target_link_libraries(myapp PRIVATE CyTransport::CyTransport)
target_link_libraries(myapp PRIVATE CyTransport::Loopback)
target_link_libraries(myapp PRIVATE CyTransport::Udp)
target_link_libraries(myapp PRIVATE CyTransport::Channels)
# With CYTRANSPORT_BUILD_TLS=ON:
# target_link_libraries(myapp PRIVATE CyTransport::Tls)
```

Include `<CyTransport/CyTransport.hpp>` for the shared interfaces. Backend headers live under
`CyTransport/Loopback/`, `CyTransport/Udp/`, `CyTransport/Channels/` and `CyTransport/Tls/`. An
installed package exposes them as `find_package(CyTransport CONFIG REQUIRED COMPONENTS Loopback Udp
Channels)`. The manual covers
[installation and package exports](Documentation/Documentation.html#/en/build),
[the first exchange tutorial](Documentation/Documentation.html#/en/quickstart/example), and
[callback ownership](Documentation/Documentation.html#/en/contract/lifetime).

---

## License

CyTransport uses the [MIT license](LICENSE), copyright 2026 Cyberalien.

| Library · source | License · terms | Use / scope |
| --- | --- | --- |
| [OpenSSL 3](https://github.com/openssl/openssl) | [Apache-2.0](.CyDocBuild/assets/notices/OpenSSL-3.5.2-Apache-2.0.txt) | External dependency of the optional TLS backend; neither bundled nor required by Loopback |
| [CyDoc 0.2.0](https://github.com/MrMybal/CyDoc) | [MIT](.CyDocBuild/assets/notices/CyDoc-MIT.txt) | Generated documentation reader; independent of the C++ runtime |
| [marked](https://github.com/markedjs/marked) | [MIT](.CyDocBuild/assets/notices/marked-MIT.txt) | Documentation Markdown compilation |
| [PrismJS](https://github.com/PrismJS/prism) | [MIT](.CyDocBuild/assets/notices/PrismJS-MIT.txt) | Documentation code highlighting during generation |
| [esbuild](https://github.com/evanw/esbuild) | [MIT](.CyDocBuild/assets/notices/esbuild-MIT.txt) | Documentation bundling during generation |

Retain the full notices for the components distributed with your application, including the
actual OpenSSL build when TLS is linked. The table is an index of components, not a substitute
for their complete notices.

## References

- [English manual](Documentation/Documentation.html#/en/overview) · [French manual](Documentation/Documentation.html#/fr/overview)
- [Version notes and limitations](VERSION.md)
- [UDP wire specification](docs/UdpWireProtocol.md)
- [TLS wire specification](docs/TlsWireProtocol.md)
- [Source repository](https://github.com/MrMybal/CyTransport)
- [Issue tracker](https://github.com/MrMybal/CyTransport/issues)
