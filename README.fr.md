<table width="100%">
  <tr>
    <td width="300" align="left" valign="top">
      <a href="Documentation/Documentation.html#/fr/overview">Manuel</a><br>
      <a href="https://github.com/MrMybal/CyTransport">GitHub</a><br><br>
      <sub>README</sub><br>
      <a href="README.md">English</a> · <a href="README.fr.md">Français</a>
    </td>
    <td width="400" align="center" valign="middle">
      <strong>CyTransport</strong><br><sub>C++20</sub>
    </td>
    <td width="300" align="right" valign="top">
      <p><sub>Licence de la bibliothèque</sub><br><a href="LICENSE"><strong>MIT</strong></a></p>
      <p><sub>Version</sub><br><a href="VERSION.fr.md"><strong>0.1.2</strong></a><br><strong>EN DÉVELOPPEMENT</strong></p>
    </td>
  </tr>
</table>

<h1 align="center">CyTransport</h1>


CyTransport est une bibliothèque réseau C++20 généraliste pour les applications pair-à-pair et
client-serveur. Elle réunit transport UDP chiffré, flux fiables multiplexés, canaux de messages
configurables et simulation réseau derrière une interface de transport commune.

Choisissez UDP pour le temps réel, TLS 1.3 sur TCP en option, ou Loopback en mémoire pour les
communications locales et les tests. Les interfaces communes sont header-only et utilisent
uniquement la bibliothèque standard.

> **EN DÉVELOPPEMENT · 0.1.2**
>
> Les interfaces peuvent changer entre versions mineures. Consultez les
> [changements et limites connues](VERSION.fr.md) avant d'intégrer cette version des sources.

## Cas d’usage

- Applications temps réel : échanger états courants, commandes et médias avec un mode de livraison adapté.
- Services et outils distribués : transporter messages, événements et blocs de données sur une session commune.
- Applications pair-à-pair : connexion directe, rendezvous pour traverser les NAT ou relais chiffré en secours.
- Développement de protocoles : tester en mémoire et reproduire latence, pertes et limites de débit.

## Ce que fournit la bibliothèque

| Cible CMake | Rôle | Dépendances |
| --- | --- | --- |
| `CyTransport::CyTransport` | Interfaces et types valeur header-only | Bibliothèque standard C++20 |
| `CyTransport::Loopback` | Transport en mémoire pour les connexions locales et tests de protocoles | Contrat, threads |
| `CyTransport::Udp` | Transport UDP temps réel : datagrammes sans blocage en tête de ligne, flux fiables, chiffrement intégré, traversée de NAT et relais | Contrat, threads, sockets du système |
| `CyTransport::Channels` | Canaux de messages sur n'importe quel backend : non fiable, séquencé, fiable ordonné, fiable non ordonné | Contrat |
| `CyTransport::Tls` | Transport TLS 1.3 sur TCP, optionnel | Contrat, OpenSSL 3, threads |

- Multiplexer des flux fiables avec identifiants de protocole, priorités et contrôle de flux.
- Gérer les envois en tout ou rien avec `BufferFull` et `onWritable`.
- Partager une session entre utilisateurs de datagrammes grâce aux gestionnaires par canal.
- Choisir Loopback sans sockets, UDP pour le temps réel, ou TLS avec épinglage du certificat.
- Envoyer chaque datagramme UDP dans son propre paquet, jamais retardé par les retransmissions
  des flux.
- Authentifier les pairs UDP par leur clé X25519 avec la poignée de main Noise IK, un cookie
  anti-usurpation sans état et ChaCha20-Poly1305, en C++20 portable et sans OpenSSL.
- Mesurer de vraies métriques de lien en UDP : RTT lissé, gigue, taux de perte et bande passante
  estimée.
- Simuler à chaud des conditions WAN sur Loopback et UDP : latence, gigue, perte, duplication,
  réordonnancement et plafond de débit, avec une graine déterministe.
- Envoyer des datagrammes UDP jusqu'à 65 535 octets : les charges dépassant un paquet sont
  fragmentées, puis réassemblées entièrement ou abandonnées.
- Joindre des pairs derrière des NAT via un serveur de rendezvous : introductions, perçage de NAT
  (hole punching) et relais chiffré de bout en bout quand aucun chemin direct ne s'ouvre.
- Choisir un mode de livraison par canal de messages sur tout backend.
- Réutiliser une paire certificat/clé Syncthing pour conserver la même identité de pair en TLS.

