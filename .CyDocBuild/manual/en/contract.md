---
id: contract
title: Transport contract
description: Understand errors, callback serialization, ownership and backpressure.
section: Guides
order: 30
revision: 2
previous: quickstart#example
next: loopback
---

The headers document every method. The rules below hold for every backend.

## Errors {#errors}

No interface reports failure through an exception. Synchronous operations return
`Result<T>` or `Status` (a value or a `TransportError`); asynchronous outcomes reach a callback.

## Threads {#threads}

Every method of the three interfaces is thread-safe and may be called from inside a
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

## Lifetime {#lifetime}

Sessions and streams are `std::shared_ptr`. The backend keeps them alive while they
are connected or open; a handle kept longer stays valid and its methods return `Disconnected` or
`StreamClosed`. Callbacks should capture `std::weak_ptr`: a stream owns its callbacks, so a strong
capture forms a cycle that lasts until the stream closes. Observers are registered as
`std::weak_ptr` and unsubscribe by being destroyed. Once `ITransportBackend::shutdown()` has
returned on an application thread, no callback runs any more.

## Backpressure {#backpressure}

`IStream::send()` is all-or-nothing and copies the bytes into the send buffer,
which is the only copy the contract requires. When the buffer is full it returns `BufferFull`,
accepts nothing, and `onWritable` signals when to retry. A receiver that cannot keep up calls
`setReadEnabled(false)`: its buffer fills and the sender is pushed back.

## Datagrams {#datagrams}

`sendDatagram(channelId, payload)` is unreliable and unordered. A dropped datagram is
still reported as sent and shows up in `LinkMetrics::packetLossRatio`. Each channel has its own
handler, so several libraries share a session without interfering. `maxDatagramSize() == 0` means
the session carries no datagrams and `sendDatagram` returns `NotSupported`.

## Priorities {#priorities}

`StreamPriority` (`Realtime`, `High`, `Normal`, `Background`) is chosen by the side
that opens the stream and visible on both ends. A backend serves the more urgent class first when
its stack allows it; the value is a hint, not a reservation.

## Closing {#closing}

`IStream::close()` is graceful: accepted bytes are delivered, then the peer receives
`onClosed(None)`. `IStream::abort()` discards pending data and both sides receive
`onClosed(StreamReset)`. `IPeerSession::close()` and `shutdown()` are abrupt: data not yet delivered
is discarded and every stream receives `onClosed(Disconnected)`.

## Send in bounded chunks {#chunks}

The send buffer uses a high-water mark. A single write is accepted whole when the buffer is below
that mark, so a large write can overshoot it. Send large payloads in chunks of tens of kilobytes
and keep unaccepted chunks until `onWritable`. Never interpret success as remote application
acknowledgement; add an acknowledgement to the application protocol when required.

## Trace one write {#send-flow}

```diagram
{"type":"sequence","title":"Accepted data and backpressure","description":"BufferFull accepts no bytes. Keep the same chunk until onWritable; successful send is not an application acknowledgement.","actors":[{"id":"app","label":"Application"},{"id":"stream","label":"IStream"},{"id":"peer","label":"Receiver"}],"messages":[{"from":"app","to":"stream","label":"send(chunk)"},{"from":"stream","to":"app","label":"BufferFull","reply":true},{"from":"stream","to":"app","label":"onWritable"},{"from":"app","to":"stream","label":"send(same chunk)"},{"from":"stream","to":"peer","label":"onData(bytes)"}]}
```
