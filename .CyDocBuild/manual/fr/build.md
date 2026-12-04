---
id: build
title: Compiler et intégrer
description: Configurer CMake, choisir les composants et utiliser un paquet installé.
section: Pour commencer
order: 10
sourceRevision: 3
parent: overview
previous: overview#start
next: quickstart#example
---

## Prérequis {#requirements}

- CMake 3.24 ou plus récent.
- Un compilateur et une bibliothèque standard C++20. `std::expected`, `std::format` et
  `std::jthread` ne sont pas utilisés.

## Compiler et tester la bibliothèque C++ {#build}

```sh
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
```

| Option | Défaut | Effet |
| --- | --- | --- |
| `CYTRANSPORT_BUILD_LOOPBACK` | `ON` | Compile `CyTransport::Loopback`. |
| `CYTRANSPORT_BUILD_UDP` | `ON` | Compile `CyTransport::Udp` avec les sockets du système. |
| `CYTRANSPORT_BUILD_CHANNELS` | `ON` | Compile `CyTransport::Channels`. |
| `CYTRANSPORT_BUILD_TLS` | `OFF` | Compile `CyTransport::Tls`. Demande OpenSSL 3 ; rien n'est téléchargé. |
| `CYTRANSPORT_BUILD_TESTS` | `ON` si projet racine | Compile les tests unitaires. |
| `CYTRANSPORT_BUILD_EXAMPLES` | `ON` si projet racine | Compile les programmes de `examples/`. |
| `CYTRANSPORT_INSTALL` | `ON` si projet racine | Génère les règles d'installation et de paquet. |
| `CYTRANSPORT_WARNINGS_AS_ERRORS` | `OFF` | Fait échouer la compilation sur un avertissement. |

Android utilise le fichier de toolchain du NDK ; le preset `android-arm64` attend `ANDROID_NDK_HOME`
et Ninja.

## Intégrer un paquet installé {#integrate}

Paquet installé :

```sh
cmake --preset release
cmake --build --preset release
cmake --install build/release --config Release --prefix <préfixe>
```

```cmake
find_package(CyTransport 0.1 CONFIG REQUIRED)                   # le contrat
find_package(CyTransport 0.1 CONFIG REQUIRED COMPONENTS Loopback) # le contrat et le loopback
find_package(CyTransport 0.1 CONFIG REQUIRED COMPONENTS Tls)      # le contrat et TLS sur TCP

find_package(CyTransport 0.1 CONFIG REQUIRED COMPONENTS Udp Channels)

target_link_libraries(cyptchat PUBLIC CyTransport::CyTransport)
target_link_libraries(cyptchat_tests PRIVATE CyTransport::Loopback)
```

En sous-répertoire (tests, exemples et règles d'installation sont alors désactivés par défaut) :

```cmake
add_subdirectory(external/CyTransport)
target_link_libraries(cyptchat PUBLIC CyTransport::CyTransport)
```

`tests/package` est un consommateur autonome qui vérifie le paquet installé.

## Activer TLS {#tls-build}

Installez OpenSSL 3 pour la même architecture et le même runtime que votre chaîne C++.
CMake ne le télécharge jamais. Avec un paquet déjà trouvable via `CMAKE_PREFIX_PATH`, configurez :

```sh
cmake --preset dev -DCYTRANSPORT_BUILD_TLS=ON
cmake --build --preset dev
ctest --preset dev
```

Si la détection demande une indication, passez `-DOPENSSL_ROOT_DIR=<préfixe-openssl>` avec le
véritable préfixe d'installation, ou utilisez votre toolchain vcpkg. Séparez les répertoires de
compilation pour les différents compilateurs et configurations statiques/partagées. Passez
`-DBUILD_SHARED_LIBS=ON` pour des backends partagés. Les définitions de compilation de la cible
TLS décrivent automatiquement l'import/export des DLL.

Pour installer un paquet avec TLS, configurez le preset `release` avec
`-DCYTRANSPORT_BUILD_TLS=ON`, puis compilez et installez comme ci-dessus. Un paquet installé
contenant TLS demande aussi qu'OpenSSL soit trouvable lors du chargement par un consommateur.

## Exemples et périmètre {#examples}

`CyTransportLoopbackDemo` est construit lorsque Loopback et les exemples sont activés.
Les exemples TLS construisent `CyTransportTlsIdentity` ; UDP ajoute `CyTransportUdpGameDemo` et
`CyTransportUdpBench`. Avec un générateur à configuration
unique, les exécutables sont dans le `bin/` du répertoire de compilation ; Visual Studio y ajoute
`Debug/` ou `Release/`.

Windows couvre tous les backends. Contrat, Loopback, UDP et Channels sont aussi couverts sous
Linux x64 et Android arm64 ; TLS est actuellement couvert sous Windows et demande une compilation
compatible d’OpenSSL pour les autres cibles. macOS reste non vérifié. L’intégration CyInsight est
validée sous Windows x64.


## Collecter des traces de débogage {#debug}

L’application optionnelle dans `experiments/cyinsight` récupère CyInsightLib `v0.1.1` depuis GitHub.
Configurez-la séparément de la compilation normale de la bibliothèque :

```sh
cmake -S experiments/cyinsight -B build/insight-trace -DCMAKE_BUILD_TYPE=Debug -DBUILD_SHARED_LIBS=ON -DFETCHCONTENT_SOURCE_DIR_CYINSIGHTLIB=
cmake --build build/insight-trace --config Debug
ctest --test-dir build/insight-trace -C Debug
```

L’application possède une session commune à ses backends. Ses vérifications écrivent
`integration.cytrace` dans le dossier de compilation et valident les instantanés en direct et le
contenu des captures. Ouvrez la capture dans CyInsights pour examiner les temps. Utilisez un autre
dossier avec `-DCYTRANSPORT_INSIGHT_TRACE=OFF` pour comparer la même charge sans liaison au runtime.
Les compilations normales de CyTransport ne demandent pas CyInsightLib. Consultez le
[README d’intégration](https://github.com/MrMybal/CyTransport/blob/main/experiments/cyinsight/README.fr.md)
pour TLS, les surcharges vers les sources locales et les modes de collecte.
