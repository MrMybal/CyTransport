---
id: loopback
title: Loopback backend
description: Use isolated in-memory peers without networking or external dependencies.
section: Guides
order: 40
revision: 2
parent: contract
previous: contract
next: tls
---

## Create local peers {#create}

`CyTransport::Loopback` connects backends that live in the same process. It needs no socket and no
TLS library, and it implements the whole contract, so a library tested on it relies only on what
the contract guarantees.

```cpp
#include <CyTransport/Loopback/LoopbackBackend.hpp>

using namespace cytransport;

auto hub = loopback::createLoopbackHub();                        // the in-memory "network"
auto alice = loopback::createLoopbackBackend(hub, loopback::makeLoopbackPeerId("alice"));
auto bob = loopback::createLoopbackBackend(hub, loopback::makeLoopbackPeerId("bob"));
bob->listen();                                                   // alice can now connect to bob's id
```

| `LoopbackOptions` | Default | Purpose |
| --- | --- | --- |
| `streamReceiveWindow` | 64 KiB | Bytes a stream buffers before the sender gets `BufferFull`. |
| `maxDatagramSize` | 1200 | Value of `maxDatagramSize()`. 0 simulates a stack without datagrams. |
| `datagramQueueCapacity` | 256 | Datagrams queued per session before new ones are dropped. |

Each backend runs its callbacks on one dispatch thread, which serves `Realtime` work before
`Background` work. The loopback delivers datagrams in order and drops them only when the queue is
full; it reports `ConnectionMode::Loopback` and no delay. It ignores the `address` and `timeout` of
`connect()`: peers are found by id on the hub.
