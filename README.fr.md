# CyTransport

[English](README.md) · [Français](README.fr.md)

Le contrat de transport de l'écosystème CyLink : une interface C++20 header-only entre les
bibliothèques qui échangent des données et les piles réseau qui les acheminent.

> **0.1.1, en développement.** Les interfaces peuvent encore changer d'une version mineure à l'autre.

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
  QUIC + TLS 1.3   CyTransport::Tls   tunnels Syncthing   CyTransport::Loopback
                   (TLS 1.3 sur TCP,                      (en mémoire,
                    fourni ici)                            fourni ici)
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
| `CyTransport::Tls` | bibliothèque statique, optionnelle (`CYTRANSPORT_BUILD_TLS`) | `CyTransport::CyTransport`, OpenSSL 3, threads |

Les backends QUIC et Syncthing sont des bibliothèques distinctes et ne font pas partie de ce dépôt.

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

Ce tableau couvre le contrat et le backend Loopback. `CyTransport::Tls` n'a pour l'instant été
compilé et testé que sous Windows, voir [Le backend TLS](#le-backend-tls).

## Compiler et tester

```sh
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
```

| Option | Défaut | Effet |
| --- | --- | --- |
| `CYTRANSPORT_BUILD_LOOPBACK` | `ON` | Compile `CyTransport::Loopback`. |
| `CYTRANSPORT_BUILD_TLS` | `OFF` | Compile `CyTransport::Tls`. Demande OpenSSL 3 ; rien n'est téléchargé. |
| `CYTRANSPORT_BUILD_TESTS` | `ON` si projet racine | Compile les tests unitaires. |
| `CYTRANSPORT_BUILD_EXAMPLES` | `ON` si projet racine | Compile les programmes de `examples/`. |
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
find_package(CyTransport 0.1 CONFIG REQUIRED COMPONENTS Tls)      # le contrat et TLS sur TCP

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

## Le backend TLS

`CyTransport::Tls` transporte le contrat sur TLS 1.3 et TCP, avec OpenSSL 3. Il n'est compilé
qu'avec `-DCYTRANSPORT_BUILD_TLS=ON`, et OpenSSL doit être installé là où CMake le trouve
(`OPENSSL_ROOT_DIR`, `CMAKE_PREFIX_PATH` ou une toolchain vcpkg).

**Identité.** Un backend présente un certificat, et les deux côtés d'une session présentent le leur.
Le PeerId d'une extrémité est le SHA-256 de son certificat au format DER, exactement comme Syncthing
calcule un Device ID. Un backend qui reçoit le `cert.pem` et le `key.pem` d'une instance Syncthing a
donc pour PeerId le Device ID de cette instance : les membres d'un réseau CyLink sont les mêmes pairs
pour Syncthing et pour CyTransport. Les certificats ne sont pas vérifiés auprès d'une autorité :
`connect()` exige `ConnectOptions::peer`, et la connexion échoue avec `AuthenticationFailed` quand le
certificat du pair ne lui correspond pas.

```cpp
#include <CyTransport/Tls/TlsBackend.hpp>

using namespace cytransport;

tls::TlsOptions options;
options.identity = tls::TlsIdentity::fromSyncthingHome(syncthingHome); // ou generateTlsIdentity()
Result<std::shared_ptr<tls::TlsBackend>> backend = tls::createTlsBackend(options);
if (!backend) {
    return; // InvalidArgument : certificat ou clé illisible, ou clé qui ne correspond pas
}
(*backend)->listen("0.0.0.0:22100");
// (*backend)->localPeerId() est le Device ID de l'instance Syncthing.

ConnectOptions peer;
peer.peer = friendDeviceId;               // obligatoire : l'identité est épinglée
peer.address = "203.0.113.7:22100";      // "hôte:port", "[v6]:port" ou un nom d'hôte
(*backend)->connect(peer, onConnected);
```

| `TlsOptions` | Défaut | Rôle |
| --- | --- | --- |
| `identity` | aucun | Certificat et clé, en texte PEM ou en fichiers. Obligatoire. |
| `streamReceiveWindow` | 256 Kio | Fenêtre de contrôle de flux accordée à chaque flux du pair. |
| `maxDatagramSize` | 1200 | Plus grand datagramme accepté ; une session prend la plus petite des deux valeurs. 0 désactive les datagrammes. |
| `datagramQueueCapacity` | 256 | Datagrammes en attente d'envoi, ou reçus et pas encore livrés, au-delà desquels les suivants sont perdus. |
| `handshakeTimeout` | 10 s | Délai accordé à une connexion entrante pour s'authentifier. |
| `keepAliveInterval` | 10 s | Intervalle des pings ; ils mesurent `LinkMetrics::rttMs` et `jitterMs`. |
| `idleTimeout` | 30 s | Une session qui ne reçoit rien pendant ce délai se ferme avec `Timeout`. |

À savoir :

- Une connexion TCP par session. Flux, datagrammes, crédits et pings y sont tramés ; le format est
  spécifié dans [docs/TlsWireProtocol.md](docs/TlsWireProtocol.md) (en anglais).
- Les datagrammes gardent leurs frontières et sont perdus quand une file est pleine, mais ils
  voyagent dans TCP : ils subissent son blocage en tête de ligne. Le média temps réel sera mieux
  servi par QUIC.
- Quand deux pairs se connectent l'un à l'autre au même moment, les deux gardent la connexion
  ouverte par le pair au plus petit PeerId ; chaque côté voit une seule session et les deux appels
  `connect()` la reçoivent.
- `connect()` vers un pair déjà connecté renvoie la session sans demander d'adresse.
- `listen()` prend une adresse numérique ; `listen("")` signifie `0.0.0.0` sur un port choisi par le
  système, que donne `listeningAddress()`. `connect()` accepte aussi des noms d'hôte, résolus sur un
  thread à part.
- `LinkMetrics::mode` vaut `Loopback` pour 127.0.0.0/8 et `::1`, `DirectLAN` pour les adresses
  privées et lien-local, `DirectWAN_P2P` sinon. `estimatedBandwidthBps` reste à 0, et
  `packetLossRatio` compte les datagrammes perdus par la file d'envoi locale.
- Chaque backend fait tourner un thread d'E/S, qui n'exécute aucun code de l'application, et un
  thread de dispatch pour les callbacks.

`examples/tls_identity.cpp` affiche le PeerId d'un dossier Syncthing, ou crée une nouvelle identité.

| Chaîne de compilation | État de `CyTransport::Tls` (OpenSSL 3.5.2) |
| --- | --- |
| MSVC 19.40, statique et DLL | compile sans avertissement en `/W4 /WX` ; tests réussis, 80 exécutions supplémentaires de la suite réussies, 15 sous AddressSanitizer |
| clang-cl 19 | compile sans avertissement en `/W4 /WX` plus `-Wconversion -Wsign-conversion -Wshadow -Wold-style-cast`, tests réussis |
| Android NDK r25b et r27c | les sources passent une vérification syntaxique avec les mêmes avertissements traités en erreurs ; pas d'édition de liens (pas d'OpenSSL compilé pour Android ici) |
| GCC, Clang sous Linux, AppleClang | pas encore compilé |
| Syncthing v2.1.7 | le PeerId de son `cert.pem` généré est égal à son Device ID, et sa clé PKCS#8 `key.pem` se charge |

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
    Tls/                        headers publics de CyTransport::Tls
