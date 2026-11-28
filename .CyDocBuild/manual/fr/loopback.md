---
id: loopback
title: Backend Loopback
description: Utiliser des pairs isolés en mémoire, sans réseau ni dépendance externe.
section: Guides
order: 40
sourceRevision: 2
parent: contract
previous: contract
next: tls
---

## Créer des pairs locaux {#create}

`CyTransport::Loopback` relie des backends qui vivent dans le même processus. Il ne demande ni
socket ni bibliothèque TLS et implémente tout le contrat : une bibliothèque testée dessus ne
s'appuie que sur ce que le contrat garantit.

```cpp
#include <CyTransport/Loopback/LoopbackBackend.hpp>

using namespace cytransport;

auto hub = loopback::createLoopbackHub();                        // le « réseau » en mémoire
auto alice = loopback::createLoopbackBackend(hub, loopback::makeLoopbackPeerId("alice"));
auto bob = loopback::createLoopbackBackend(hub, loopback::makeLoopbackPeerId("bob"));
bob->listen();                                                   // alice peut maintenant joindre l'identifiant de bob
```

| `LoopbackOptions` | Défaut | Rôle |
| --- | --- | --- |
| `streamReceiveWindow` | 64 Kio | Octets qu'un flux met en tampon avant que l'émetteur reçoive `BufferFull`. |
| `maxDatagramSize` | 1200 | Valeur de `maxDatagramSize()`. 0 simule une pile sans datagrammes. |
| `datagramQueueCapacity` | 256 | Datagrammes mis en file par session avant que les suivants soient perdus. |

Chaque backend exécute ses callbacks sur un thread de dispatch, qui sert le travail `Realtime` avant
le travail `Background`. Le loopback livre les datagrammes dans l'ordre et n'en perd que lorsque la
file est pleine ; il annonce `ConnectionMode::Loopback` et aucun délai. Il ignore `address` et
`timeout` de `connect()` : les pairs sont trouvés par identifiant sur le hub.
