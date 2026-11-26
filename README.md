# CyTransport

[English](README.md) · [Français](README.fr.md)

The transport contract of the CyLink ecosystem: a header-only C++20 interface between the
libraries that exchange data and the network stacks that carry it.

> **0.1.1, in development.** The interfaces may still change between minor versions.

## What it does

CyPTchat, CyPSend, CyPVPN, CyRTC and CyEIPBridge are written against three abstract interfaces.
They never include a network header, and they run unchanged on any backend that implements the
contract.

```
 CyPTchat    CyPSend    CyPVPN    CyRTC    CyEIPBridge
     └──────────┴─────────┬─────────┴──────────┘
                          ▼
            CyTransport::CyTransport          header-only, standard library only
     ITransportBackend ─► IPeerSession ─► IStream
                          ▲
     ┌──────────────┬─────┴────────┬──────────────────┐
  QUIC + TLS 1.3   CyTransport::Tls   Syncthing tunnels   CyTransport::Loopback
                   (TLS 1.3 over TCP,                     (in memory,
                    shipped here)                          shipped here)
```

| Interface | Role |
| --- | --- |
| `ITransportBackend` | One network stack. Registers protocol handlers, listens, connects. |
| `IPeerSession` | One authenticated connection to a peer. Opens streams, sends datagrams, reports `LinkMetrics`. |
| `IStream` | One reliable, ordered byte stream with backpressure, tagged with a protocol id and a priority. |

| CMake target | Kind | Depends on |
| --- | --- | --- |
| `CyTransport::CyTransport` | `INTERFACE`, header-only | C++20 standard library |
| `CyTransport::Loopback` | static library (shared with `BUILD_SHARED_LIBS`) | `CyTransport::CyTransport`, threads |
| `CyTransport::Tls` | static library, optional (`CYTRANSPORT_BUILD_TLS`) | `CyTransport::CyTransport`, OpenSSL 3, threads |

The QUIC and Syncthing backends are separate libraries and are not part of this repository.

## Requirements

- CMake 3.24 or newer.
- A C++20 compiler and standard library. `std::expected`, `std::format` and `std::jthread` are not
  used.

| Toolchain | State |
| --- | --- |
| MSVC 19.40 (Visual Studio 2022), static and DLL | builds without warnings at `/W4 /WX`, tests pass |
| clang-cl 19 | builds without warnings at `/W4 /WX`, tests pass |
| Android NDK r25b and r27c, `arm64-v8a` and `armeabi-v7a` | builds without warnings at `-Wall -Wextra -Wpedantic -Wconversion -Werror`; tests not run on a device |
| GCC 13.3 on Ubuntu 24.04 x64 | static Debug/Release and shared Release tests pass, warnings treated as errors |
| Clang 18.1.3 on Ubuntu 24.04 x64 | libstdc++ 13 Debug/Release and libc++ 18 Debug tests pass; ASan, UBSan and TSan pass |
| AppleClang on macOS | intended target, not yet verified |

[Linux validation report, 26 November 2026](docs/validation-linux-2026-11-26.md):
400 additional Loopback suite runs passed with GCC, plus 20 with ThreadSanitizer.

