---
id: tls-wire
title: Protocole TLS sur le fil
description: Implémenter les trames de version 1 et les règles de connexion.
section: Guides
order: 1
sourceRevision: 2
parent: tls
previous: tls
next: api
---

Voici ce que `CyTransport::Tls` transmet sur le réseau. Deux implémentations qui respectent
ce protocole peuvent communiquer ; elles n'ont besoin d'aucun autre élément de la bibliothèque.

## Connexion et identité {#connection-identity}

- Une connexion TCP transporte une session. TLS 1.3 uniquement, ALPN `cytransport/1`.
- Les deux côtés présentent un certificat X.509 : authentification mutuelle. Les certificats ne
  sont pas chaînés à une autorité ; la négociation TLS 1.3 prouve la possession de la clé privée,
  et l'identité vient du certificat lui-même.
- **PeerId = SHA-256 du certificat au format DER.** C'est le Device ID de Syncthing ; sa forme
  textuelle Syncthing est la base32 de ces 32 octets avec des caractères de contrôle Luhn.
- Le côté qui ouvre TCP est l'initiateur, l'autre l'accepteur. L'initiateur vérifie que le PeerId
  de l'accepteur correspond à celui demandé. Un PeerId égal au local est refusé : pas de connexion à soi-même.
- Les tickets de session et la reprise sont désactivés.

## Trames {#frames}

Après la négociation, tout est transmis sous forme de trames dans le flux TLS :

```text
+--------+--------------+------------------+-------------------+
| type   | id           | length           | payload           |
| 1 oct. | 4 oct. (BE)  | 4 oct. (BE)      | length octets     |
+--------+--------------+------------------+-------------------+
```

Une trame de plus de 1 Mio ou un type de trame inconnu constitue une erreur de protocole.
Une erreur de protocole ferme la connexion.

| Type | Nom | id | Charge utile |
| --- | --- | --- | --- |
| 1 | Hello | 0 | version (1) = 1, fenêtre de réception des flux (4), datagramme maximal (4) |
| 2 | Open | identifiant de flux | priorité (1) : 0 Realtime, 1 High, 2 Normal, 3 Background ; identifiant de protocole (1 à 255 octets ASCII imprimables) |
| 3 | Data | identifiant de flux | octets du flux, 16 Kio au maximum par trame |
| 4 | Credit | identifiant de flux | nombre d'octets (4) consommés par le récepteur |
| 5 | Close | identifiant de flux | vide : fin gracieuse, après la dernière trame Data |
| 6 | Reset | identifiant de flux | raison (1) : 1 annulation, 2 protocole non pris en charge, 3 erreur de protocole |
| 7 | Datagram | canal (0 à 255) | charge utile du datagramme |
| 8 | Ping | 0 | valeur opaque (8) |
| 9 | Pong | 0 | les 8 octets du Ping |
| 10 | GoAway | 0 | raison (1) : 0 fermeture, 1 doublon, 2 arrêt, 3 erreur de protocole |

## Établissement de session {#session-establishment}

1. Après la négociation TLS, l'initiateur envoie `Hello`.
2. L'accepteur décide s'il conserve la connexion selon les règles ci-dessous, puis répond `Hello`,
   ou `GoAway(duplicate)` et ferme.
3. Chaque côté considère la session établie après réception du `Hello` de l'autre. Aucune autre
   trame ne peut précéder `Hello`.

`Hello` annonce la fenêtre de réception que l'émetteur accorde à chaque flux et le plus grand
datagramme accepté. La limite de datagramme de la session est la plus petite des deux ; 0 les désactive.

### Connexions simultanées {#concurrent-connections}

Deux pairs peuvent se connecter l'un à l'autre simultanément. Entre deux connexions des mêmes
pairs, celle **ouverte par le pair au plus petit PeerId**, comparé octet par octet, est préférée :

- Un accepteur qui tente lui-même de joindre le pair et possède le plus petit PeerId refuse
  l'entrante avec `GoAway(duplicate)` : sa propre tentative est préférée.
- Un côté qui possède déjà une session établie préférée refuse une nouvelle connexion non préférée.
- Sinon la nouvelle connexion est conservée et remplace toute ancienne session avec le pair ;
  c'est ainsi qu'un pair se reconnecte après avoir perdu son côté de la connexion.

Un initiateur qui reçoit `GoAway(duplicate)` attend la connexion préférée provenant du pair.

## Flux {#streams}

- L'initiateur ouvre les identifiants impairs (1, 3, 5, ...), l'accepteur les pairs (2, 4, ...).
  Ils augmentent et ne sont jamais réutilisés.
- `Open` crée le flux côté récepteur, qui le remet au gestionnaire du protocole ou répond
  `Reset(protocol not supported)`. Des données peuvent suivre `Open` immédiatement.
- **Contrôle de flux.** L'émetteur ne peut avoir en vol que la fenêtre du pair : octets envoyés
  moins octets crédités. Une écriture n'étant jamais découpée par la fenêtre, un flux peut la
  dépasser d'une écriture. Le récepteur renvoie `Credit` lorsque l'application consomme les
  données ; une lecture suspendue ne renvoie rien et arrête l'émetteur.
- `Close` termine le flux gracieusement : le récepteur livre ce qu'il a, puis annonce la fin.
  Il n'y a pas de demi-fermeture : après avoir envoyé ou reçu `Close`, un côté n'envoie plus rien
  sur le flux et ignore ce qui arrive encore pour lui.
- `Reset` termine immédiatement le flux ; les données encore en vol sont abandonnées.

## Datagrammes {#datagrams}

Les trames `Datagram` conservent leurs frontières et sont livrées au gestionnaire de leur canal,
ou perdues en son absence. Elles voyagent dans TCP : elles ne sont pas perdues sur le fil,
mais chaque côté peut les abandonner quand sa file est pleine, et elles subissent le blocage
en tête de ligne. Un datagramme dépassant la limite annoncée du récepteur est abandonné.

## Priorités {#priorities}

Les trames sortantes sont mises en file par classe : contrôle (`Hello`, `Open`, `Credit`, `Reset`,
`Ping`, `Pong`, `GoAway`), puis Realtime (flux Realtime et datagrammes), High, Normal, Background.
L'émetteur prend toujours des trames entières dans la classe non vide la plus urgente.
`Close` voyage dans la classe de son flux pour suivre ses données.

## Maintien en vie et fermeture {#liveness-closing}

- Chaque côté envoie périodiquement `Ping` (toutes les 10 s par défaut) et à l'établissement ;
  le pair répond `Pong` avec les mêmes octets. L'aller-retour alimente `LinkMetrics::rttMs`.
- Un côté qui ne reçoit rien avant son délai d'inactivité (30 s par défaut) ferme la session.
- `GoAway` annonce que l'émetteur ferme la connexion ; il envoie ensuite une alerte TLS
  close_notify et ferme le socket. Tout ce qui reste en attente des deux côtés est abandonné.