src/common/                     code commun aux backends (file de dispatch)
src/loopback/                   implémentation de CyTransport::Loopback
src/tls/                        implémentation de CyTransport::Tls
tests/                          tests unitaires, bibliothèque standard seule (les tests TLS demandent OpenSSL)
    package/                    consommateur du paquet installé
examples/                       loopback_demo.cpp, tls_identity.cpp
docs/                           protocole TLS sur le fil, rapports de validation
cmake/                          modèle de configuration du paquet, options d'avertissement
```

## Limites de la 0.1.1

- Un flux se ferme dans les deux sens à la fois ; il n'y a pas de demi-fermeture.
- Rien ne confirme que l'application du pair a consommé les données. Un protocole qui en a besoin
  acquitte à son propre niveau.
- La reconnexion est laissée à l'application : une session perdue n'est pas reprise.
- `TransportError` n'est pas intégré à `std::error_code`.
- AppleClang n'a pas encore été compilé.
- `CyTransport::Tls` n'a ni traversée de NAT ni relais : le pair qui écoute doit être joignable.
- `CyTransport::Tls` ne fait confiance qu'aux identités épinglées : pas d'autorité de certification,
  pas de contrôle d'expiration ni de révocation.
- Après une panne réseau, un pair qui se reconnecte est refusé tant que la session périmée de
  l'autre côté n'a pas expiré (`idleTimeout`), quand cette session périmée est la préférée.
- Une résolution de nom en cours retarde `shutdown()` jusqu'au retour du résolveur du système.

## Licence

[MIT](LICENSE).
