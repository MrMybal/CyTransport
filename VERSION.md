# CyTransport version notes

[English](VERSION.md) · [Français](VERSION.fr.md)

## 0.1.1 — In development

This is a source version, not a published stable binary release. Interfaces may change between
minor versions. The project license is MIT.

### Changes

- Added the optional `CyTransport::Tls` backend using OpenSSL 3, TLS 1.3 and TCP.
- Added certificate fingerprint pinning, identity generation and Syncthing identity loading.
- Added framed multiplexing, flow-control credits, per-channel datagrams and keep-alives.
- Shared the dispatcher between the Loopback and TLS implementations.
- Added TLS identity examples, TLS tests and installed-package component integration.
- Made `Result<T>` constant-expression access compatible with GCC 13.
- Added a bilingual offline manual and standardized the English/French README structure.

### Platform scope

| Platform / toolchain | Contract and Loopback | TLS backend |
| --- | --- | --- |
| Windows x64, MSVC 19.40 and clang-cl 19 | Static and shared builds supported | MSVC static/shared and clang-cl builds covered with OpenSSL 3.5.2 |
| Linux x64, GCC 13.3 and Clang 18 | Static/shared contract and Loopback coverage | Not yet compiled on Linux |
| Android NDK r25b/r27c, arm64-v8a and armeabi-v7a | Compilation coverage; no on-device execution | Syntax coverage only; requires an Android OpenSSL build for linking |
| macOS, AppleClang | Intended target, not yet compiled | Not yet compiled |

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
- After a network failure, a peer that reconnects is refused until the stale session on the other
  side times out (`idleTimeout`), when that stale session is the preferred one.
- A host name resolution in progress delays `shutdown()` until the system resolver returns.

### Report a problem

Use the [issue tracker](https://github.com/MrMybal/CyTransport/issues) with the compiler, platform,
selected backend and a minimal reproduction. The limitations above describe current behavior
and scope; they are not a claim that every bug has been identified.

## 0.1.0 — Initial source version

- Header-only C++20 contract: peer identities, errors, byte views, sessions and streams.
- In-memory Loopback backend with flow control, channel datagrams and priorities.
- CMake package exports, unit tests and a complete Loopback demonstration.
