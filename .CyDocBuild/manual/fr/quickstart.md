---
id: quickstart
title: Connecter deux pairs
description: Enregistrer un protocole, ouvrir un flux et échanger des datagrammes.
section: Pour commencer
order: 20
sourceRevision: 2
parent: overview
previous: build#build
next: contract
---

## Lancer un exemple complet {#example}

Échangez un message de flux fiable et un datagramme entre deux pairs en mémoire, sans certificat ni socket. Ce parcours utilise la démonstration Loopback complète existante, pas une nouvelle application.

```callout
{"type":"note","title":"Avant de commencer","body":"Prévoyez un compilateur C++20 et CMake 3.24+, puis ouvrez un terminal à la racine des sources. TLS reste désactivé pour ce tutoriel. Consultez les [prérequis](doc:build#requirements) pour une première compilation."}
```

```steps
{"items":[{"title":"Configurer","body":"Lancez `cmake --preset dev`.","result":"CMake crée `build/dev` avec les tests et les exemples activés.","troubleshooting":"Vérifiez les versions de CMake et du compilateur ; cette configuration n'a pas besoin d'OpenSSL."},{"title":"Compiler et exécuter les suites","body":"Lancez `cmake --build --preset dev`, puis `ctest --preset dev`.","result":"Les suites CTest Contract et Loopback se terminent avec succès ; l'exécutable de démonstration est construit.","troubleshooting":"Lisez la première commande en échec. Utilisez le même preset et la même configuration pour configurer, compiler et tester."},{"title":"Lancer la démonstration d'écho","body":"Avec un générateur à configuration unique, lancez `./build/dev/bin/CyTransportLoopbackDemo`. Avec Visual Studio Debug, lancez `./build/dev/bin/Debug/CyTransportLoopbackDemo.exe`.","result":"Le terminal affiche un écho de flux et un écho de datagramme, puis le programme se termine.","troubleshooting":"Vérifiez le chemin de l'exécutable et la configuration choisie. Le code est dans [examples/loopback_demo.cpp](https://github.com/MrMybal/CyTransport/blob/main/examples/loopback_demo.cpp)."}]}
```

Les appels ci-dessous expliquent la même API publique. C'est un extrait d'intégration : l'application fournit `backend`, `remoteId` et `voiceFrame`. Pour un programme complet, utilisez l'exemple ci-dessus.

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


Enregistrez le protocole récepteur avant d'ouvrir ses flux. Gardez l'état capturé en vie jusqu'au retour de shutdown, et utilisez des captures faibles pour les propriétaires de callbacks. Poursuivez avec les [règles de durée de vie](doc:contract#lifetime).
