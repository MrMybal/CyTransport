---
id: quickstart
title: Connecter deux pairs
description: Enregistrer un protocole, ouvrir un flux et échanger des datagrammes.
section: Manuel
order: 20
sourceRevision: 1
parent: overview
---

## Connexion à l’application {#wiring}

Une bibliothèque reçoit un `ITransportBackend` de l'application et n'apprend jamais lequel c'est.

```cpp
#include <CyTransport/CyTransport.hpp>

using namespace cytransport;

// Côté qui accepte : un gestionnaire par identifiant de protocole.
backend->registerProtocolHandler("cyptchat/1.0",
    [](const std::shared_ptr<IPeerSession> &session, const std::shared_ptr<IStream> &stream) {
        StreamCallbacks callbacks;
        callbacks.onData = [](std::span<const std::uint8_t> data) { /* analyser ; copier ce qui doit survivre à l'appel */ };
        callbacks.onClosed = [](TransportError reason) { /* toujours le dernier callback */ };
        stream->setCallbacks(std::move(callbacks));
    });
backend->listen();

// Côté qui se connecte.
ConnectOptions options;
options.peer = remoteId;                  // identité que le pair doit prouver
options.address = "203.0.113.7:4433";     // propre au backend ; inutile s'il trouve les pairs par identifiant
backend->connect(options, [](Result<std::shared_ptr<IPeerSession>> result) {
    if (!result) {
        return;                           // result.error() : PeerUnreachable, Timeout, AuthenticationFailed...
    }
    const std::shared_ptr<IPeerSession> &session = *result;

    // Flux fiable et ordonné.
    Result<std::shared_ptr<IStream>> stream = session->openStream("cyptchat/1.0", StreamPriority::Normal);
    if (stream && !(*stream)->send(asBytes("hello"))) {
        // BufferFull : garder les données et réessayer depuis onWritable
    }

    // Datagramme temps réel non fiable, sur un numéro de canal convenu entre les deux côtés.
    const std::uint8_t voiceChannel = 1;
    if (voiceFrame.size() <= session->maxDatagramSize()) {
        session->sendDatagram(voiceChannel, voiceFrame);
    }

    // Qualité du lien.
    const LinkMetrics metrics = session->metrics(); // mode, rttMs, jitterMs, packetLossRatio, ...
});
```

`examples/loopback_demo.cpp` est un programme complet construit sur les mêmes appels.

## Lancer un exemple complet {#example}

L'extrait ci-dessus suppose que l'application fournit `backend`, `remoteId` et `voiceFrame` ;
il montre des appels d'intégration et ne constitue pas un programme complet. La
[démonstration Loopback complète](https://github.com/MrMybal/CyTransport/blob/main/examples/loopback_demo.cpp)
crée deux backends, enregistre un protocole d'écho, envoie un flux et un datagramme, puis s'arrête.
Compilez-la avec le [preset de développement](doc:build#build).

Enregistrez le protocole récepteur avant d'ouvrir ses flux. Gardez l'état applicatif en vie jusqu'au
retour de shutdown, et utilisez des captures faibles pour les propriétaires de callbacks.
Consultez les [règles de durée de vie](doc:contract#lifetime) avant d'adapter l'exemple.
