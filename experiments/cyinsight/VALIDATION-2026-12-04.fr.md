# Mise à jour locale de CyInsightLib — 4 décembre 2026

[English](VALIDATION-2026-12-04.md) · [Français](VALIDATION-2026-12-04.fr.md) · [Reproduction](README.fr.md#mises-à-jour-locales-non-publiées)

CyTransport a été recompilé avec la copie de travail locale de CyInsightLib du propriétaire,
comprenant le commit alors non publié `6e7496f16cf5b31169fac6afca0e81165b6affbc`. Cette copie de travail
était propre pendant la validation. Aucune modification des sources CyInsightLib, aucun
téléchargement ni aucun push n’a été nécessaire.

La révision CyTransport de départ était `a5315d1`. Le runtime local était encore en version 0.1.0, mais cette
mise à jour ajoute sites dynamiques, portées explicites, pistes logiques de coroutines, diagnostics
de mauvais usage des portées et enregistrements de trace étendus. L’instrumentation de transport
existante reste compatible au niveau source.

## Configuration locale

Toutes les nouvelles configurations utilisent `FETCHCONTENT_SOURCE_DIR_CYINSIGHTLIB` pointant
directement vers le dossier source local. Les caches CMake confirment ce dossier dans
`CyInsightLib_SOURCE_DIR` ; aucune copie de sources téléchargées n’a été créée. L’application et
les modules des backends ont été recompilés ensemble.

Le fichier `CMakeUserPresets.json` de cet essai, ignoré par Git, définit :

| Preset | Instrumentation | Bibliothèques CyTransport | TLS | Configuration |
| --- | --- | --- | --- | --- |
| `insight-local-on` | ON | Partagées | ON | RelWithDebInfo |
| `insight-local-off` | OFF | Partagées | ON | RelWithDebInfo |
| `insight-local-debug` | ON | Partagées | OFF | Debug |

Ces presets sont propres à la machine ; ils contiennent les chemins des sources et d’OpenSSL et
ne sont pas committés. Lancez leurs étapes de configuration, compilation et test depuis
`experiments/cyinsight`. Le README donne la surcharge portable en ligne de commande. La révision
GitHub publiée reste utilisable dans les autres copies du dépôt.

## Résultats

Windows x64, MSVC 19.40.33821, générateur Visual Studio 2022 ; OpenSSL 3.5.2 existant pour TLS.
Les avertissements de CyTransport et de l’application d’intégration sont bloquants.

| Configuration | Vérifications réussies |
| --- | --- |
| Runtime local, backends partagés, instrumentation ON, TLS inclus | 13/13 tests CTest |
| Runtime local, backends partagés, instrumentation OFF, TLS inclus | 8/8 tests CTest |
| Runtime local, backends partagés, instrumentation ON, Debug sans TLS | 12/12 tests CTest |
| Tests CyInsightLib locaux, consommateur installé et exemple de VM de scripts | 4/4 tests CTest |
| Runtime GitHub initial (`fc67532`), tests de compatibilité après adaptation du banc d’essai | 6/6 tests CTest |

Les vérifications existantes du direct/fichier, de la collecte manuelle, du direct seul, de l’échec
de démarrage, du redémarrage et de la saturation passent. Les quatre modes de livraison sont
vérifiés sur chaque backend : 288 messages par charge avec TLS, ou 192 sans TLS. Le banc d’essai
rejette maintenant aussi un `scope_errors` non nul dans les diagnostics du direct et du fichier
lorsque ce champ existe. Les mêmes sources compilent encore avec le runtime publié, dont les
diagnostics ne l’exposent pas encore.

Les tests propres du runtime couvrent ses nouvelles API de portées explicites et de pistes.
`CyInsightScriptVmExample` passe aussi, avec sites dynamiques de fonctions de scripts et pistes
de coroutines reprises sur différents threads. CyTransport garde son instrumentation C++ existante ;
aucun moteur de script ni ordonnanceur de coroutines n’a été ajouté à la bibliothèque de transport.

Les imports PE confirment que l’application et les quatre DLL des backends résolvent
`CyInsightLib.dll` en mode ON, avec une seule DLL du runtime dans l’arbre de compilation. OFF
supprime cette dépendance des cinq binaires et ne crée aucune capture. Les captures normales
sont relues strictement, sans récupération.

Aucune régression ni aucun défaut du runtime n’a été reproduit dans ces vérifications. Cette
validation est locale sous Windows ; Linux, Android, macOS et le lecteur graphique CyInsights
n’ont pas été exercés dans cette mise à jour. Les [résultats du 2 décembre](VALIDATION.fr.md)
restent disponibles. Aucun GitHub Actions n’a été lancé.

## Vérification de la version 0.1.1 publiée

Plus tard le 4 décembre, la mise à jour a été publiée sous le tag
[CyInsightLib v0.1.1](https://github.com/MrMybal/CyInsightLib/tree/v0.1.1), au commit
`bc844721f2c1be0d037cc506be4f7d0d921329a4`. Ses sources C++ et en-têtes publics sont identiques
à la révision locale testée plus haut ; la publication passe le paquet CMake en 0.1.1 et met à jour
la documentation et les versions demandées par les consommateurs du paquet.

L’essai récupère maintenant `v0.1.1` par défaut, conformément au guide d’intégration actuel. De
nouveaux dossiers de compilation ON et OFF ont téléchargé ce tag directement depuis GitHub, avec
`FETCHCONTENT_SOURCE_DIR_CYINSIGHTLIB` vide. Les deux copies correspondent au commit publié ci-dessus.
Les presets utilisant les sources locales restent disponibles pour de futurs travaux non publiés.

| Configuration GitHub 0.1.1 | Vérifications réussies |
| --- | --- |
| Backends partagés, instrumentation ON, TLS inclus, RelWithDebInfo | 13/13 tests CTest |
| Backends partagés, instrumentation OFF, TLS inclus, RelWithDebInfo | 1/1 test de charge d’intégration |
| Tests du runtime, consommateur du paquet installé 0.1.1 et exemple de VM de scripts | 4/4 tests CTest |

Les imports PE confirment à nouveau la dépendance au runtime en ON et son absence de l’application
et des quatre DLL des backends en OFF. Aucune correction des sources du runtime n’a été nécessaire,
et aucun GitHub Actions n’a été lancé.