Les datagrammes TLS sont tramés dans TCP et subissent son blocage en tête de ligne ; utilisez
`CyTransport::Udp` pour les charges temps réel. Les backends QUIC et tunnels Syncthing sont des
projets distincts.

## UDP temps réel et simulation réseau

`CyTransport::Udp` est compilé par défaut (`CYTRANSPORT_BUILD_UDP`) et ne demande que les sockets
du système : Winsock 2 sous Windows, sockets BSD sous Linux, macOS et Android, IPv4 et IPv6 en
double pile.

```cpp
#include <CyTransport/Udp/UdpBackend.hpp>

using namespace cytransport;

udp::UdpOptions options;
options.identity = udp::generateUdpIdentity().value(); // conservez les 32 octets pour garder le PeerId
// Un ping de 120 ms avec 5 % de perte, appliqué à ce qu'envoie ce backend (configurez les deux pairs) :
options.networkSim = {.enabled = true, .latencyMs = 60, .jitterMs = 5, .packetLossRatio = 0.05};
std::shared_ptr<udp::UdpBackend> backend = udp::createUdpBackend(options).value();
backend->listen("[::]:7777");
backend->connect({.peer = serverId, .address = "203.0.113.7:7777"}, onConnected);
backend->setNetworkSim({}); // retour au réseau réel, à chaud
```

Le même `NetworkSimConfig` pilote `CyTransport::Loopback` via `LoopbackOptions::networkSim` et
`loopback::setLoopbackNetworkSim()`. La [spécification du protocole UDP](docs/UdpWireProtocol.md)
décrit les paquets, la poignée de main, la récupération des pertes, la fragmentation et les
règles du rendezvous.

Les pairs derrière des NAT s'enregistrent auprès d'un serveur de rendezvous, un backend ordinaire
doté d'une adresse publique, puis se connectent entre eux par leur seul PeerId :

```cpp
udp::UdpOptions server;                          // sur une machine publique
server.identity = serverIdentity;
server.rendezvousServer = true;                  // introduit et relaie, sans pouvoir lire le trafic

udp::UdpOptions peerOptions;                          // sur la machine de chaque pair
peerOptions.identity = localIdentity;
peerOptions.rendezvousPeer = serverId;
peerOptions.rendezvousAddress = "203.0.113.7:7777";
peerOptions.relayPolicy = udp::RelayPolicy::Fallback; // direct quand le perçage de NAT réussit
peerOptions.maxDatagramSize = 16 * 1024;              // charges dépassant un paquet : fragmentées
auto backend = udp::createUdpBackend(peerOptions).value();
backend->connect({.peer = remotePeerId}, onConnected); // sans adresse : trouvé via le serveur
```

`CyTransport::Channels` ajoute quatre modes de livraison au-dessus de toute session : non fiable,
non fiable séquencé, fiable ordonné et fiable non ordonné.

```cpp
#include <CyTransport/Channels/MessageHub.hpp>

channels::MessageHubOptions hubOptions;
hubOptions.channels = {{1, channels::Delivery::UnreliableSequenced}, // état courant : le plus récent gagne
                       {2, channels::Delivery::ReliableOrdered},     // commandes, chat, événements
                       {3, channels::Delivery::ReliableUnordered}};  // blocs de données indépendants
auto hub = channels::MessageHub::create(backend, hubOptions, onMessage).value();
hub->send(session, 1, snapshot);
```

`CyTransportUdpBench` (compilé avec les exemples) mesure le débit utile, le ping et les métriques
de lien entre deux machines réelles : `CyTransportUdpBench server` sur l'une,
`CyTransportUdpBench client <adresse> <peer-id>` sur l'autre, éventuellement avec des conditions
simulées par-dessus.

## Instrumentation de débogage

L’[intégration CyInsightLib](experiments/cyinsight/README.fr.md) optionnelle collecte les temps de
l’application, des backends, des canaux de messages et des callbacks dans une session pilotée par
l’application. Elle récupère CyInsightLib `v0.1.1` depuis GitHub et fournit instantanés en direct et
captures `.cytrace`. Un réglage ON/OFF commun pilote tous les composants instrumentés ; la compilation
normale de CyTransport ne demande aucun runtime CyInsight.

## Manuel

