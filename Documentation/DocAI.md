# CyTransport: guide for coding assistants

CyTransport 0.1.1 is a C++20 transport contract, an in-memory Loopback backend and an optional
OpenSSL 3 TLS 1.3 over TCP backend. Read the public headers before changing an API. The contract
target must remain independent of the backends and external libraries.

## Project map

- `README.md` and `README.fr.md`: concise English/French introduction and real build commands.
- `VERSION.md` and `VERSION.fr.md`: source version, changes and known limitations.
- `include/CyTransport/`: public interfaces, types, byte views and Result.
- `include/CyTransport/Loopback/`, `src/loopback/`: in-memory backend.
- `include/CyTransport/Tls/`, `src/tls/`: optional TLS backend; certificate fingerprint pinning.
- `src/common/`: shared dispatcher.
- `tests/`: contract, Loopback and TLS tests; `tests/package/` checks installed CMake exports.
- `docs/TlsWireProtocol.md`: existing wire specification; preserve its public path.
- `Documentation/Documentation.html`: generated human reader; ship the entire directory.
- `.CyDocBuild/README.md`: documentation generation and English/French authoring rules.

## Build the C++ library

Use `cmake --preset dev`, `cmake --build --preset dev`, and `ctest --preset dev`.
TLS is off by default. Enable `CYTRANSPORT_BUILD_TLS` and provide an installed OpenSSL 3 through
CMake discovery. Configuration must not download dependencies. Build with warnings as errors and
exercise the relevant contract/backend and installed-package tests when changing code.

## Build with this library

Include `<CyTransport/CyTransport.hpp>` and link `CyTransport::CyTransport` for the contract.
Applications select `CyTransport::Loopback` or `CyTransport::Tls`. Read the human API and contract
pages before writing callbacks. Calls are thread-safe, callbacks of one session are serialized,
and stream sends are all-or-nothing with BufferFull/onWritable backpressure.

## Documentation

Author only public usage and API explanations in `.CyDocBuild/manual/en` and `manual/fr`.
The English source and complete French edition share stable IDs and anchors. Rebuild with the
official CyDoc 0.2.0 toolchain, pinned to `9837f81`, as described in `.CyDocBuild/README.md`.
Parents define the tree; previous/next define the reading path. Keep their destinations and
all existing heading/code/media IDs consistent across translations. Do not edit generated
data/bundles, publish implementation listings, or put agent instructions and verification reports
inside the human manual. Keep this guide separate from navigation and search.

## Delivery

The project license is MIT; preserve the existing copyright. Keep third-party notices distinct.
Use the repository's GitHub noreply identity for public commits and omit AI coauthor trailers.
Never add or run GitHub Actions workflows for this project without an explicit later request.
Inspect the actual diff and run Gitleaks before publishing. Keep local identities, credentials,
build products, test evidence and internal notes out of published files.
