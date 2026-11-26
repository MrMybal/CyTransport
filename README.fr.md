# CyTransport

[English](README.md) · [Français](README.fr.md)

Le contrat de transport de l'écosystème CyLink : une interface C++20 header-only entre les
bibliothèques qui échangent des données et les piles réseau qui les acheminent.

> **0.1.0, en développement.** Les interfaces peuvent encore changer d'une version mineure à l'autre.

## Ce que fait la bibliothèque

CyPTchat, CyPSend, CyPVPN, CyRTC et CyEIPBridge sont écrites contre trois interfaces abstraites.
Elles n'incluent jamais un header réseau et fonctionnent sans modification sur tout backend qui
implémente le contrat.

```
 CyPTchat    CyPSend    CyPVPN    CyRTC    CyEIPBridge
     └──────────┴─────────┬─────────┴──────────┘
                          ▼
            CyTransport::CyTransport          header-only, bibliothèque standard seule
     ITransportBackend ─► IPeerSession ─► IStream
                          ▲
     ┌──────────────┬─────┴────────┬──────────────────┐
  QUIC + TLS 1.3   TCP + TLS 1.3   tunnels Syncthing   CyTransport::Loopback
                                                       (en mémoire, fourni ici)
```

| Interface | Rôle |
| --- | --- |
| `ITransportBackend` | Une pile réseau. Enregistre les gestionnaires de protocole, écoute, se connecte. |
| `IPeerSession` | Une connexion authentifiée vers un pair. Ouvre des flux, envoie des datagrammes, expose les `LinkMetrics`. |
| `IStream` | Un flux d'octets fiable et ordonné, avec contre-pression, identifié par un protocole et une priorité. |

| Cible CMake | Type | Dépend de |
| --- | --- | --- |
| `CyTransport::CyTransport` | `INTERFACE`, header-only | bibliothèque standard C++20 |
| `CyTransport::Loopback` | bibliothèque statique (partagée avec `BUILD_SHARED_LIBS`) | `CyTransport::CyTransport`, threads |

Les backends réseau (QUIC, TCP, Syncthing) sont des bibliothèques distinctes et ne font pas partie
de ce dépôt.

## Prérequis

- CMake 3.24 ou plus récent.
- Un compilateur et une bibliothèque standard C++20. `std::expected`, `std::format` et
  `std::jthread` ne sont pas utilisés.

| Chaîne de compilation | État |
| --- | --- |
| MSVC 19.40 (Visual Studio 2022), statique et DLL | compile sans avertissement en `/W4 /WX`, tests réussis |
| clang-cl 19 | compile sans avertissement en `/W4 /WX`, tests réussis |
| Android NDK r25b et r27c, `arm64-v8a` et `armeabi-v7a` | compile sans avertissement en `-Wall -Wextra -Wpedantic -Wconversion -Werror` ; tests non exécutés sur un appareil |
| GCC 13.3 sous Ubuntu 24.04 x64 | tests statiques Debug/Release et partagés Release réussis, avertissements traités en erreurs |
| Clang 18.1.3 sous Ubuntu 24.04 x64 | tests libstdc++ 13 Debug/Release et libc++ 18 Debug réussis ; ASan, UBSan et TSan réussis |
| AppleClang sous macOS | cible prévue, pas encore vérifiée |

[Rapport de validation Linux du 26 novembre 2026](docs/validation-linux-2026-11-26.md) :
400 exécutions supplémentaires de la suite Loopback réussies avec GCC, plus 20 avec ThreadSanitizer.

## Compiler et tester

```sh
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
```

| Option | Défaut | Effet |
| --- | --- | --- |
| `CYTRANSPORT_BUILD_LOOPBACK` | `ON` | Compile `CyTransport::Loopback`. |
| `CYTRANSPORT_BUILD_TESTS` | `ON` si projet racine | Compile les tests unitaires. |
| `CYTRANSPORT_BUILD_EXAMPLES` | `ON` si projet racine | Compile `examples/loopback_demo.cpp`. |
| `CYTRANSPORT_INSTALL` | `ON` si projet racine | Génère les règles d'installation et de paquet. |
| `CYTRANSPORT_WARNINGS_AS_ERRORS` | `OFF` | Fait échouer la compilation sur un avertissement. |

