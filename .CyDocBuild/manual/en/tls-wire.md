---
id: tls-wire
title: TLS wire protocol
description: Implement the version 1 frame format and connection rules.
section: Guides
order: 1
revision: 2
parent: tls
previous: tls
next: api
---

This is what `CyTransport::Tls` sends on the network. Two implementations that follow it can talk
to each other; nothing else is needed from the library.

## Connection and identity {#connection-identity}

- One TCP connection carries one session. TLS 1.3 only, ALPN `cytransport/1`.
- Both sides present an X.509 certificate (mutual authentication). Certificates are not chained to
  an authority: the TLS 1.3 handshake proves possession of the private key, and identity comes from
  the certificate itself.
- **PeerId = SHA-256 of the certificate in DER form.** This is the Syncthing Device ID; the
  Syncthing text form is the base32 of these 32 bytes with Luhn check characters.
- The side that opens the TCP connection is the *initiator*, the other the *acceptor*. The initiator
  checks that the acceptor's PeerId is the one it asked for. A PeerId equal to the local one is
  refused (connection to self).
- Session tickets and resumption are disabled.

## Frames {#frames}

Everything after the handshake is a sequence of frames inside the TLS stream:

```
+--------+--------------+------------------+-------------------+
| type   | id           | length           | payload           |
| 1 byte | 4 bytes (BE) | 4 bytes (BE)     | `length` bytes    |
+--------+--------------+------------------+-------------------+
```

A frame longer than 1 MiB is a protocol error. Unknown frame types are a protocol error. A protocol
error closes the connection.

| Type | Name     | id                  | Payload                                                         |
|------|----------|---------------------|-----------------------------------------------------------------|
| 1    | Hello    | 0                   | version (1) = 1, stream receive window (4), max datagram (4)    |
| 2    | Open     | stream id           | priority (1): 0 Realtime, 1 High, 2 Normal, 3 Background; protocol id (1 to 255 printable ASCII bytes) |
| 3    | Data     | stream id           | stream bytes, at most 16 KiB per frame                          |
| 4    | Credit   | stream id           | byte count (4) the receiver has consumed                        |
| 5    | Close    | stream id           | empty: graceful end, after the last Data frame                  |
| 6    | Reset    | stream id           | reason (1): 1 aborted, 2 protocol not supported, 3 protocol error |
| 7    | Datagram | channel (0 to 255)  | datagram payload                                                |
| 8    | Ping     | 0                   | opaque (8)                                                      |
| 9    | Pong     | 0                   | the 8 bytes of the Ping                                         |
| 10   | GoAway   | 0                   | reason (1): 0 closed, 1 duplicate, 2 shutting down, 3 protocol error |

## Session establishment {#session-establishment}

1. After the TLS handshake the initiator sends `Hello`.
2. The acceptor decides whether it keeps the connection (see below), then answers `Hello`, or
   `GoAway(duplicate)` and closes.
3. Each side considers the session established when it has received the other's `Hello`. No other
   frame may precede `Hello`.

`Hello` announces the receive window the sender grants to every stream, and the largest datagram it
accepts. A session's datagram limit is the smaller of the two; 0 disables datagrams.

### Concurrent connections {#concurrent-connections}

Two peers may connect to each other at the same time. Of two connections between the same peers,
the one **opened by the peer with the smaller PeerId** (byte-wise comparison) is *preferred*:

- an acceptor that has its own connection attempt to the same peer under way, and has the smaller
  PeerId, refuses the incoming connection with `GoAway(duplicate)`: its own attempt is the
  preferred one;
- a side that already has an established, preferred session with the peer refuses a new connection
  that is not preferred;
- otherwise the new connection is kept and replaces any older session with the peer, which is how a
  peer reconnects after losing its side of a connection.

An initiator that receives `GoAway(duplicate)` waits for the preferred connection from the peer.

## Streams {#streams}

- The initiator opens odd stream ids (1, 3, 5, ...), the acceptor even ones (2, 4, ...). Ids
  increase and are never reused.
- `Open` creates the stream on the receiver, which hands it to the handler of its protocol id or
  answers `Reset(protocol not supported)`. Data may follow `Open` immediately.
- **Flow control.** A sender may have at most the peer's window in flight on a stream: bytes sent
  minus bytes credited. As one write is never split by the window, a stream may overshoot it by
  one write. The receiver returns `Credit` as the application consumes data; a paused reader
  returns nothing, which stops the sender.
- `Close` ends the stream gracefully: the receiver delivers what it has, then reports the end.
  There is no half-close: after sending or receiving `Close`, a side sends nothing more on the
  stream and ignores what still arrives for it.
- `Reset` ends the stream at once; data still in flight is discarded.

## Datagrams {#datagrams}

`Datagram` frames keep their boundaries and are delivered to the handler of their channel, or
dropped when the channel has none. They travel inside the TCP stream, so they are not lost on the
wire, but either side may drop them when its queue is full, and they are subject to head-of-line
blocking. A datagram larger than the receiver's announced limit is dropped.

## Priorities {#priorities}

Outgoing frames are queued per class: control (`Hello`, `Open`, `Credit`, `Reset`, `Ping`, `Pong`,
`GoAway`), then Realtime (Realtime streams and datagrams), High, Normal, Background. The sender always
takes whole frames from the most urgent non-empty class. `Close` travels in its stream's class, so
that it follows the stream's data.

## Liveness and closing {#liveness-closing}

- Each side sends `Ping` periodically (every 10 s by default) and on establishment; the peer answers
  `Pong` with the same bytes. The round trip feeds `LinkMetrics::rttMs`.
- A side that receives nothing for its idle timeout (30 s by default) closes the session.
- `GoAway` announces that the sender is closing the connection; it then sends a TLS close_notify
  and closes the socket. Anything still queued on either side is discarded.
