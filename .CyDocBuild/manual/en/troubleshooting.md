---
id: troubleshooting
title: Troubleshooting
description: Diagnose connection errors, backpressure, delivery and teardown.
section: Manual
order: 70
revision: 1
parent: overview
---

## Connection does not start {#connection}

Check the immediate `Status` from `connect()`. `InvalidArgument` and `ShuttingDown` mean no callback
will follow. After success, keep the callback's captured state alive until its single completion.
For TLS, provide a non-null expected PeerId, a reachable address and a certificate/key pair that matches.

`PeerUnreachable` points to the address, listener or network path. `AuthenticationFailed` points
to the identity handshake or fingerprint pinning. Check the full expected certificate fingerprint,
not its shortened log form. `Timeout` requires checking peer responsiveness and configured timeouts.

## A stream is refused or stops accepting writes {#stream}

Register the same valid protocol ID at the receiving backend before opening the stream.
`ProtocolNotSupported` is delivered asynchronously through `onClosed` when the receiver has no handler.

For `BufferFull`, retain the entire refused chunk and retry from `onWritable`. Do not spin or
block a backend callback while waiting. If the receiver called `setReadEnabled(false)`, resume
reading when the application can consume the buffered data. Send large transfers in bounded chunks.

## Datagram or final message is missing {#delivery}

Install a handler on the agreed channel and respect `maxDatagramSize()`. Zero means datagrams are
unsupported. A full queue can drop datagrams despite successful send status. With TLS, datagrams
also share TCP's ordering and head-of-line blocking.

Session close and backend shutdown discard queued data. For an important final message, exchange
an application acknowledgement or finish its stream before ending the session.

## Shutdown or reconnection is delayed {#shutdown}

Keep callbacks short and nonblocking. Application-thread shutdown waits for callbacks to finish.
TLS host name resolution uses the system resolver and may delay teardown while a lookup runs.
A stale preferred TLS session may remain until its idle timeout; reconnection is application-managed.

## OpenSSL is not found {#openssl}

Enable `CYTRANSPORT_BUILD_TLS`, install OpenSSL 3 for the selected architecture and runtime, and
configure its prefix through `OPENSSL_ROOT_DIR`, `CMAKE_PREFIX_PATH` or a vcpkg toolchain.
Use a fresh build directory after changing toolchains. Configuration does not fetch dependencies.
