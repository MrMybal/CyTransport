---
id: overview
title: CyTransport
description: Choose the contract, a backend and an integration path.
section: Start here
order: 0
revision: 3
previous:
next: build
---

CyTransport is a C++20 library for application developers who need one transport API
across local tests and network communication. Your protocols depend on a backend, a peer session
and byte streams. The application chooses which backend implements them.

The header-only contract uses the standard library alone. Choose Loopback for in-process tests,
encrypted UDP for real-time communication, or optional TLS 1.3 over TCP with OpenSSL 3. Message
channels add per-channel delivery modes over any backend; Loopback and UDP also support network simulation.

## Choose your starting point {#start}

- [Build and integrate](doc:build): CMake targets, optional TLS and installed packages.
- [Run the first exchange](doc:quickstart#example): a short Loopback tutorial, then application wiring.
- [Understand the contract](doc:contract): callbacks, ownership, backpressure and closing.
- [Use Loopback](doc:loopback) for local wiring and application protocol tests.
- [Use TLS over TCP](doc:tls) for authenticated communication with reachable peers.
- [Collect debug traces](doc:build#debug) from the application and its backends with CyInsightLib.
- [Look up the public API](doc:api) and [resolve common problems](doc:troubleshooting).

## Layers {#layers}

```diagram
{"type":"flow","title":"Select a backend beneath the same transport contract","nodes":[{"id":"app","label":"Application protocols","x":0,"y":0},{"id":"contract","label":"CyTransport contract","x":240,"y":0},{"id":"backend","label":"Loopback / UDP / TLS","x":480,"y":0}],"edges":[{"from":"app","to":"contract"},{"from":"contract","to":"backend"}],"description":"Application protocols use the same contract. The application supplies an in-memory, UDP or TLS backend."}
```

| Target | Purpose | Dependencies |
| --- | --- | --- |
| `CyTransport::CyTransport` | Header-only public contract | C++20 standard library |
| `CyTransport::Loopback` | Two or more peers in one process | Contract, threads |
| `CyTransport::Udp` | Encrypted real-time UDP, NAT traversal and relay | Contract, threads, system sockets |
| `CyTransport::Channels` | Per-channel delivery modes over any backend | Contract |
| `CyTransport::Tls` | TLS 1.3 over TCP, optional | Contract, OpenSSL 3, threads |

QUIC and Syncthing tunnel backends are separate projects. Reusing a Syncthing certificate gives
the TLS backend the same identity; it does not speak Syncthing's network protocol.

## Version and scope {#version}

This manual describes **0.1.2, in development**. Interfaces may change between minor versions.
The project is distributed under the [MIT license](doc:license). The backend-specific limitations
are described in their respective pages.

```callout
{"type":"tip","title":"Follow a learning path","body":"Start with [build and integration](doc:build), then [run the Loopback tutorial](doc:quickstart#example) before reading the callback contract. The Previous/Next links follow this route; the tree remains available for direct reference. Search can jump to the relevant heading inside a long page."}
```
