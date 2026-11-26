# Notes de version de CyTransport

[English](VERSION.md) · [Français](VERSION.fr.md)

## 0.1.1 — En développement

Il s'agit d'une version des sources, pas d'une livraison binaire stable publiée. Les interfaces
peuvent changer entre versions mineures. Le projet est sous licence MIT.

### Changements

- Ajout du backend optionnel `CyTransport::Tls` avec OpenSSL 3, TLS 1.3 et TCP.
- Ajout de l'épinglage d'empreinte du certificat, de la génération d'identité et du chargement d'identité Syncthing.
- Ajout du multiplexage tramé, des crédits de contrôle de flux, des datagrammes par canal et des pings de maintien en vie.
- Partage du dispatcher entre les implémentations Loopback et TLS.
- Ajout des exemples d'identité TLS, des tests TLS et de l'intégration des composants au paquet installé.
- Compatibilité de l'accès à `Result<T>` en expression constante avec GCC 13.
- Ajout du manuel bilingue hors ligne et harmonisation des README anglais/français.

### Plateformes

| Plateforme / chaîne de compilation | Contrat et Loopback | Backend TLS |
| --- | --- | --- |
| Windows x64, MSVC 19.40 et clang-cl 19 | Compilations statiques et partagées prises en charge | Périmètre MSVC statique/partagé et clang-cl avec OpenSSL 3.5.2 |
| Linux x64, GCC 13.3 et Clang 18 | Périmètre statique/partagé du contrat et de Loopback | Pas encore compilé sous Linux |
| Android NDK r25b/r27c, arm64-v8a et armeabi-v7a | Périmètre de compilation ; aucune exécution sur appareil | Vérification syntaxique uniquement ; demande OpenSSL Android pour l'édition de liens |
| macOS, AppleClang | Cible prévue, pas encore compilée | Pas encore compilé |

### Limites connues

- Un flux se ferme dans les deux sens à la fois ; il n'y a pas de demi-fermeture.
- Rien ne confirme que l'application du pair a consommé les données. Un protocole qui en a besoin
  acquitte à son propre niveau.
- La reconnexion est laissée à l'application : une session perdue n'est pas reprise.
- `TransportError` n'est pas intégré à `std::error_code`.
- AppleClang n'a pas encore été compilé.
- `CyTransport::Tls` n'a ni traversée de NAT ni relais : le pair qui écoute doit être joignable.
- `CyTransport::Tls` ne fait confiance qu'aux identités épinglées : pas d'autorité de certification,
  pas de contrôle d'expiration ni de révocation.
- Après une panne réseau, un pair qui se reconnecte est refusé tant que la session périmée de
  l'autre côté n'a pas expiré (`idleTimeout`), quand cette session périmée est la préférée.
- Une résolution de nom en cours retarde `shutdown()` jusqu'au retour du résolveur du système.

### Signaler un problème

Utilisez le [suivi des problèmes](https://github.com/MrMybal/CyTransport/issues) avec le compilateur,
la plateforme, le backend choisi et une reproduction minimale. Les limites ci-dessus décrivent
le comportement et le périmètre actuels ; elles n'affirment pas que tous les bugs sont identifiés.

## 0.1.0 — Version initiale des sources

- Contrat C++20 header-only : identités de pairs, erreurs, vues d'octets, sessions et flux.
- Backend Loopback en mémoire avec contrôle de flux, datagrammes par canal et priorités.
- Exports de paquet CMake, tests unitaires et démonstration Loopback complète.
