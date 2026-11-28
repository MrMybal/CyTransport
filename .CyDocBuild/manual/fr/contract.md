---
id: contract
title: Contrat de transport
description: Comprendre les erreurs, la sérialisation des callbacks, les durées de vie et la contre-pression.
section: Guides
order: 30
sourceRevision: 2
previous: quickstart#example
next: loopback
---

Les headers documentent chaque méthode. Les règles ci-dessous valent pour tous les backends.

## Erreurs {#errors}

Aucune interface ne signale un échec par une exception. Les opérations synchrones
renvoient `Result<T>` ou `Status` (une valeur ou un `TransportError`) ; les résultats asynchrones
arrivent dans un callback.

## Threads {#threads}

Toutes les méthodes des trois interfaces sont thread-safe et peuvent être appelées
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

## Durée de vie {#lifetime}

Les sessions et les flux sont des `std::shared_ptr`. Le backend les garde en vie
tant qu'ils sont connectés ou ouverts ; un handle conservé plus longtemps reste valide et ses
méthodes renvoient `Disconnected` ou `StreamClosed`. Les callbacks doivent capturer des
`std::weak_ptr` : un flux possède ses callbacks, une capture forte forme donc un cycle qui dure
jusqu'à la fermeture du flux. Les observateurs sont enregistrés en `std::weak_ptr` et se désabonnent
en étant détruits. Une fois que `ITransportBackend::shutdown()` est revenu sur un thread de
l'application, plus aucun callback ne s'exécute.

## Contre-pression {#backpressure}

`IStream::send()` fonctionne en tout ou rien et copie les octets dans le tampon
d'émission ; c'est la seule copie que le contrat impose. Quand le tampon est plein, il renvoie
`BufferFull`, n'accepte rien, et `onWritable` signale quand réessayer. Un récepteur qui ne suit pas
appelle `setReadEnabled(false)` : son tampon se remplit et l'émetteur est freiné.

## Datagrammes {#datagrams}

`sendDatagram(channelId, payload)` est non fiable et non ordonné. Un datagramme
perdu est quand même signalé comme envoyé et apparaît dans `LinkMetrics::packetLossRatio`. Chaque
canal a son propre gestionnaire : plusieurs bibliothèques partagent une session sans se gêner.
`maxDatagramSize() == 0` signifie que la session ne transporte pas de datagrammes ; `sendDatagram`
renvoie alors `NotSupported`.

## Priorités {#priorities}

`StreamPriority` (`Realtime`, `High`, `Normal`, `Background`) est choisie par le côté
qui ouvre le flux et visible aux deux extrémités. Un backend sert la classe la plus urgente en
premier quand sa pile le permet ; la valeur est une indication, pas une réservation.

## Fermeture {#closing}

`IStream::close()` est gracieux : les octets acceptés sont livrés, puis le pair
reçoit `onClosed(None)`. `IStream::abort()` jette les données en attente et les deux côtés reçoivent
`onClosed(StreamReset)`. `IPeerSession::close()` et `shutdown()` sont brutaux : les données pas
encore livrées sont jetées et chaque flux reçoit `onClosed(Disconnected)`.

## Envoyer par blocs bornés {#chunks}

Le tampon d'envoi utilise un seuil haut. Une écriture est acceptée entière lorsque le tampon est
sous ce seuil ; une écriture volumineuse peut donc le dépasser. Découpez les gros contenus en
blocs de quelques dizaines de kilo-octets, et conservez les blocs refusés jusqu'à `onWritable`.
Un succès ne vaut pas acquittement par l'application distante ; ajoutez un acquittement au
protocole applicatif lorsqu'il est nécessaire.

## Suivre une écriture {#send-flow}

```diagram
{"type":"sequence","title":"Données acceptées et contre-pression","description":"BufferFull n'accepte aucun octet. Gardez le même bloc jusqu'à onWritable ; un envoi réussi n'est pas un acquittement applicatif.","actors":[{"id":"app","label":"Application"},{"id":"stream","label":"IStream"},{"id":"peer","label":"Récepteur"}],"messages":[{"from":"app","to":"stream","label":"send(chunk)"},{"from":"stream","to":"app","label":"BufferFull","reply":true},{"from":"stream","to":"app","label":"onWritable"},{"from":"app","to":"stream","label":"send(même bloc)"},{"from":"stream","to":"peer","label":"onData(octets)"}]}
```
