# Essai d’intégration de CyInsightLib

[English](README.md) · [Français](README.fr.md) · [Validation initiale](VALIDATION.fr.md) · [Mise à jour locale](VALIDATION-2026-12-04.fr.md)

Cette application teste une session CyInsightLib pilotée par l’application, commune aux backends
Loopback, UDP chiffré, Channels et TLS optionnel de CyTransport. Elle suit le
[guide d’intégration](https://github.com/MrMybal/CyInsightLib/blob/main/docs/Integration.md),
avec la dépendance GitHub par défaut figée sur le tag publié `v0.1.1` comme recommandé.
Les mises à jour locales non publiées peuvent remplacer cette dépendance sans changer la révision GitHub.

La compilation habituelle de CyTransport ne demande aucune dépendance CyInsight. L’instrumentation
reste privée à l’implémentation : aucune API ni aucun en-tête public ne change. L’essai désactive
l’installation de paquets ; il s’agit d’une intégration de développement, pas d’une API
d’instrumentation installée.

## Compiler et exécuter

Depuis la racine du dépôt CyTransport, utilisez CMake 3.24+, un compilateur C++20, Git et un accès
au dépôt CyInsightLib. Gardez les identifiants dans le gestionnaire Git existant.

```sh
cmake -S experiments/cyinsight -B build/insight-on -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBUILD_SHARED_LIBS=ON -DFETCHCONTENT_SOURCE_DIR_CYINSIGHTLIB=
cmake --build build/insight-on --config RelWithDebInfo
ctest --test-dir build/insight-on -C RelWithDebInfo --output-on-failure
```

Les bibliothèques CyTransport gardent le choix `BUILD_SHARED_LIBS` ; CyInsightLib est toujours
partagée. Une seule DLL du runtime est placée à côté de l’application et des DLL des backends sous
Windows. L’application possède la session et rejoint les threads des backends avant de l’arrêter.
Pour Debug, utilisez `--config Debug` et `-C Debug`, ou configurez `CMAKE_BUILD_TYPE=Debug`
avec un générateur mono-configuration.

Ajoutez `-DCYTRANSPORT_BUILD_TLS=ON` pour inclure TLS ; fournissez OpenSSL 3 avec les réglages
habituels `OPENSSL_ROOT_DIR` ou de toolchain. Alignez architecture, compilateur et runtime C/C++
entre l’application, les backends, CyInsightLib et OpenSSL.

## Mises à jour locales non publiées

Pointez CMake directement vers la copie de travail pour tester CyInsightLib avant sa publication :

```sh
cmake -S experiments/cyinsight -B build/insight-local-on -DBUILD_SHARED_LIBS=ON -DFETCHCONTENT_SOURCE_DIR_CYINSIGHTLIB=/absolute/path/to/CyInsightLib
cmake --build build/insight-local-on --config RelWithDebInfo
ctest --test-dir build/insight-local-on -C RelWithDebInfo --output-on-failure
```

Remplacez le chemin d’exemple par la copie locale. Ses fichiers actuels, y compris les changements
non committés, sont utilisés directement ; `GIT_TAG` ne choisit pas leur révision. Aucun téléchargement
de dépendance ni push n’est nécessaire. Utilisez la même surcharge en ON, OFF et Debug, puis
recompilez ensemble l’application et tous les modules instrumentés dans des dossiers distincts.

Les chemins propres à la machine peuvent rester dans
`experiments/cyinsight/CMakeUserPresets.json`, ignoré par Git. Lorsqu’ils sont présents, les presets
`insight-local-on`, `insight-local-off` et `insight-local-debug` préparés pour cette validation
s’utilisent depuis ce dossier avec `cmake --preset <nom>`, `cmake --build --preset <nom>` et
`ctest --preset <nom>`.

Le [rapport du 4 décembre](VALIDATION-2026-12-04.fr.md) décrit les tests locaux et la publication 0.1.1.
Pour revenir à GitHub, videz la surcharge en cache avec `-DFETCHCONTENT_SOURCE_DIR_CYINSIGHTLIB=`
comme dans les commandes de compilation principales, ou utilisez un nouveau dossier de compilation.
Le [rapport initial](VALIDATION.fr.md) conserve la révision plus ancienne utilisée le 2 décembre.

## Comparer les modes ON et OFF

```sh
cmake -S experiments/cyinsight -B build/insight-off -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBUILD_SHARED_LIBS=ON -DCYTRANSPORT_INSIGHT_TRACE=OFF -DFETCHCONTENT_SOURCE_DIR_CYINSIGHTLIB=
cmake --build build/insight-off --config RelWithDebInfo
ctest --test-dir build/insight-off -C RelWithDebInfo --output-on-failure
```

OFF utilise les vrais en-têtes CyInsight avec `CYINSIGHTLIB_ENABLED=0` : les arguments des macros
ne sont pas évalués, le même travail de transport s’exécute et ni l’application ni les backends ne
dépendent du runtime CyInsight. Comme dans la recette du guide, la configuration récupère encore
la dépendance et la compilation par défaut peut construire ses cibles inutilisées. OFF ne garantit
pas une première compilation sans réseau.

## Ce que vérifient les tests

Chaque charge de travail envoie un message vérifié par mode de livraison et par frame : non fiable,
séquencé, fiable ordonné et fiable non ordonné. Chaque backend exécute 24 frames : 48 frames /
192 messages sans TLS, ou 72 frames / 288 messages avec TLS. Le trafic reste sur cette machine ;
UDP utilise son chiffrement par défaut. Les clés éphémères restent en mémoire et les charges utiles
contiennent des données de test générées.

| Test CTest | Comportement attendu |
| --- | --- |
| `CyTransport.Insight` | Portées de l’application, des backends, du dispatch et des canaux dans un instantané commun et un `.cytrace` lisible ; frames, logs, compteurs et totaux du fichier concordants ; aucune perte |
| `CyTransport.InsightStartFailure` | Un dossier de capture invalide fait échouer `Start` ; tout le travail de transport se termine quand même |
| `CyTransport.InsightManual` | Même validation avec `background_thread=false` et `Pump()` explicite |
| `CyTransport.InsightRestart` | Deux captures avec le même objet session ; frames et compteurs repartent de zéro |
| `CyTransport.InsightLiveOnly` | Un nom de fichier vide collecte le direct sans écrire de capture |
| `CyTransport.InsightOverflow` | Un buffer de deux événements sature volontairement ; les pertes concordent entre l’instantané et le fichier complet et lisible |

Les suites CyTransport existantes et les vérifications autonomes des en-têtes publics sont également
compilées. OFF exécute seulement le test de charge d’intégration et les suites existantes ; il vérifie
qu’aucune capture n’est écrite. Pour ne relancer que l’intégration, ajoutez `-R CyTransport.Insight`
à la commande CTest.

## Captures et interprétation

Les captures sont écrites dans le dossier de compilation choisi : `integration.cytrace`,
`manual.cytrace`, `restart.cytrace`, `restart.cytrace.restart.cytrace` et `overflow.cytrace`.
Ouvrez-les dans CyInsights ; les tests les valident indépendamment avec `CyInsightLib::Trace`,
récupération désactivée. Les dossiers de compilation et leurs captures restent hors du suivi Git.

Les frames sont communes au processus. Une seule boucle applicative doit piloter
`CYI_FRAME_BEGIN/END` ; les portées des threads rejoignent la frame active. Chaque boucle de backend
ne doit pas piloter ses propres limites de frames superposées. Les durées sont des temps écoulés :
`App/Exchange` inclut donc l’attente des callbacks de transport.

La collecte est bornée : surveillez `dropped`, `oversized`, `live_dropped`, `history_misses` et `error`.
Le test normal utilise des buffers plus grands que les valeurs par défaut de CyInsightLib pour
conserver toutes les mesures ; le test de saturation vérifie volontairement le chemin des pertes.
Un collecteur manuel dans une application durable doit appeler `Pump()` régulièrement, hors du
travail mesuré. Ce petit essai peut collecter après sa charge car ses buffers la contiennent.

La validation Windows x64 est décrite dans [VALIDATION.fr.md](VALIDATION.fr.md) et le
[rapport de mise à jour locale](VALIDATION-2026-12-04.fr.md). Cet essai n’a pas
encore été validé sous Linux, Android, macOS ni avec le lecteur graphique CyInsights. Il ne mesure
pas le surcoût de l’instrumentation. CyTransport et
[CyInsightLib](https://github.com/MrMybal/CyInsightLib/blob/v0.1.1/LICENSE)
sont sous licence MIT ; aucune source ni aucun binaire de dépendance n’est embarqué ici.