Ouvrez [Documentation/Documentation.html](Documentation/Documentation.html#/fr/overview) depuis une
copie locale du dépôt. Gardez le dossier `Documentation/` complet. Le lecteur avec recherche
réunit guides anglais et français, référence de l'API publique, règles de contrôle de flux,
configuration des identités TLS et protocole sur le fil. Parcours guidés, recherche par rubrique,
schémas agrandissables et graphe d'API avec vue textuelle facilitent l'orientation ; la lecture
ne demande ni serveur ni Node.js.

---

## Installation

CyTransport est actuellement distribué sous forme de sources. Utilisez un compilateur C++20
et CMake 3.24 ou plus récent. Le contrat, Loopback et UDP ne demandent aucune bibliothèque
externe. Installez OpenSSL 3 séparément pour activer TLS ; la configuration CMake ne télécharge
pas les dépendances.

La couverture actuelle comprend Windows x64, Linux x64 et Android arm64. TLS est couvert sous
Windows ; macOS reste non vérifié. Consultez le [périmètre des plateformes](VERSION.fr.md#plateformes)
pour les toolchains, les backends couverts et les limites Android.

## Sources, compilation et intégration

```sh
git clone https://github.com/MrMybal/CyTransport.git
cd CyTransport
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
```

Pour inclure TLS, installez une compilation compatible d'OpenSSL 3 puis configurez avec :

```sh
cmake --preset dev -DCYTRANSPORT_BUILD_TLS=ON
```

Si nécessaire, fournissez `OPENSSL_ROOT_DIR`, `CMAKE_PREFIX_PATH` ou une toolchain vcpkg.
TLS reste désactivé par défaut. Liez uniquement les composants utilisés par l'application :

```cmake
add_subdirectory(external/CyTransport)
target_link_libraries(myapp PRIVATE CyTransport::CyTransport)
target_link_libraries(myapp PRIVATE CyTransport::Loopback)
target_link_libraries(myapp PRIVATE CyTransport::Udp)
target_link_libraries(myapp PRIVATE CyTransport::Channels)
# Avec CYTRANSPORT_BUILD_TLS=ON :
# target_link_libraries(myapp PRIVATE CyTransport::Tls)
```

Incluez `<CyTransport/CyTransport.hpp>` pour les interfaces communes. Les headers de backends
sont dans `CyTransport/Loopback/`, `CyTransport/Udp/`, `CyTransport/Channels/` et
`CyTransport/Tls/`. Un paquet installé les expose par
`find_package(CyTransport CONFIG REQUIRED COMPONENTS Loopback Udp Channels)`. Le manuel décrit
[l'installation et les exports de paquet](Documentation/Documentation.html#/fr/build),
[le tutoriel du premier échange](Documentation/Documentation.html#/fr/quickstart/example) et
[les durées de vie des callbacks](Documentation/Documentation.html#/fr/contract/lifetime).

---

## Licence

CyTransport utilise la [licence MIT](LICENSE), copyright 2026 Cyberalien.

| Bibliothèque · sources | Licence · texte | Utilisation / périmètre |
| --- | --- | --- |
| [OpenSSL 3](https://github.com/openssl/openssl) | [Apache-2.0](.CyDocBuild/assets/notices/OpenSSL-3.5.2-Apache-2.0.txt) | Dépendance externe du backend TLS optionnel ; ni embarquée ni requise par Loopback |
| [CyDoc 0.2.0](https://github.com/MrMybal/CyDoc) | [MIT](.CyDocBuild/assets/notices/CyDoc-MIT.txt) | Lecteur de documentation généré ; indépendant du runtime C++ |
| [marked](https://github.com/markedjs/marked) | [MIT](.CyDocBuild/assets/notices/marked-MIT.txt) | Compilation Markdown de la documentation |
| [PrismJS](https://github.com/PrismJS/prism) | [MIT](.CyDocBuild/assets/notices/PrismJS-MIT.txt) | Coloration du code pendant la génération de la documentation |
| [esbuild](https://github.com/evanw/esbuild) | [MIT](.CyDocBuild/assets/notices/esbuild-MIT.txt) | Regroupement de la documentation pendant sa génération |

Conservez les notices complètes des composants distribués avec l'application, y compris celles
de la compilation d'OpenSSL effectivement liée à TLS. Ce tableau est un index des composants,
pas un remplacement des notices intégrales.

## Références

- [Manuel anglais](Documentation/Documentation.html#/en/overview) · [Manuel français](Documentation/Documentation.html#/fr/overview)
- [Notes de version et limites](VERSION.fr.md)
- [Spécification du protocole UDP](docs/UdpWireProtocol.md)
- [Spécification du protocole TLS](docs/TlsWireProtocol.md)
- [Dépôt des sources](https://github.com/MrMybal/CyTransport)
- [Suivi des problèmes](https://github.com/MrMybal/CyTransport/issues)
