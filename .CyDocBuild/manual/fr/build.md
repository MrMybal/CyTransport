---
id: build
title: Compiler et intégrer
description: Configurer CMake, choisir les composants et utiliser un paquet installé.
section: Pour commencer
order: 10
sourceRevision: 2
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
Les exemples TLS construisent `CyTransportTlsIdentity`. Avec un générateur à configuration
unique, les exécutables sont dans le `bin/` du répertoire de compilation ; Visual Studio y ajoute
`Debug/` ou `Release/`.

Windows prend en charge les deux backends. Le contrat et Loopback fonctionnent aussi avec
GCC/Clang sous Linux ; le périmètre de compilation actuel du backend TLS est Windows.
Android dispose d'une couverture de compilation pour le contrat/Loopback ; TLS demande une
compilation compatible d'OpenSSL avant l'édition de liens. macOS est une cible prévue sans
couverture de compilation pour le moment.
