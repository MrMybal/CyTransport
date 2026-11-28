---
id: api
title: Référence de l'API publique
description: Retrouver les opérations publiques, types valeur et fonctions de création de backends.
section: Référence
order: 60
sourceRevision: 2
kind: api
previous: tls-wire
next: troubleshooting
---

Incluez `<CyTransport/CyTransport.hpp>` pour le contrat commun. L'espace de noms
est `cytransport`. Les déclarations de backends ont des headers et espaces de noms distincts.
Les tableaux suivants présentent les opérations publiques ; consultez le [contrat](doc:contract)
pour les règles de threads et de durée de vie.

## Backend {#backend}

`ITransportBackend` — `<CyTransport/ITransportBackend.hpp>`

| Opération | Résultat et rôle |
| --- | --- |
| `name()`, `localPeerId()` | Nom du backend et identité locale authentifiée. |
| `registerProtocolHandler(id, handler)` | `Status` ; enregistrer un gestionnaire par identifiant de protocole valide. |
| `unregisterProtocolHandler(id)` | Retirer les acceptations futures ; un appel en cours peut se terminer. |
| `addSessionObserver(weak_ptr)` | Abonner un `ISessionObserver` sans le retenir en vie. |
| `listen(address)`, `stopListening()` | Commencer ou arrêter l'acceptation ; les sessions existantes survivent à stopListening. |
| `connect(options, callback)` | `Status` ; un succès lance une tentative et promet exactement un callback. |
| `findSession(peer)` | `shared_ptr<IPeerSession>` ou pointeur nul. |
| `shutdown()` | Arrêter définitivement et fermer les sessions ; voir les règles d'attente depuis un callback. |

`ConnectOptions` contient `peer`, `address` et `timeout` (15 secondes par défaut). `ConnectCallback` reçoit un `Result<std::shared_ptr<IPeerSession>>`.

## Session avec un pair {#session}

`IPeerSession` — `<CyTransport/IPeerSession.hpp>`

| Opération | Résultat et rôle |
| --- | --- |
| `localPeerId()`, `remotePeerId()`, `isConnected()` | Identité et état actuel de la connexion. |
| `metrics()` | `LinkMetrics`, avec mode, RTT, gigue, estimation de débit et perte de datagrammes. |
| `openStream(protocolId, priority)` | `Result<shared_ptr<IStream>>` ; utilisable immédiatement. |
| `sendDatagram(channelId, payload)` | `Status` ; conserve la frontière du message sans garantir sa livraison. |
| `maxDatagramSize()` | Charge utile maximale ; zéro signifie non pris en charge. |
| `setDatagramHandler(channelId, handler)` | Installer, remplacer ou retirer le récepteur d'un canal. |
| `close()` | Fermer brutalement ; les données en attente sont abandonnées. |

## Flux {#stream}

`IStream` — `<CyTransport/IStream.hpp>`

| Opération | Résultat et rôle |
| --- | --- |
| `protocolId()`, `priority()`, `session()`, `isOpen()` | Protocole, priorité, session propriétaire et état ouvert. |
| `setCallbacks(StreamCallbacks)` | Définir `onData`, `onWritable`, `onClosed` ; les données antérieures sont mises en tampon. |
| `setReadEnabled(bool)` | Suspendre/reprendre les callbacks de réception et appliquer la contre-pression. |
| `send(span<const uint8_t>)` | `Status` ; accepte tous les octets ou aucun. |
| `close()` | Fin gracieuse du flux après les octets sortants acceptés. |
| `abort()` | Abandonner les octets en attente et signaler StreamReset. |


## Types valeur et utilitaires {#values}

- `PeerId` : 32 octets ; `fromHex()`, `fromBytes()`, `toHex()`, `bytes()` et `isNull()`.
  Le parsing renvoie `std::optional<PeerId>`. `toShortHex()` sert aux journaux, jamais à comparer des identités.
- `Result<T>` : `hasValue()`, conversion booléenne, `value()`, `error()`, déréférencement et
  `valueOr()`. Vérifiez le succès avant de lire la valeur. `Status` est `Result<void>` ; son défaut est un succès.
- `TransportError` : échecs d'opérations ; `toString()` donne leur nom symbolique.
- `StreamPriority` : `Realtime`, `High`, `Normal`, `Background`.
- `Bytes.hpp` : `asBytes()` et `asStringView()` créent des vues non propriétaires ; le stockage
  d'origine doit leur survivre. L'envoi copie avant son retour ; les spans de callback expirent à son retour.

## Fabriques de backends {#factories}

`<CyTransport/Loopback/LoopbackBackend.hpp>`, espace de noms `cytransport::loopback` :
`createLoopbackHub()`, `createLoopbackBackend(hub, localId, options)`, `makeLoopbackPeerId(label)`.
L'identifiant dérivé d'un libellé sert aux tests, pas à l'authentification cryptographique.

`<CyTransport/Tls/TlsBackend.hpp>`, espace de noms `cytransport::tls` :
`createTlsBackend(options)`, `generateTlsIdentity(commonName)`, `peerIdOf(identity)`,
`peerIdFromCertificatePem(pem)` et `peerIdFromCertificateFile(file)` renvoient des `Result`.
`TlsIdentity::fromSyncthingHome(home)` choisit les chemins du certificat et de la clé.
`TlsBackend::listeningAddress()` donne l'adresse de socket choisie.


## Implémenter un backend {#implement}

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

## Relations entre objets {#objects}

Utilisez la vue textuelle pour examiner chaque objet et suivre son lien de référence. Activez l'exploration seulement pour déplacer ou zoomer ; le défilement normal reste disponible pendant la lecture.

```graph
{"id":"transport-objects","controls":"minimal","title":"Backend, session et flux","nodes":[{"id":"backend","title":"ITransportBackend","x":20,"y":30,"description":"Enregistre les protocoles et établit les sessions avec les pairs.","outputs":[{"id":"session","label":"session","type":"object"}],"link":"doc:api#backend"},{"id":"session","title":"IPeerSession","x":330,"y":30,"description":"Une connexion authentifiée portant les flux et les datagrammes par canal.","inputs":[{"id":"backend","label":"backend","type":"object"}],"outputs":[{"id":"stream","label":"flux","type":"object"}],"link":"doc:api#session"},{"id":"stream","title":"IStream","x":640,"y":30,"description":"Un flux d'octets ordonné avec callbacks et envois en tout ou rien.","inputs":[{"id":"session","label":"session","type":"object"}],"link":"doc:api#stream"}],"links":[{"from":["backend","session"],"to":["session","backend"],"type":"object"},{"from":["session","stream"],"to":["stream","session"],"type":"object"}]}
```
