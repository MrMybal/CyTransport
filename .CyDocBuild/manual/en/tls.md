---
id: tls
title: TLS over TCP backend
description: Configure OpenSSL identity pinning, multiplexing and network timeouts.
section: Guides
order: 50
revision: 2
parent: contract
previous: loopback
next: tls-wire
---

## Configure identity and transport {#identity}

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
  format is specified in [wire protocol](doc:tls-wire).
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

## Identity utility {#identity-tool}

Build with TLS and examples enabled, then run `CyTransportTlsIdentity <syncthing-home>` to print
the certificate's full PeerId and verify that its private key loads. The output is hexadecimal,
not the checked base32 text shown in Syncthing. Do not pass Syncthing's base32 text directly to
`PeerId::fromHex()`.

`CyTransportTlsIdentity --generate <directory>` creates `cert.pem` and `key.pem` and prints the new
PeerId. Choose an empty directory: the example writes those filenames. Keep the key private and
preserve the certificate/key pair to retain the same identity. A peer must learn the expected
identity through the application's trusted configuration or invitation flow.

## Operational limits {#limits}

The listener must be reachable: this backend provides neither NAT traversal nor relays. Trust is
certificate fingerprint pinning, not CA validation; expiry and revocation are not checked. TCP's
head-of-line blocking still applies to the framed datagrams.

Reconnection creates a new session. A preferred stale session can reject a reconnect until its
idle timeout expires. An outstanding system host name lookup can delay `shutdown()`. Application
protocols remain responsible for acknowledging important transfers before closing their session.
