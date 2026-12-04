# Notes de version de CyTransport

[English](VERSION.md) · [Français](VERSION.fr.md)

## 0.1.2 — En développement

Cette mise à jour des sources ajoute une instrumentation de débogage optionnelle. Le projet reste
sous licence MIT ; l’API publique de transport et les protocoles réseau gardent le comportement 0.1.1.

### Instrumentation de débogage

- Ajout d’une application optionnelle utilisant un runtime CyInsightLib partagé entre Loopback,
  UDP, Channels et TLS optionnel, avec une session possédée par l’application.
- Dépendance GitHub figée sur CyInsightLib `v0.1.1` ; les surcharges vers les sources locales restent
  disponibles pour tester les changements non publiés.
- Ajout de portées de mesure aux opérations des backends, à la livraison des flux/messages et
  au dispatch des callbacks.
- Ajout à l’exemple d’intégration des instantanés en direct, de la relecture stricte des captures,
  des contrôles ON/OFF, de l’échec de démarrage, de la collecte manuelle, du redémarrage de session
  et des pertes dues aux buffers bornés.
- Contrôle des diagnostics de mauvais usage des portées lorsqu’ils sont disponibles ; la compilation
  normale reste indépendante de CyInsightLib. L’intégration est actuellement validée sous Windows x64.
- Mise à jour du README bilingue, des métadonnées de version et du manuel hors ligne.

