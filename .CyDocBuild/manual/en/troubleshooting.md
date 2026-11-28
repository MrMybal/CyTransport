---
id: troubleshooting
title: Troubleshooting
description: Start from a symptom, check its cause and confirm the remedy.
section: Support
order: 70
revision: 2
previous: api
next: license
---

Find the symptom below, perform its check, then confirm the expected result after the remedy. Keep the immediate API status distinct from an asynchronous callback error.

## Connection does not start {#connection}

**Check.** Check the immediate `Status` from `connect()`. `InvalidArgument` or `ShuttingDown` means the attempt did not start and no callback will follow. After success, inspect the callback result: `PeerUnreachable` concerns the address/listener; `AuthenticationFailed` concerns the handshake or expected fingerprint; `Timeout` concerns reachability and time limits.

**Remedy.** For TLS, supply a non-null expected PeerId, a reachable address and a matching certificate/key pair. Compare the full fingerprint, not `toShortHex()`. Keep callback state alive until completion. See [TLS identity](doc:tls#identity).

**Expected result.** A successful immediate status is followed by exactly one callback containing a session or an explicit error. A failed immediate status has no callback.

## A stream is refused or stops accepting writes {#stream}

**Check.** Distinguish `ProtocolNotSupported` in `onClosed` from `BufferFull` returned by `send()`. Check the receiver's protocol ID, installed callbacks and read-enabled state.

**Remedy.** Register the same valid protocol ID before opening its stream. On `BufferFull`, retain the entire refused chunk and retry from `onWritable`; never spin or block a callback. Resume a paused receiver when it can consume data and use bounded chunks. See [flow control](doc:contract#backpressure).

**Expected result.** The receiver gets the stream and its bytes. After a full-buffer episode, either `onWritable` permits a retry or `onClosed` reports termination.

## Datagram or final message is missing {#delivery}

**Check.** Check the agreed channel, its receiver handler and `maxDatagramSize()`. Zero means unsupported. A full queue may drop a datagram despite a successful send status. TLS datagrams also share TCP head-of-line blocking.

**Remedy.** Install the channel handler before sending and keep the payload within the announced limit. For an important final stream message, exchange an application acknowledgement or finish the stream before closing its session; session close and shutdown discard queued data.

**Expected result.** A reliable transfer is complete when the application protocol confirms it. Datagram send success alone never proves arrival.

## Shutdown or reconnection is delayed {#shutdown}

**Check.** Identify callbacks that block, an outstanding system DNS lookup, or a preferred stale TLS session whose idle timeout has not expired.

**Remedy.** Keep callbacks short and nonblocking. Application-thread shutdown waits for their return; a TLS system lookup may also delay it. Manage reconnect attempts at application level and allow the stale session to reach its idle timeout. See [TLS limits](doc:tls#limits).

**Expected result.** Shutdown returns after callbacks complete. A reconnect produces a new session once the peer can accept it; an old closed handle never becomes connected again.

## OpenSSL is not found {#openssl}

**Check.** Check that `CYTRANSPORT_BUILD_TLS=ON` and that OpenSSL 3 is installed for the selected architecture, compiler and runtime.

**Remedy.** Provide the installation prefix through `OPENSSL_ROOT_DIR`, `CMAKE_PREFIX_PATH` or a vcpkg toolchain. Use a separate build directory after changing toolchains. CMake does not download dependencies. See [enable TLS](doc:build#tls-build).

**Expected result.** Configuration discovers OpenSSL 3 and generates the TLS target; the matching libraries are available when the application links.
