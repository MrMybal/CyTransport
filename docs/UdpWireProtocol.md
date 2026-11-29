# CyTransport UDP wire protocol, version 1

This is what `CyTransport::Udp` sends on the network. Two implementations that follow it can talk
to each other; nothing else is needed from the library. All integers are big-endian unless stated
otherwise.

## Identity and cryptography

- **PeerId = the X25519 public key** of the backend's identity (32 bytes). The private key never
  leaves the backend.
- Sessions are established with **Noise_IK_25519_ChaChaPoly_BLAKE2s** (Noise revision 34), prologue
  `CyTransport-UDP/1`. The initiator must know the responder's static key, which is the PeerId it
  pins: a responder that does not hold the matching private key cannot read the initiation.
- After the handshake every packet is protected with ChaCha20-Poly1305 (RFC 8439). The nonce is
  32 zero bits followed by the packet number in little-endian order (the Noise convention); the
  additional data is the 13-byte packet header. A packet number is never reused, so a nonce never
  repeats; a replay window of 4096 packet numbers discards duplicates and replays, and only an
  authenticated packet moves it.
- `mac1`, `mac2` and the cookie follow WireGuard: `MAC(key, data)` is keyed BLAKE2s with a 16-byte
  output; `mac1` is keyed with `BLAKE2s("mac1----" || static key of the receiver)`, the cookie
  reply is encrypted with `BLAKE2s("cookie--" || static key of the responder)`.

`UdpSecurity::PlaintextLanOnly` replaces the Noise messages by the sender's static key in clear and
the data packets by type 5 without encryption or tag. It authenticates nothing and is only accepted
between loopback or private (RFC 1918, link-local, unique-local) addresses.

## Packets

The first byte of every UDP payload is its type.

| Type | Name        | Layout                                                                                     |
|------|-------------|--------------------------------------------------------------------------------------------|
| 1    | Initiation  | type, version (1), mode (1 Noise IK, 2 plaintext), 0, sender index (4), Noise message 1, mac1 (16), mac2 (16) |
| 2    | Response    | type, version, mode, 0, sender index (4), receiver index (4), Noise message 2, mac1 (16)    |
| 3    | CookieReply | type, version, 0, 0, receiver index (4), nonce (12), encrypted cookie (16 + 16)            |
| 4    | Data        | type, receiver index (4), packet number (8), encrypted frames, tag (16)                    |
| 5    | PlainData   | type, receiver index (4), packet number (8), frames                                        |
| 6    | Reject      | type, version, reason (1), 0, receiver index (4)                                           |
| 7    | Punch       | type, version, 0 (6): opens a NAT mapping toward a peer, ignored on arrival                |

Indices are random 32-bit numbers chosen by each side for the session; a packet carries the index
its receiver chose, so a peer may change address (NAT rebinding, roaming) without breaking the
session. Unknown or malformed packets are dropped silently.

The handshake payload, the same in both messages, is: timestamp (8, nanoseconds since 1970),
stream receive window (4), largest UDP payload accepted (2), largest datagram accepted (2).

## Session establishment

1. The initiator sends an `Initiation` and repeats it, unchanged, every 250 ms then doubling up to
   2 s, until it gets an answer or its connect timeout expires.
2. The responder checks `mac1` first: a wrong one means the initiator pinned another identity, and
   is answered `Reject(unknown identity)`. A responder that does not listen answers
   `Reject(not listening)`; a version or security mode it does not speak is answered `Reject`
   too.
3. **Stateless cookie.** When cookies are required (the default), a responder that finds no valid
   `mac2` answers a `CookieReply` and keeps no state. The cookie is `MAC(secret, address of the
   initiator)` with a secret that rotates every two minutes; it reaches only the real owner of the
   source address, and is encrypted with `mac1` as additional data, so only the initiator of that
   very message can use it. The initiator sends its initiation again with `mac2 = MAC(cookie,
   message up to mac2)`. Spoofed packets therefore cost the responder one MAC and no memory.
4. The responder processes Noise message 1, which reveals the initiator's static key (its PeerId).
   The timestamp must be greater than that of the last initiation it accepted from that PeerId
   (replay protection); an initiation identical to the last accepted one gets the same response
   again (the first response was lost).
5. The responder decides whether it keeps the session (see below), then answers `Response`, or
   `Reject(duplicate)`. It exposes the session to its application at once.
6. The initiator verifies `mac1` and Noise message 2, which proves the responder holds the pinned
   key, and exposes the session. It sends a `Ping` at once: it confirms the keys and measures the
   round-trip time.

A connection to oneself is refused; so is the null PeerId, as pinning is mandatory.

### Concurrent connections

