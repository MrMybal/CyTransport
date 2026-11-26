---
id: overview
title: CyTransport
description: Choisir le contrat, un backend et un parcours d'intégration.
section: Manuel
order: 0
sourceRevision: 1
---

CyTransport est le contrat de transport C++20 de l'écosystème CyLink. Écrivez les
protocoles applicatifs contre trois interfaces, puis choisissez un backend en mémoire ou réseau
dans l'application. Le contrat est header-only et utilise uniquement la bibliothèque standard.

## Choisir un point de départ {#start}

- [Compiler et intégrer](doc:build) : cibles CMake, TLS optionnel et paquets installés.
- [Connecter deux pairs](doc:quickstart) : gestionnaires de protocole, sessions, flux et datagrammes.
- [Comprendre le contrat](doc:contract) : callbacks, durées de vie, contre-pression et fermeture.
- [Utiliser Loopback](doc:loopback) pour les connexions locales et les tests de protocoles applicatifs.
- [Utiliser TLS sur TCP](doc:tls) pour communiquer avec des pairs joignables et authentifiés.
- [Consulter l'API publique](doc:api) et [résoudre les problèmes courants](doc:troubleshooting).

## Couches {#layers}

```diagram
{"type":"flow","title":"Choisir un backend sous le même contrat de transport","nodes":[{"id":"app","label":"Protocoles applicatifs","x":0,"y":0},{"id":"contract","label":"Contrat CyTransport","x":240,"y":0},{"id":"backend","label":"Loopback ou TLS / TCP","x":480,"y":0}],"edges":[{"from":"app","to":"contract"},{"from":"contract","to":"backend"}]}
```

| Cible | Rôle | Dépendances |
| --- | --- | --- |
| `CyTransport::CyTransport` | Contrat public header-only | Bibliothèque standard C++20 |
| `CyTransport::Loopback` | Deux pairs ou plus dans un processus | Contrat, threads |
| `CyTransport::Tls` | TLS 1.3 sur TCP, optionnel | Contrat, OpenSSL 3, threads |

Les backends QUIC et tunnels Syncthing sont des projets distincts. Réutiliser un certificat
Syncthing donne la même identité au backend TLS ; cela ne lui fait pas parler le protocole réseau
de Syncthing.

## Version et périmètre {#version}

Ce manuel décrit la **0.1.1, en développement**. Les interfaces peuvent changer entre versions
mineures. Le projet est distribué sous [licence MIT](doc:license). Les limites propres à chaque
backend sont présentées dans leurs pages respectives.
