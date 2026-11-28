---
id: license
title: Licence et composants
description: Distinguer la licence du projet, la dépendance TLS optionnelle et les outils de documentation.
section: Référence
order: 80
sourceRevision: 2
previous: troubleshooting
next:
---

## Licence du projet {#project}

CyTransport est sous licence MIT, copyright 2026 Cyberalien. Conservez la mention de copyright
et la permission dans les copies ou parties substantielles du logiciel. Le texte complet de la
licence du projet se trouve dans le fichier `LICENSE` du dépôt.

## Composants {#components}

| Composant | Licence | Périmètre |
| --- | --- | --- |
| CyTransport | MIT | Sources du contrat et des backends Loopback et TLS |
| OpenSSL 3 | Apache-2.0 | Dépendance externe du backend TLS optionnel ; inutile au contrat et à Loopback |
| CyDoc 0.2.0 | MIT | Ce lecteur de documentation généré ; séparé du runtime C++ |
| marked, PrismJS, esbuild | MIT | Outils de compilation et de regroupement de la documentation ; aucune dépendance C++ |

Les notices complètes accompagnent ce lecteur sous `DocData/assets/notices/`. Lors de la
distribution d'une application liée à TLS, conservez les notices de la compilation d'OpenSSL
effectivement livrée. Cet index ne remplace pas les notices complètes.