As over TLS, of two sessions between the same peers the one **initiated by the peer with the
smaller PeerId** is preferred:

- a responder with its own attempt under way and the smaller PeerId refuses the incoming
  initiation with `Reject(duplicate)`;
- a side with an established preferred session refuses a non-preferred initiation whose timestamp
  is not later than the peer's handshake timestamp for that session (the initiation crossed it);
  a later one means the peer lost the session (restart, timeout) and replaces it at once;
- otherwise the newcomer replaces any older session with the peer.

An initiator refused with `duplicate` sends its initiation again 500 ms later, unless the preferred
session has been established meanwhile: the preferred attempt may fail (the initiator does not
listen, or the peer has a wrong address for it).

## Frames

Data packets carry a sequence of frames, at most the session's packet size in total: the smaller
of the two `largest UDP payload` values (1232 by default) minus the 13-byte header and the tag.

| Type | Name      | Payload                                                                    | Ack-eliciting |
|------|-----------|----------------------------------------------------------------------------|---------------|
| 0x01 | Ping      | none                                                                       | yes           |
| 0x02 | Ack       | largest packet number (8), ack delay in µs (4), bitmap (8)                 | no            |
| 0x03 | Stream    | stream id (4), offset (8), length (2), bytes                               | yes           |
| 0x04 | StreamFin | same; the stream ends after these bytes                                    | yes           |
| 0x05 | Reset     | stream id (4), code (1): 1 aborted, 2 protocol not supported, 3 protocol error | yes       |
| 0x06 | Credit    | stream id (4), bytes the receiving application consumed, in total (8)     | yes           |
| 0x07 | Datagram  | channel (1), payload up to the end of the packet                          | yes           |
| 0x08 | Close     | reason (1): 0 closed, 1 shutting down, 2 protocol error, 3 timeout        | no            |
| 0x09 | Fragment  | channel (1), datagram id (2), index (1), count (1), part, to the end      | yes           |
| 0x0A | Relay     | peer (32), a whole packet, to the end                                     | yes           |
| 0x0B | Introduce | peer (32)                                                                 | yes           |
| 0x0C | Introduction | peer (32), role (1), status (1), endpoint (19)                         | yes           |

Frames 0x09 to 0x0C run to the end of their packet and are never retransmitted. An endpoint is
written as family (1: 4 or 6), address (16, IPv4 in the first 4 bytes) and port (2).

An unknown frame type or a malformed frame is a protocol error: the receiver closes the session with
`Close(protocol error)`.

## Acknowledgements and loss recovery

- Packet numbers start at 0 and increase by one for every packet sent, whatever it carries.
- An `Ack` names the largest packet number received and, in its 64-bit bitmap, which of the 64
  numbers below it were received (bit *i* set: `largest − 1 − i` was received). The ack delay is
  how long the receiver held the largest before acknowledging it.
- A receiver acknowledges every second ack-eliciting packet at once, any packet that arrives out of
  order at once, otherwise within 5 ms; and at once when 32 packets arrived since its last `Ack`, so
  that the bitmap always covers them.
- The sender declares a packet lost when a packet sent 3 numbers later is acknowledged, or when it
  is older than `9/8 × max(srtt, latest rtt) + rttvar` and a later one is acknowledged. A probe
  timeout, `srtt + max(4 × rttvar, 1 ms) + 5 ms` doubled on each expiry (RFC 6298 smoothing of the
  samples), recovers from the loss of the last packets: the oldest outstanding data is sent again
  with a `Ping`. Three probe timeouts in a row are persistent congestion.
- **Lost stream bytes are sent again in new packets**; `Reset` and `Credit` frames are repeated
  until acknowledged. Datagrams, `Ack`, `Ping` and `Close` are never retransmitted.

## Streams

- The initiator opens odd stream ids (1, 3, 5, ...), the responder even ones. Ids increase and are
  never reused. The first frames of several streams may arrive in any order; a receiver awaits up
  to 65536 lower ids skipped by a higher one.
- Every stream starts with an opening prefix in its own byte sequence: priority (1: 0 Realtime,
  1 High, 2 Normal, 3 Background), protocol id length (1), protocol id. The receiver hands the
  stream to the handler of that protocol id, or answers `Reset(protocol not supported)`.
- **Flow control.** A sender may have at most the peer's window in flight on a stream: bytes the
  application wrote minus bytes the peer's application consumed (its last `Credit`). One write is
  never split by the window, so a stream may overshoot it by one write; a peer that exceeds the
  window by more than 64 MiB commits a protocol error. Credits are sent once an eighth of the
  window is consumed, and ride along with any other packet before that. A receiver accepts bytes up
  to what its application consumed plus its window plus that margin.