The table covers the contract and the loopback backend. `CyTransport::Tls` has so far been built and
tested only on Windows, see [The TLS backend](#the-tls-backend).

## Build and test

```sh
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
```

| Option | Default | Effect |
| --- | --- | --- |
| `CYTRANSPORT_BUILD_LOOPBACK` | `ON` | Build `CyTransport::Loopback`. |
| `CYTRANSPORT_BUILD_TLS` | `OFF` | Build `CyTransport::Tls`. Needs OpenSSL 3; nothing is downloaded. |
| `CYTRANSPORT_BUILD_TESTS` | `ON` when top-level | Build the unit tests. |
| `CYTRANSPORT_BUILD_EXAMPLES` | `ON` when top-level | Build the programs of `examples/`. |
| `CYTRANSPORT_INSTALL` | `ON` when top-level | Generate the install and package rules. |
| `CYTRANSPORT_WARNINGS_AS_ERRORS` | `OFF` | Fail the build on a warning. |

Android uses the NDK toolchain file; the `android-arm64` preset expects `ANDROID_NDK_HOME` and Ninja.

## Use it in a project

Installed package:

```sh
cmake --preset release
cmake --build --preset release
cmake --install build/release --config Release --prefix <prefix>
```

```cmake
find_package(CyTransport 0.1 CONFIG REQUIRED)                   # the contract
find_package(CyTransport 0.1 CONFIG REQUIRED COMPONENTS Loopback) # the contract and the loopback
find_package(CyTransport 0.1 CONFIG REQUIRED COMPONENTS Tls)      # the contract and TLS over TCP

target_link_libraries(cyptchat PUBLIC CyTransport::CyTransport)
target_link_libraries(cyptchat_tests PRIVATE CyTransport::Loopback)
```

As a subdirectory (tests, examples and install rules are then off by default):

```cmake
add_subdirectory(external/CyTransport)
target_link_libraries(cyptchat PUBLIC CyTransport::CyTransport)
```

`tests/package` is a stand-alone consumer that checks the installed package.

## Quick tour

A library receives an `ITransportBackend` from the application and never learns which one it is.

```cpp
#include <CyTransport/CyTransport.hpp>

using namespace cytransport;

// Accepting side: one handler per protocol id.
backend->registerProtocolHandler("cyptchat/1.0",
    [](const std::shared_ptr<IPeerSession> &session, const std::shared_ptr<IStream> &stream) {
        StreamCallbacks callbacks;
        callbacks.onData = [](std::span<const std::uint8_t> data) { /* parse; copy what must outlive the call */ };
        callbacks.onClosed = [](TransportError reason) { /* always the last callback */ };
        stream->setCallbacks(std::move(callbacks));
    });
backend->listen();

// Connecting side.
ConnectOptions options;
options.peer = remoteId;                  // identity the peer must prove
options.address = "203.0.113.7:4433";     // backend-specific; unused by backends that find peers by id
backend->connect(options, [](Result<std::shared_ptr<IPeerSession>> result) {
    if (!result) {
        return;                           // result.error(): PeerUnreachable, Timeout, AuthenticationFailed...
    }
    const std::shared_ptr<IPeerSession> &session = *result;

    // Reliable, ordered stream.
    Result<std::shared_ptr<IStream>> stream = session->openStream("cyptchat/1.0", StreamPriority::Normal);
    if (stream && !(*stream)->send(asBytes("hello"))) {
        // BufferFull: keep the data and retry from onWritable
    }

    // Unreliable real-time datagram, on a channel number the two sides agreed on.
    const std::uint8_t voiceChannel = 1;
    if (voiceFrame.size() <= session->maxDatagramSize()) {
        session->sendDatagram(voiceChannel, voiceFrame);
    }

    // Link quality.
    const LinkMetrics metrics = session->metrics(); // mode, rttMs, jitterMs, packetLossRatio, ...
});
```

`examples/loopback_demo.cpp` is a complete program built on the same calls.

## The contract

The headers document every method. The rules below hold for every backend.

**Errors.** No interface reports failure through an exception. Synchronous operations return
`Result<T>` or `Status` (a value or a `TransportError`); asynchronous outcomes reach a callback.

**Threads.** Every method of the three interfaces is thread-safe and may be called from inside a
callback.

| Callback | Runs on | Guarantees |
| --- | --- | --- |
| `StreamCallbacks::onData` | backend thread | Bytes in order. Chunk boundaries are not preserved. The span is valid until the callback returns. |
| `StreamCallbacks::onWritable` | backend thread | Once per `BufferFull` episode, unless the stream closes first. |
| `StreamCallbacks::onClosed` | backend thread | At most once, always last. Carries the reason. |
| `DatagramHandler` | backend thread | One whole datagram per call. The span is valid until the handler returns. |
| `ProtocolHandler` | backend thread | Once per incoming stream. Data received before `setCallbacks` is buffered. |
| `ConnectCallback` | backend thread | Exactly once when `connect()` returned success. |
| `ISessionObserver` | backend thread | `onSessionOpened` precedes any protocol handler of the session. |

Callbacks of one session, including those of its streams, never run concurrently. They never run
re-entrantly from inside a call the application makes, so an application may hold its own lock
while calling `send()`. They must not block and must not throw.

**Lifetime.** Sessions and streams are `std::shared_ptr`. The backend keeps them alive while they
are connected or open; a handle kept longer stays valid and its methods return `Disconnected` or
`StreamClosed`. Callbacks should capture `std::weak_ptr`: a stream owns its callbacks, so a strong
capture forms a cycle that lasts until the stream closes. Observers are registered as
`std::weak_ptr` and unsubscribe by being destroyed. Once `ITransportBackend::shutdown()` has
returned on an application thread, no callback runs any more.

**Backpressure.** `IStream::send()` is all-or-nothing and copies the bytes into the send buffer,
which is the only copy the contract requires. When the buffer is full it returns `BufferFull`,
accepts nothing, and `onWritable` signals when to retry. A receiver that cannot keep up calls
`setReadEnabled(false)`: its buffer fills and the sender is pushed back.

**Datagrams.** `sendDatagram(channelId, payload)` is unreliable and unordered. A dropped datagram is
still reported as sent and shows up in `LinkMetrics::packetLossRatio`. Each channel has its own
handler, so several libraries share a session without interfering. `maxDatagramSize() == 0` means
the session carries no datagrams and `sendDatagram` returns `NotSupported`.

**Priorities.** `StreamPriority` (`Realtime`, `High`, `Normal`, `Background`) is chosen by the side
that opens the stream and visible on both ends. A backend serves the more urgent class first when
its stack allows it; the value is a hint, not a reservation.

**Closing.** `IStream::close()` is graceful: accepted bytes are delivered, then the peer receives
`onClosed(None)`. `IStream::abort()` discards pending data and both sides receive
`onClosed(StreamReset)`. `IPeerSession::close()` and `shutdown()` are abrupt: data not yet delivered
is discarded and every stream receives `onClosed(Disconnected)`.

## The loopback backend

`CyTransport::Loopback` connects backends that live in the same process. It needs no socket and no
TLS library, and it implements the whole contract, so a library tested on it relies only on what
the contract guarantees.

```cpp
#include <CyTransport/Loopback/LoopbackBackend.hpp>

using namespace cytransport;

auto hub = loopback::createLoopbackHub();                        // the in-memory "network"
auto alice = loopback::createLoopbackBackend(hub, loopback::makeLoopbackPeerId("alice"));
auto bob = loopback::createLoopbackBackend(hub, loopback::makeLoopbackPeerId("bob"));
bob->listen();                                                   // alice can now connect to bob's id
```

| `LoopbackOptions` | Default | Purpose |
| --- | --- | --- |
| `streamReceiveWindow` | 64 KiB | Bytes a stream buffers before the sender gets `BufferFull`. |
| `maxDatagramSize` | 1200 | Value of `maxDatagramSize()`. 0 simulates a stack without datagrams. |
| `datagramQueueCapacity` | 256 | Datagrams queued per session before new ones are dropped. |

Each backend runs its callbacks on one dispatch thread, which serves `Realtime` work before
`Background` work. The loopback delivers datagrams in order and drops them only when the queue is
full; it reports `ConnectionMode::Loopback` and no delay. It ignores the `address` and `timeout` of
`connect()`: peers are found by id on the hub.

## The TLS backend

`CyTransport::Tls` carries the contract over TLS 1.3 and TCP, with OpenSSL 3. It is built only with
`-DCYTRANSPORT_BUILD_TLS=ON`, and OpenSSL must be installed where CMake finds it
(`OPENSSL_ROOT_DIR`, `CMAKE_PREFIX_PATH` or a vcpkg toolchain).

**Identity.** A backend presents one certificate, and both sides of a session present theirs. The
PeerId of an endpoint is the SHA-256 of its certificate in DER form, which is exactly how Syncthing
computes a Device ID. A backend given the `cert.pem` and `key.pem` of a Syncthing instance therefore
has that instance's Device ID as PeerId, and the members of a CyLink network are the same peers for
Syncthing and for CyTransport. Certificates are not checked against an authority: `connect()`
requires `ConnectOptions::peer`, and the connection fails with `AuthenticationFailed` when the peer's
certificate does not match it.

```cpp
#include <CyTransport/Tls/TlsBackend.hpp>

using namespace cytransport;

tls::TlsOptions options;
options.identity = tls::TlsIdentity::fromSyncthingHome(syncthingHome); // or generateTlsIdentity()
Result<std::shared_ptr<tls::TlsBackend>> backend = tls::createTlsBackend(options);
if (!backend) {
    return; // InvalidArgument: unreadable certificate or key, or a key that does not match
}
(*backend)->listen("0.0.0.0:22100");
// (*backend)->localPeerId() is the Device ID of the Syncthing instance.

ConnectOptions peer;
peer.peer = friendDeviceId;               // mandatory: the identity is pinned
peer.address = "203.0.113.7:22100";      // "host:port", "[v6]:port" or a host name
(*backend)->connect(peer, onConnected);
```

| `TlsOptions` | Default | Purpose |
| --- | --- | --- |
| `identity` | none | Certificate and key, as PEM text or files. Required. |
| `streamReceiveWindow` | 256 KiB | Flow-control window granted to each stream of the peer. |
| `maxDatagramSize` | 1200 | Largest datagram accepted; a session uses the smaller of the two peers' values. 0 disables datagrams. |
| `datagramQueueCapacity` | 256 | Datagrams queued for sending, or received and not yet delivered, before new ones are dropped. |
| `handshakeTimeout` | 10 s | Limit for an incoming connection to authenticate. |
| `keepAliveInterval` | 10 s | Ping interval; the pings measure `LinkMetrics::rttMs` and `jitterMs`. |
| `idleTimeout` | 30 s | A session that receives nothing for this long closes with `Timeout`. |

Behavior to know:

- One TCP connection per session. Streams, datagrams, credits and pings are framed inside it; the
  format is specified in [docs/TlsWireProtocol.md](docs/TlsWireProtocol.md).
- Datagrams keep their boundaries and are dropped when a queue is full, but they travel inside TCP:
  they are subject to its head-of-line blocking. Real-time media is better served by QUIC.
- When two peers connect to each other at the same time, both keep the connection opened by the
  peer with the smaller PeerId; each side sees one session and both `connect()` calls get it.
- `connect()` on a peer that is already connected returns the session without needing an address.
- `listen()` takes a numeric address; `listen("")` means `0.0.0.0` on a port the system chooses,
  reported by `listeningAddress()`. `connect()` also accepts host names, resolved on a separate
  thread.
- `LinkMetrics::mode` is `Loopback` for 127.0.0.0/8 and `::1`, `DirectLAN` for private and
  link-local addresses, `DirectWAN_P2P` otherwise. `estimatedBandwidthBps` stays 0, and
  `packetLossRatio` counts the datagrams dropped by the local send queue.
- Each backend runs an I/O thread, which runs no application code, and a dispatch thread for the
  callbacks.

`examples/tls_identity.cpp` prints the PeerId of a Syncthing home, or creates a new identity.

| Toolchain | State of `CyTransport::Tls` (OpenSSL 3.5.2) |
| --- | --- |
| MSVC 19.40, static and DLL | builds without warnings at `/W4 /WX`; tests pass, 80 more runs of the suite passed, 15 under AddressSanitizer |
| clang-cl 19 | builds without warnings at `/W4 /WX` plus `-Wconversion -Wsign-conversion -Wshadow -Wold-style-cast`, tests pass |
| Android NDK r25b and r27c | the sources pass a syntax check with the same warnings as errors; not linked (no OpenSSL build for Android here) |
| GCC, Clang on Linux, AppleClang | not built yet |
| Syncthing v2.1.7 | the PeerId of its generated `cert.pem` equals its Device ID, and its PKCS#8 `key.pem` loads |

## Writing a backend

A backend implements `ITransportBackend`, `IPeerSession` and `IStream` and must uphold the rules
above. The points that are easy to miss:

- Authenticate the peer and fail with `AuthenticationFailed` when its identity differs from
  `ConnectOptions::peer`.
- Carry the protocol id and the priority in the stream's opening header, so that the accepting side
  can dispatch the stream and report the same priority.
- Buffer incoming bytes until `setCallbacks()` is called, and count them against flow control.
- Never invoke a callback from inside a method the application is calling.
- Serialize the callbacks of a session.
- Keep sessions and streams alive while they are connected or open, and release user callbacks once
  they can no longer be invoked.
- Make `shutdown()` wait for the callbacks in progress when it is called from an application thread.

`tests/LoopbackTests.cpp` exercises these rules through the interfaces only, and can be adapted to
any backend.

## Repository layout

```
include/CyTransport/            the contract (header-only)
    CyTransport.hpp             umbrella header
    Types.hpp                   PeerId, ConnectionMode, StreamPriority, TransportError, LinkMetrics
    Result.hpp                  Result<T>, Status
    Bytes.hpp                   asBytes(), asStringView()
    IStream.hpp
    IPeerSession.hpp
    ITransportBackend.hpp
    Version.hpp                 single source of the version number
    Loopback/                   public headers of CyTransport::Loopback
    Tls/                        public headers of CyTransport::Tls
src/common/                     code shared by the backends (dispatch queue)
src/loopback/                   implementation of CyTransport::Loopback
src/tls/                        implementation of CyTransport::Tls
tests/                          unit tests, standard library only (the TLS tests need OpenSSL)
    package/                    consumer of the installed package
examples/                       loopback_demo.cpp, tls_identity.cpp
docs/                           TLS wire protocol, validation reports
cmake/                          package config template, warning flags
```

## Limits of 0.1.1

- A stream closes in both directions at once; there is no half-close.
- There is no confirmation that the peer's application has consumed the data. A protocol that needs
  one acknowledges at its own level.
- Reconnection is left to the application: a lost session is not resumed.
- `TransportError` is not integrated with `std::error_code`.
- AppleClang has not been built yet.
- `CyTransport::Tls` has no NAT traversal and no relay: the listening peer must be reachable.
- `CyTransport::Tls` trusts pinned identities only: no certificate authority, no expiry or
  revocation check.
- After a network failure, a peer that reconnects is refused until the stale session on the other
  side times out (`idleTimeout`), when that stale session is the preferred one.
- A host name resolution in progress delays `shutdown()` until the system resolver returns.

## License

[MIT](LICENSE).
