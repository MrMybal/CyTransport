---
id: overview
title: CyTransport
description: Choose the contract, a backend and an integration path.
section: Manual
order: 0
revision: 1
---

CyTransport is the C++20 transport contract of the CyLink ecosystem. Write application
protocols against three interfaces, then select an in-memory or network backend in the application.
The contract is header-only and uses the standard library alone.

## Choose your starting point {#start}

- [Build and integrate](doc:build): CMake targets, optional TLS and installed packages.
- [Connect two peers](doc:quickstart): protocol handlers, sessions, streams and datagrams.
- [Understand the contract](doc:contract): callbacks, ownership, backpressure and closing.
- [Use Loopback](doc:loopback) for local wiring and application protocol tests.
- [Use TLS over TCP](doc:tls) for authenticated communication with reachable peers.
- [Look up the public API](doc:api) and [resolve common problems](doc:troubleshooting).

## Layers {#layers}

```diagram
{"type":"flow","title":"Select a backend beneath the same transport contract","nodes":[{"id":"app","label":"Application protocols","x":0,"y":0},{"id":"contract","label":"CyTransport contract","x":240,"y":0},{"id":"backend","label":"Loopback or TLS / TCP","x":480,"y":0}],"edges":[{"from":"app","to":"contract"},{"from":"contract","to":"backend"}]}
```

| Target | Purpose | Dependencies |
| --- | --- | --- |
| `CyTransport::CyTransport` | Header-only public contract | C++20 standard library |
| `CyTransport::Loopback` | Two or more peers in one process | Contract, threads |
| `CyTransport::Tls` | TLS 1.3 over TCP, optional | Contract, OpenSSL 3, threads |

QUIC and Syncthing tunnel backends are separate projects. Reusing a Syncthing certificate gives
the TLS backend the same identity; it does not speak Syncthing's network protocol.

## Version and scope {#version}

This manual describes **0.1.1, in development**. Interfaces may change between minor versions.
The project is distributed under the [MIT license](doc:license). The backend-specific limitations
are described in their respective pages.
