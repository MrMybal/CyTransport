# Validation de l’intégration CyInsightLib — 2 décembre 2026

[English](VALIDATION.md) · [Français](VALIDATION.fr.md) · [Reproduction](README.fr.md)

Aucun défaut du runtime CyInsightLib ni aucune régression CyTransport n’a été reproduit dans cette
intégration Windows. L’essai est isolé sur `codex/cyinsight-integration`, à partir de CyTransport
`a685a9d`. Il ne modifie pas `main` et ne publie pas d’API d’instrumentation installée.

## Révisions et environnement

- Guide : CyInsightLib `main`, commit `3f8c9f4273372006e6fb051f60b3a90e4671e704`.
- Runtime : révision `fc67532b4e4d4a848820e537b594ccb003ef3895` figée par le guide.
  La comparaison avec la révision du guide ne montre aucun changement C++ ni CMake.
- Windows x64, MSVC 19.40.33821, générateur Visual Studio 2022 ; avertissements bloquants pour
  CyTransport et l’application d’intégration. Les en-têtes publics sont compilés individuellement.
- Les configurations TLS utilisent OpenSSL 3.5.2 déjà présent. Aucune dépendance n’a été installée
  dans le système. Debug couvre Loopback, UDP et Channels ; TLS est couvert en RelWithDebInfo.

## Résultats

| Configuration | Vérifications réussies |
| --- | --- |
| Compilation normale de CyTransport, sans dépendance CyInsight, TLS inclus | 7/7 suites CTest existantes |
| Bibliothèques CyTransport statiques, runtime CyInsight partagé, RelWithDebInfo, TLS inclus | 7/7 suites existantes et 6/6 tests d’intégration, exécutés séparément |
| Quatre bibliothèques CyTransport partagées, runtime partagé unique, RelWithDebInfo | 13/13 tests CTest |
| Quatre bibliothèques CyTransport partagées, instrumentation OFF, RelWithDebInfo | 8/8 tests CTest |
| Trois bibliothèques CyTransport partagées, instrumentation ON, Debug, TLS désactivé | 12/12 tests CTest |
| Tests propres de CyInsightLib avec runtime partagé, RelWithDebInfo | 3/3 tests, dont macros désactivées et consommateur du paquet installé |

Les tests de capture et de redémarrage de session ont aussi réussi dix exécutions consécutives
chacun avec les bibliothèques partagées. Les quatre modes de livraison ont été exercés sur chaque
backend activé. Une capture de référence avec TLS contenait 2 533 événements de 11 threads,
72 frames complètes et 288 messages vérifiés, sans perte signalée. Le nombre d’événements dépend
du déroulement des threads et peut varier entre exécutions.

Le direct et la relecture stricte du fichier vérifient les portées de l’application, des backends,
des canaux et du dispatch, les durées, les frames complètes, les logs, le compteur exact de messages,
les totaux d’événements et les champs d’erreur/pertes. Collecte manuelle, direct seul et redémarrage
du même objet session passent aussi. Lorsque le fichier ne peut pas être créé, les 288 messages
arrivent quand même. Avec un buffer volontairement limité à deux événements, les pertes concordent
et le fichier de capture reste complet et lisible.

L’inspection des imports PE trouve `CyInsightLib.dll` dans l’application et les quatre DLL des
backends en mode ON, avec une seule DLL du runtime dans l’arbre de compilation. OFF supprime cette
dépendance des cinq binaires, n’évalue aucun argument de macro désactivée et ne produit pas de capture.

La configuration partagée ON a utilisé le véritable téléchargement FetchContent depuis GitHub,
sur la révision figée. Les autres configurations ont réutilisé la surcharge vers les sources locales.
La configuration normale de CyTransport génère ses exports de paquet sans récupérer ni lier CyInsightLib.

## Contraintes d’intégration

L’application doit posséder une seule session, fermer les portées mesurées et rejoindre les
producteurs avant l’arrêt ou le déchargement des modules. Tous les modules partagés doivent résoudre
le même runtime, avec compilateur, architecture et runtime C/C++ compatibles. Les implémentations
CyTransport ne démarrent jamais de session et n’ouvrent aucun fichier.

Les frames sont communes au processus, pas propres à chaque thread ou backend. Une boucle
applicative unique doit en piloter les limites. La collecte bornée peut perdre des événements :
surveillez les champs de pertes/erreur, dimensionnez les buffers et collectez assez souvent en mode
manuel. OFF supprime la liaison au runtime, mais la recette FetchContent du guide peut encore
télécharger et compiler les cibles inutilisées de la dépendance.

Cette validation couvre le trafic local sous Windows. Linux, Android, macOS, les sanitizers,
l’affichage graphique dans CyInsights, les vrais chemins NAT et le surcoût de l’instrumentation
n’ont pas été testés dans cet essai. Aucun GitHub Actions n’a été lancé. Captures, sources téléchargées
et artefacts de compilation restent ignorés par Git.
