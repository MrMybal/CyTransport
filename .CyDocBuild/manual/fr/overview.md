---
id: overview
title: CyTransport
description: Choisir le contrat, un backend et un parcours d'intégration.
section: Pour commencer
order: 0
sourceRevision: 3
previous:
next: build
---

CyTransport est une bibliothèque C++20 destinée aux développeurs qui veulent la même API
de transport pour les tests locaux et la communication réseau. Vos protocoles dépendent d'un
backend, d'une session avec un pair et de flux d'octets. L'application choisit leur implémentation.

Le contrat header-only utilise seulement la bibliothèque standard. Choisissez Loopback pour les
tests dans un processus, UDP chiffré pour le temps réel ou TLS 1.3 sur TCP avec OpenSSL 3 en option.
Les canaux de messages ajoutent des modes de livraison par canal sur tout backend ; Loopback et UDP
proposent aussi une simulation réseau.

## Choisir un point de départ {#start}

- [Compiler et intégrer](doc:build) : cibles CMake, TLS optionnel et paquets installés.
- [Réussir le premier échange](doc:quickstart#example) : un court tutoriel Loopback, puis les appels applicatifs.
- [Comprendre le contrat](doc:contract) : callbacks, durées de vie, contre-pression et fermeture.
- [Utiliser Loopback](doc:loopback) pour les connexions locales et les tests de protocoles applicatifs.
- [Utiliser TLS sur TCP](doc:tls) pour communiquer avec des pairs joignables et authentifiés.
- [Collecter des traces de débogage](doc:build#debug) de l’application et de ses backends avec CyInsightLib.
- [Consulter l'API publique](doc:api) et [résoudre les problèmes courants](doc:troubleshooting).

## Couches {#layers}

```diagram
{"type":"flow","title":"Choisir un backend sous le même contrat de transport","nodes":[{"id":"app","label":"Protocoles applicatifs","x":0,"y":0},{"id":"contract","label":"Contrat CyTransport","x":240,"y":0},{"id":"backend","label":"Loopback / UDP / TLS","x":480,"y":0}],"edges":[{"from":"app","to":"contract"},{"from":"contract","to":"backend"}],"description":"Les protocoles applicatifs utilisent le même contrat. L’application fournit un backend en mémoire, UDP ou TLS."}
```

| Cible | Rôle | Dépendances |
| --- | --- | --- |
| `CyTransport::CyTransport` | Contrat public header-only | Bibliothèque standard C++20 |
| `CyTransport::Loopback` | Deux pairs ou plus dans un processus | Contrat, threads |
| `CyTransport::Udp` | UDP temps réel chiffré, traversée de NAT et relais | Contrat, threads, sockets du système |
| `CyTransport::Channels` | Modes de livraison par canal sur tout backend | Contrat |
| `CyTransport::Tls` | TLS 1.3 sur TCP, optionnel | Contrat, OpenSSL 3, threads |

Les backends QUIC et tunnels Syncthing sont des projets distincts. Réutiliser un certificat
Syncthing donne la même identité au backend TLS ; cela ne lui fait pas parler le protocole réseau
de Syncthing.

## Version et périmètre {#version}

Ce manuel décrit la **0.1.2, en développement**. Les interfaces peuvent changer entre versions
mineures. Le projet est distribué sous [licence MIT](doc:license). Les limites propres à chaque
backend sont présentées dans leurs pages respectives.

```callout
{"type":"tip","title":"Suivre un parcours","body":"Commencez par [compiler et intégrer](doc:build), puis [lancez le tutoriel Loopback](doc:quickstart#example) avant de lire le contrat des callbacks. Les liens Précédent/Suivant suivent ce parcours ; l'arbre reste disponible pour une consultation directe. La recherche peut ouvrir la rubrique pertinente d'une longue page."}
```