- `StreamFin` ends the stream gracefully, after the last byte. There is no half-close: once a side
  has sent or received the end of a stream, it sends nothing more on it and ignores what still
  arrives for it.
- `Reset` ends the stream at once; data still in flight is discarded.

## Priorities and datagrams

- Each packet is filled with acknowledgements first, then control frames (`Reset`, `Credit`,
  `Ping`), then stream data in strict priority order: a class gets room only when the more urgent
  classes have nothing to send; streams of the same class take turns. Lost bytes of a stream are
  sent before its new bytes.
- **Datagrams** are each sent in a packet of their own as soon as the application hands them over,
  before any stream data, and are not held back by the congestion window or the pacer: a lost or
  delayed stream packet never delays a datagram (no head-of-line blocking). They are not
  retransmitted; a receiver drops one larger than its announced limit.

## Fragmented datagrams

A datagram larger than one packet's `Datagram` frame is cut into at most 255 `Fragment` frames, each
in a packet of its own, sent back to back. They share a datagram id (16 bits, increasing per
session) and carry their index and the count. The receiver delivers the datagram once every
fragment has arrived, keeps at most 64 datagrams in reassembly and drops one that is not complete
after 2 s. A lost fragment loses its datagram; duplicated fragments are ignored. The session's
datagram limit (at most 65535 bytes) does not depend on the packet size.

## Rendezvous, hole punching and relay

A rendezvous server is an ordinary peer that introduces and relays for the peers that have a
session with it. Clients keep that session open (it is their registration, and its keep-alives keep
their NAT mappings alive).

1. A client that wants peer B sends `Introduce(B)` to the server, repeated every 500 ms.
2. The server answers `Introduction(B, role answer, found, endpoint of B)`: the public address B's
   session with the server comes from, or `found = 0` when B has no session with it (the attempt
   then fails). When B is found, the server also sends B `Introduction(A, role request, 1, endpoint
   of A)`.
3. B accepts handshakes from A for 30 s even when it does not listen, and sends three `Punch`
   packets toward A's endpoint from the socket it talks to the server from, which opens its NAT
   for A.
4. A starts an ordinary handshake toward B's endpoint, from the socket it talks to the server
   from. A peer that does not listen and has a rendezvous server ignores (rather than rejects) an
   initiation it was not introduced to: the introduction may still be on its way.
5. When the handshake has not completed after `holePunchTimeout` (1.5 s by default), or when the
   client's relay policy says so, A starts a new handshake through the server instead.

**Relay.** A client wraps a packet for peer P in `Relay(P, packet)` sent to the server; the server
forwards it to P as `Relay(sender, packet)`, only between peers that have a session with it, and
never over a relayed session. The inner packets are the ordinary end-to-end ones (handshake and
data): the server can neither read nor modify them. Relayed inner packets are smaller, by the
`Relay` header and the outer packet header, so a relayed handshake announces that smaller packet
size; the datagram limit is unchanged thanks to fragmentation. Initiations that arrive relayed skip
the cookie, as the server has authenticated their sender. A session follows its peer's newest
packet, so it moves to a direct path if the peer starts using one.

## Congestion control and pacing

Stream data is limited by a congestion window and paced. The sender estimates the bottleneck
bandwidth as the maximum delivery rate over the last ten round trips and the minimum RTT from the
acknowledgements (the handshake only seeds the smoothed RTT: it includes the peer's public-key
computations). The window starts at 10 packets; it is then twice the bandwidth-delay product
(2.885 times during the start-up phase, which ends when the bandwidth estimate stops growing by
25 % for three rounds), and stream packets are paced at the estimated bandwidth with a gain cycle
of 1.25, 0.75, then 1 for six round trips. When the minimum RTT has not been seen again for 2.5 s,
the window drops to half the bandwidth-delay product for 200 ms (ProbeRTT): the bottleneck queue
empties for every flow that shares it and they all measure the real minimum RTT, without which a
flow that measured it with a queue in place would keep a larger share. Random loss does not reduce
the window; persistent congestion resets the estimate to a window of four packets. Datagrams count
in the bytes in flight but are never held back.

## Liveness and closing

- A side that has received nothing for its keep-alive interval (10 s by default) sends a `Ping`.
  Every acknowledgement feeds `LinkMetrics::rttMs` (smoothed RTT) and `jitterMs` (RTT variation).
- A side that receives nothing for its idle timeout (30 s by default) closes the session with
  `Close(timeout)`.
- `Close` announces that the sender has dropped the session; it is sent twice, and once more to any
  data packet that still arrives within one second. Anything still queued on either side is
  discarded.
