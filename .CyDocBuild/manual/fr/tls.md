---
id: tls
title: Backend TLS sur TCP
description: Configurer l'épinglage d'identité OpenSSL, le multiplexage et les délais réseau.
section: Guides
order: 50
sourceRevision: 2
parent: contract
previous: loopback
next: tls-wire
---

## Configurer l’identité et le transport {#identity}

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
  spécifié dans [protocole sur le fil](doc:tls-wire).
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

## Utilitaire d'identité {#identity-tool}

Compilez avec TLS et les exemples activés, puis lancez `CyTransportTlsIdentity <dossier-syncthing>`
pour afficher le PeerId complet du certificat et vérifier le chargement de sa clé privée.
La sortie est hexadécimale, et non le texte base32 avec contrôle affiché par Syncthing.
Ne passez pas directement le texte base32 de Syncthing à `PeerId::fromHex()`.

`CyTransportTlsIdentity --generate <répertoire>` crée `cert.pem` et `key.pem` et affiche le
nouveau PeerId. Choisissez un répertoire vide : l'exemple écrit ces noms de fichiers.
Gardez la clé privée et conservez la paire certificat/clé pour conserver l'identité.
Un pair doit apprendre l'identité attendue via la configuration de confiance ou le mécanisme
d'invitation de l'application.

## Limites d'exploitation {#limits}

Le pair qui écoute doit être joignable : ce backend ne fournit ni traversée de NAT ni relais.
La confiance repose sur l'épinglage de l'empreinte du certificat, sans validation par une autorité ;
l'expiration et la révocation ne sont pas vérifiées. Le blocage en tête de ligne de TCP s'applique
toujours aux datagrammes tramés.

La reconnexion crée une nouvelle session. Une session préférée devenue périmée peut refuser une
reconnexion jusqu'à l'expiration de son délai d'inactivité. Une résolution de nom système en
attente peut retarder `shutdown()`. Les protocoles applicatifs doivent acquitter les transferts
importants avant de fermer leur session.
