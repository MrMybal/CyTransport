---
id: api
title: Public API reference
description: Find public operations, value types and backend factory functions.
section: Reference
order: 60
revision: 2
kind: api
previous: tls-wire
next: troubleshooting
---

Include `<CyTransport/CyTransport.hpp>` for the shared contract. The namespace is
`cytransport`. Backend declarations have separate headers and namespaces. The tables below list
public operations; see the [contract](doc:contract) for threading and lifetime rules.

## Backend {#backend}

`ITransportBackend` — `<CyTransport/ITransportBackend.hpp>`

| Operation | Result and purpose |
| --- | --- |
| `name()`, `localPeerId()` | Backend name and local authenticated identity. |
| `registerProtocolHandler(id, handler)` | `Status`; register one handler per valid protocol ID. |
| `unregisterProtocolHandler(id)` | Remove future acceptance; an invocation already running may finish. |
| `addSessionObserver(weak_ptr)` | Subscribe an `ISessionObserver` without retaining it. |
| `listen(address)`, `stopListening()` | Start or stop incoming acceptance; existing sessions survive stopListening. |
| `connect(options, callback)` | `Status`; success starts an attempt and promises exactly one callback. |
| `findSession(peer)` | `shared_ptr<IPeerSession>` or null. |
| `shutdown()` | Stop permanently and close sessions; see callback-specific waiting rules. |

`ConnectOptions` contains `peer`, `address` and `timeout` (15 seconds by default). `ConnectCallback` receives `Result<std::shared_ptr<IPeerSession>>`.

## Peer session {#session}

`IPeerSession` — `<CyTransport/IPeerSession.hpp>`

| Operation | Result and purpose |
| --- | --- |
| `localPeerId()`, `remotePeerId()`, `isConnected()` | Identity and current connection state. |
| `metrics()` | `LinkMetrics`, including mode, RTT, jitter, bandwidth estimate and datagram loss. |
| `openStream(protocolId, priority)` | `Result<shared_ptr<IStream>>`; usable immediately. |
| `sendDatagram(channelId, payload)` | `Status`; preserves a message boundary without a delivery guarantee. |
| `maxDatagramSize()` | Maximum payload; zero means unsupported. |
| `setDatagramHandler(channelId, handler)` | Install, replace or remove the receiver for one channel. |
| `close()` | Abruptly close; queued data is discarded. |

## Stream {#stream}

`IStream` — `<CyTransport/IStream.hpp>`

| Operation | Result and purpose |
| --- | --- |
| `protocolId()`, `priority()`, `session()`, `isOpen()` | Protocol, priority, owning session and openness. |
| `setCallbacks(StreamCallbacks)` | Set `onData`, `onWritable`, `onClosed`; earlier data is buffered. |
| `setReadEnabled(bool)` | Pause/resume receiving callbacks and apply backpressure. |
| `send(span<const uint8_t>)` | `Status`; accepts all bytes or none. |
| `close()` | Graceful stream end after accepted outgoing bytes. |
| `abort()` | Discard outstanding bytes and report StreamReset. |


## Value types and helpers {#values}

- `PeerId`: 32 bytes; `fromHex()`, `fromBytes()`, `toHex()`, `bytes()` and `isNull()`. Parsing returns
  `std::optional<PeerId>`. `toShortHex()` is for logs, never identity comparisons.
- `Result<T>`: `hasValue()`, boolean conversion, `value()`, `error()`, dereference and `valueOr()`.
  Check success before reading a value. `Status` is `Result<void>`; its default is success.
- `TransportError`: operation failures; `toString()` provides the symbolic name.
- `StreamPriority`: `Realtime`, `High`, `Normal`, `Background`.
- `Bytes.hpp`: `asBytes()` and `asStringView()` form non-owning views; the original storage must
  outlive the view. Send operations copy before returning; callback spans expire on callback return.

## Backend factories {#factories}

`<CyTransport/Loopback/LoopbackBackend.hpp>`, namespace `cytransport::loopback`:
`createLoopbackHub()`, `createLoopbackBackend(hub, localId, options)`, `makeLoopbackPeerId(label)`.
The label-derived ID is for tests, not cryptographic authentication.

`<CyTransport/Tls/TlsBackend.hpp>`, namespace `cytransport::tls`:
`createTlsBackend(options)`, `generateTlsIdentity(commonName)`, `peerIdOf(identity)`,
`peerIdFromCertificatePem(pem)` and `peerIdFromCertificateFile(file)` return `Result` values.
`TlsIdentity::fromSyncthingHome(home)` selects the certificate/key paths.
`TlsBackend::listeningAddress()` reports the chosen socket address.


## Implement a backend {#implement}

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

## Object relationships {#objects}

Use the text view to inspect each object and follow its reference link. Enter exploration only when you want to pan or zoom; ordinary scrolling remains available while reading.

```graph
{"id":"transport-objects","controls":"minimal","title":"Backend, session and stream","nodes":[{"id":"backend","title":"ITransportBackend","x":20,"y":30,"description":"Registers protocols and establishes peer sessions.","outputs":[{"id":"session","label":"session","type":"object"}],"link":"doc:api#backend"},{"id":"session","title":"IPeerSession","x":330,"y":30,"description":"An authenticated peer connection carrying streams and channel datagrams.","inputs":[{"id":"backend","label":"backend","type":"object"}],"outputs":[{"id":"stream","label":"stream","type":"object"}],"link":"doc:api#session"},{"id":"stream","title":"IStream","x":640,"y":30,"description":"An ordered byte stream with callbacks and all-or-nothing sends.","inputs":[{"id":"session","label":"session","type":"object"}],"link":"doc:api#stream"}],"links":[{"from":["backend","session"],"to":["session","backend"],"type":"object"},{"from":["session","stream"],"to":["stream","session"],"type":"object"}]}
```