Consultez le [guide d’intégration](experiments/cyinsight/README.fr.md) pour compiler l’application de
débogage et le [périmètre des plateformes](#plateformes) pour les backends existants.

## 0.1.1 — En développement

Il s'agit d'une version des sources, pas d'une livraison binaire stable publiée. Les interfaces
peuvent changer entre versions mineures. Le projet est sous licence MIT.

### Changements

- Ajout du backend temps réel `CyTransport::Udp` (`CYTRANSPORT_BUILD_UDP`, activé par défaut), sans
  dépendance externe : sockets natifs non bloquants Winsock 2 / BSD, double pile IPv4/IPv6.
- Les datagrammes UDP partent dans leur propre paquet, avant les données de flux et hors fenêtre de
  congestion : aucun blocage en tête de ligne. La limite par défaut de 1200 octets garde les paquets
  sous la MTU minimale d'IPv6 ; `maxPacketSize` et `maxDatagramSize` sont configurables.
- Flux UDP : numéros de paquets, acquittements avec bitmap sélectif de 64 bits, retransmission
  rapide, délai de sonde adaptatif (lissage RFC 6298), contrôle de flux exact `BufferFull` /
  `onWritable`, ordonnancement strict par `StreamPriority`, contrôle de congestion de type BBR et
  lissage du débit (pacing).
- Sécurité UDP : poignée de main Noise IK avec épinglage du PeerId (`AuthenticationFailed` en cas
  d'écart), cookie anti-usurpation sans état, ChaCha20-Poly1305 avec protection contre le rejeu ;
  X25519, BLAKE2s et ChaCha20-Poly1305 sont implémentés en C++20 portable et vérifiés avec les
  vecteurs de test des RFC. `UdpSecurity::PlaintextLanOnly` est un mode en clair explicite, limité
  au réseau local, pour le débogage et les mesures.
- Les métriques de lien UDP sont mesurées : RTT lissé, variation du RTT comme gigue, taux de perte
  sur les 256 derniers paquets, bande passante estimée par débit de livraison ; maintien en vie et
  `Timeout` propre en cas de silence.
- Ajout de `NetworkSimConfig` (`<CyTransport/NetworkSim.hpp>`) : latence, gigue, perte, duplication,
  réordonnancement et plafond de débit avec graine déterministe, pour `CyTransport::Loopback`
  (`LoopbackOptions::networkSim`, `setLoopbackNetworkSim()`) et `CyTransport::Udp`
  (`UdpOptions::networkSim`, `UdpBackend::setNetworkSim()`), modifiable à chaud, sans coût désactivé.
- Ajout de la suite de conformité UDP, du test `UdpNetworkSimRegression` (un flux livre chaque octet
  sous 10 % de perte et de la gigue pendant que les datagrammes gardent la latence du lien), de tests
  unitaires des mécanismes internes UDP, des tests de simulation Loopback, de la spécification du
  protocole UDP et du composant de paquet `Udp`.
- Datagrammes UDP jusqu'à 65535 octets (`maxDatagramSize`) : un datagramme plus grand qu'un paquet
  est fragmenté et livré entier ou pas du tout ; la limite ne dépend plus de la taille des paquets.
- Traversée de NAT UDP : un backend créé avec `rendezvousServer` introduit les pairs enregistrés
  auprès de lui (`rendezvousPeer`, `rendezvousAddress`), qui percent alors leurs NAT et se
  connectent par leur seul PeerId ; en cas d'échec (`holePunchTimeout`) ou par choix
  (`relayPolicy`), le serveur relaie la session, qui reste chiffrée de bout en bout.
- Le contrôle de congestion UDP mesure le RTT minimal sur les seuls acquittements, démarre à
  10 paquets et a une phase ProbeRTT toutes les 2,5 s : des flux concurrents convergent vers des
  parts égales.
- Reconnexion UDP : un pair qui a perdu sa session (redémarrage, expiration) remplace aussitôt la
  session périmée, et des connexions croisées réessaient quand la direction préférée échoue.
- Ajout de `CyTransport::Channels` (`CYTRANSPORT_BUILD_CHANNELS`) : canaux de messages avec les
  modes de livraison du réseau de jeu, non fiable, non fiable séquencé (le plus récent gagne),
  fiable ordonné et fiable non ordonné, sur n'importe quel backend.
- Ajout de `CyTransportUdpBench`, qui mesure débit utile, ping et métriques de lien entre deux
  machines, de l'exemple `udp_game_demo` et d'un workflow CI pour Linux (GCC, Clang), macOS et
  Windows.
- Ajout du backend optionnel `CyTransport::Tls` avec OpenSSL 3, TLS 1.3 et TCP.
- Ajout de l'épinglage d'empreinte du certificat, de la génération d'identité et du chargement d'identité Syncthing.
- Ajout du multiplexage tramé, des crédits de contrôle de flux, des datagrammes par canal et des pings de maintien en vie.
- Partage du dispatcher entre les implémentations Loopback et TLS.
- Ajout des exemples d'identité TLS, des tests TLS et de l'intégration des composants au paquet installé.
- Compatibilité de l'accès à `Result<T>` en expression constante avec GCC 13.
- Ajout du manuel bilingue hors ligne et harmonisation des README anglais/français.

### Plateformes

| Plateforme / chaîne de compilation | Contrat et Loopback | Backend UDP | Backend TLS |
| --- | --- | --- | --- |
| Windows x64, MSVC 19.40 et clang-cl 19 | Compilations statiques et partagées prises en charge | Compilations MSVC statique (avec AddressSanitizer) et clang-cl partagée testées ; Channels aussi | Périmètre MSVC statique/partagé et clang-cl avec OpenSSL 3.5.2 |
| Linux x64, GCC 13.3 (Ubuntu 24.04) | Périmètre statique/partagé du contrat et de Loopback | Toutes les suites passent, avertissements bloquants ; mesuré face à Windows sur un réseau virtuel | Pas encore compilé sous Linux |
| Android 14 sur Meta Quest 3 (arm64-v8a), NDK r27c | Toutes les suites passent sur l'appareil | Toutes les suites passent sur l'appareil | Non compilé |
| Android NDK r25b, arm64-v8a et armeabi-v7a | Périmètre de compilation | Périmètre de compilation avec avertissements bloquants | Vérification syntaxique uniquement ; demande OpenSSL Android pour l'édition de liens |
| macOS, AppleClang | Dans le workflow CI, pas encore exécuté | Dans le workflow CI, pas encore exécuté | Pas encore compilé |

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
- Sur `CyTransport::Tls`, après une panne réseau, un pair qui se reconnecte est refusé tant que la
  session périmée de l'autre côté n'a pas expiré (`idleTimeout`), quand cette session périmée est la
  préférée.
- Une résolution de nom en cours retarde `shutdown()` jusqu'au retour du résolveur du système.
- `CyTransport::Udp` ne découvre pas la MTU du chemin (les paquets restent sous `maxPacketSize`) et
  ne renouvelle pas les clés au cours d'une session.
- Le perçage de NAT et le relais ont été testés sur une seule machine et entre une machine et une
  machine virtuelle, pas à travers de vrais NAT. Une session relayée le reste : elle ne bascule pas
  sur un chemin direct qui s'ouvrirait ensuite. Le serveur de rendezvous ne limite pas le débit et
  relaie pour tout pair qui a une session avec lui ; il sait quels pairs se parlent, pas ce qu'ils
  se disent.
- Les messages de poignée de main `Reject` et `CookieReply` ne sont pas authentifiés : un attaquant
  qui voit passer une initiation peut faire échouer cette tentative, comme il le pourrait en
  supprimant des paquets.
- Un répondeur UDP refuse les initiations dont l'horodatage (horloge murale) n'est pas plus récent
  que le dernier accepté de ce pair : un pair dont l'horloge recule ne peut se reconnecter qu'une
  fois rattrapée, ou après redémarrage du répondeur. Le répondeur garde un tel enregistrement par
  pair déjà connecté.
- `UdpSecurity::PlaintextLanOnly` n'authentifie rien : le PeerId annoncé est cru sur parole.
- Le contrôle de congestion UDP est un BBR simplifié. Il a été mesuré sur des goulots simulés
  (partage équitable, file bornée) et sur un réseau virtuel, pas face à TCP ou d'autres piles sur
  Internet. Les transferts de masse cèdent environ 4 % de débit à ProbeRTT.
- Channels : un message fiable non ordonné ouvre son propre flux, donc beaucoup de messages en vol
  coûtent autant de flux ; un message fiable est copié une fois de plus, pour être tramé.
- Les temporisations ont la granularité du système. Sous Windows elle est d'environ 15 ms, sauf si
  le processus augmente la résolution du minuteur ; les délais simulés et le rythme des
  acquittements le reflètent.
- Sur `CyTransport::Loopback`, le simulateur retarde les écritures de flux et transforme les pertes
  en délais de retransmission ; seuls les datagrammes sont réellement perdus, dupliqués ou
  réordonnés.

### Signaler un problème

Utilisez le [suivi des problèmes](https://github.com/MrMybal/CyTransport/issues) avec le compilateur,
la plateforme, le backend choisi et une reproduction minimale. Les limites ci-dessus décrivent
le comportement et le périmètre actuels ; elles n'affirment pas que tous les bugs sont identifiés.

## 0.1.0 — Version initiale des sources

- Contrat C++20 header-only : identités de pairs, erreurs, vues d'octets, sessions et flux.
- Backend Loopback en mémoire avec contrôle de flux, datagrammes par canal et priorités.
- Exports de paquet CMake, tests unitaires et démonstration Loopback complète.