Android utilise le fichier de toolchain du NDK ; le preset `android-arm64` attend `ANDROID_NDK_HOME`
et Ninja.

## L'utiliser dans un projet

Paquet installé :

```sh
cmake --preset release
cmake --build --preset release
cmake --install build/release --config Release --prefix <préfixe>
```

```cmake
find_package(CyTransport 0.1 CONFIG REQUIRED)                   # le contrat
find_package(CyTransport 0.1 CONFIG REQUIRED COMPONENTS Loopback) # le contrat et le loopback

target_link_libraries(cyptchat PUBLIC CyTransport::CyTransport)
target_link_libraries(cyptchat_tests PRIVATE CyTransport::Loopback)
```

En sous-répertoire (tests, exemples et règles d'installation sont alors désactivés par défaut) :

```cmake
add_subdirectory(external/CyTransport)
target_link_libraries(cyptchat PUBLIC CyTransport::CyTransport)
```

`tests/package` est un consommateur autonome qui vérifie le paquet installé.

## Tour rapide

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

## Le contrat

Les headers documentent chaque méthode. Les règles ci-dessous valent pour tous les backends.

**Erreurs.** Aucune interface ne signale un échec par une exception. Les opérations synchrones
renvoient `Result<T>` ou `Status` (une valeur ou un `TransportError`) ; les résultats asynchrones
arrivent dans un callback.

**Threads.** Toutes les méthodes des trois interfaces sont thread-safe et peuvent être appelées
depuis un callback.

| Callback | S'exécute sur | Garanties |
| --- | --- | --- |
| `StreamCallbacks::onData` | thread du backend | Octets dans l'ordre. Les frontières de blocs ne sont pas conservées. Le span est valide jusqu'au retour du callback. |
| `StreamCallbacks::onWritable` | thread du backend | Une fois par épisode `BufferFull`, sauf si le flux se ferme avant. |
| `StreamCallbacks::onClosed` | thread du backend | Au plus une fois, toujours en dernier. Porte la raison. |
| `DatagramHandler` | thread du backend | Un datagramme entier par appel. Le span est valide jusqu'au retour du gestionnaire. |
| `ProtocolHandler` | thread du backend | Une fois par flux entrant. Les données reçues avant `setCallbacks` sont mises en tampon. |
| `ConnectCallback` | thread du backend | Exactement une fois quand `connect()` a renvoyé un succès. |
| `ISessionObserver` | thread du backend | `onSessionOpened` précède tout gestionnaire de protocole de la session. |

Les callbacks d'une session, y compris ceux de ses flux, ne s'exécutent jamais en même temps. Ils ne
sont jamais invoqués de façon réentrante depuis un appel fait par l'application : celle-ci peut donc
tenir son propre verrou pendant qu'elle appelle `send()`. Ils ne doivent ni bloquer ni lever
d'exception.

**Durée de vie.** Les sessions et les flux sont des `std::shared_ptr`. Le backend les garde en vie
tant qu'ils sont connectés ou ouverts ; un handle conservé plus longtemps reste valide et ses
méthodes renvoient `Disconnected` ou `StreamClosed`. Les callbacks doivent capturer des
`std::weak_ptr` : un flux possède ses callbacks, une capture forte forme donc un cycle qui dure
jusqu'à la fermeture du flux. Les observateurs sont enregistrés en `std::weak_ptr` et se désabonnent
en étant détruits. Une fois que `ITransportBackend::shutdown()` est revenu sur un thread de
l'application, plus aucun callback ne s'exécute.

**Contre-pression.** `IStream::send()` fonctionne en tout ou rien et copie les octets dans le tampon
d'émission ; c'est la seule copie que le contrat impose. Quand le tampon est plein, il renvoie
`BufferFull`, n'accepte rien, et `onWritable` signale quand réessayer. Un récepteur qui ne suit pas
appelle `setReadEnabled(false)` : son tampon se remplit et l'émetteur est freiné.

**Datagrammes.** `sendDatagram(channelId, payload)` est non fiable et non ordonné. Un datagramme
perdu est quand même signalé comme envoyé et apparaît dans `LinkMetrics::packetLossRatio`. Chaque
canal a son propre gestionnaire : plusieurs bibliothèques partagent une session sans se gêner.
`maxDatagramSize() == 0` signifie que la session ne transporte pas de datagrammes ; `sendDatagram`
renvoie alors `NotSupported`.

**Priorités.** `StreamPriority` (`Realtime`, `High`, `Normal`, `Background`) est choisie par le côté
qui ouvre le flux et visible aux deux extrémités. Un backend sert la classe la plus urgente en
premier quand sa pile le permet ; la valeur est une indication, pas une réservation.

**Fermeture.** `IStream::close()` est gracieux : les octets acceptés sont livrés, puis le pair
reçoit `onClosed(None)`. `IStream::abort()` jette les données en attente et les deux côtés reçoivent
`onClosed(StreamReset)`. `IPeerSession::close()` et `shutdown()` sont brutaux : les données pas
encore livrées sont jetées et chaque flux reçoit `onClosed(Disconnected)`.

## Le backend Loopback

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

## Écrire un backend

Un backend implémente `ITransportBackend`, `IPeerSession` et `IStream` et doit respecter les règles
ci-dessus. Les points faciles à manquer :

- Authentifier le pair et échouer avec `AuthenticationFailed` quand son identité diffère de
  `ConnectOptions::peer`.
- Transporter l'identifiant de protocole et la priorité dans l'en-tête d'ouverture du flux, pour que
  le côté qui accepte puisse aiguiller le flux et annoncer la même priorité.
- Mettre en tampon les octets entrants jusqu'à l'appel de `setCallbacks()`, et les compter dans le
  contrôle de flux.
- Ne jamais invoquer un callback depuis une méthode que l'application est en train d'appeler.
- Sérialiser les callbacks d'une session.
- Garder les sessions et les flux en vie tant qu'ils sont connectés ou ouverts, et libérer les
  callbacks de l'utilisateur dès qu'ils ne peuvent plus être invoqués.
- Faire attendre à `shutdown()` la fin des callbacks en cours quand il est appelé depuis un thread
  de l'application.

`tests/LoopbackTests.cpp` exerce ces règles uniquement à travers les interfaces et peut être adapté
à n'importe quel backend.

## Organisation du dépôt

```
include/CyTransport/            le contrat (header-only)
    CyTransport.hpp             header parapluie
    Types.hpp                   PeerId, ConnectionMode, StreamPriority, TransportError, LinkMetrics
    Result.hpp                  Result<T>, Status
    Bytes.hpp                   asBytes(), asStringView()
    IStream.hpp
    IPeerSession.hpp
    ITransportBackend.hpp
    Version.hpp                 source unique du numéro de version
    Loopback/                   headers publics de CyTransport::Loopback
src/loopback/                   implémentation de CyTransport::Loopback
tests/                          tests unitaires, bibliothèque standard seule
    package/                    consommateur du paquet installé
examples/                       loopback_demo.cpp
cmake/                          modèle de configuration du paquet, options d'avertissement
```

## Limites de la 0.1.0

- Un flux se ferme dans les deux sens à la fois ; il n'y a pas de demi-fermeture.
- Rien ne confirme que l'application du pair a consommé les données. Un protocole qui en a besoin
  acquitte à son propre niveau.
- La reconnexion est laissée à l'application : une session perdue n'est pas reprise.
- `TransportError` n'est pas intégré à `std::error_code`.
- GCC, Clang sous Linux et AppleClang n'ont pas encore été compilés.

## Licence

[MIT](LICENSE).
