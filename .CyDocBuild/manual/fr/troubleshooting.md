---
id: troubleshooting
title: Résoudre les problèmes
description: Partir du symptôme, vérifier sa cause et confirmer la correction.
section: Dépannage
order: 70
sourceRevision: 2
previous: api
next: license
---

Choisissez le symptôme ci-dessous, effectuez la vérification, puis confirmez le résultat attendu après correction. Distinguez le statut immédiat de l'API d'une erreur asynchrone du callback.

## La connexion ne démarre pas {#connection}

**Vérifier.** Vérifiez le `Status` immédiat de `connect()`. `InvalidArgument` ou `ShuttingDown` signifie que la tentative n'a pas commencé et qu'aucun callback ne suivra. Après un succès, examinez le résultat du callback : `PeerUnreachable` concerne l'adresse/le listener ; `AuthenticationFailed`, la négociation ou l'empreinte attendue ; `Timeout`, la joignabilité et les délais.

**Corriger.** Pour TLS, fournissez un PeerId attendu non nul, une adresse joignable et une paire certificat/clé compatible. Comparez l'empreinte complète, pas `toShortHex()`. Gardez l'état du callback en vie jusqu'à sa complétion. Consultez [l'identité TLS](doc:tls#identity).

**Résultat attendu.** Un statut immédiat réussi est suivi d'exactement un callback contenant une session ou une erreur explicite. Un statut immédiat en échec n'a pas de callback.

## Un flux est refusé ou n'accepte plus les écritures {#stream}

**Vérifier.** Distinguez `ProtocolNotSupported` dans `onClosed` de `BufferFull` renvoyé par `send()`. Vérifiez l'identifiant de protocole du récepteur, ses callbacks et l'état de lecture.

**Corriger.** Enregistrez le même identifiant valide avant d'ouvrir le flux. Pour `BufferFull`, gardez le bloc refusé entier et réessayez depuis `onWritable` ; ne bouclez pas activement et ne bloquez pas un callback. Reprenez une réception suspendue dès qu'elle peut consommer, et utilisez des blocs bornés. Voir le [contrôle de flux](doc:contract#backpressure).

**Résultat attendu.** Le récepteur obtient le flux et ses octets. Après un épisode de tampon plein, `onWritable` permet une nouvelle tentative ou `onClosed` annonce la fin.

## Un datagramme ou le dernier message manque {#delivery}

**Vérifier.** Vérifiez le canal convenu, son gestionnaire et `maxDatagramSize()`. Zéro signifie non pris en charge. Une file pleine peut perdre un datagramme malgré un envoi réussi. Les datagrammes TLS subissent aussi le blocage en tête de ligne de TCP.

**Corriger.** Installez le gestionnaire avant l'envoi et respectez la limite annoncée. Pour un dernier message de flux important, échangez un acquittement applicatif ou terminez le flux avant sa session ; la fermeture de session et shutdown abandonnent les données en attente.

**Résultat attendu.** Un transfert fiable est terminé lorsque le protocole applicatif le confirme. Le seul succès d'envoi d'un datagramme ne prouve jamais son arrivée.

## L'arrêt ou la reconnexion tarde {#shutdown}

**Vérifier.** Identifiez les callbacks bloquants, une résolution DNS système en cours ou une session TLS préférée périmée dont le délai d'inactivité n'est pas encore expiré.

**Corriger.** Gardez les callbacks courts et non bloquants. Shutdown depuis un thread applicatif attend leur retour ; une résolution système TLS peut aussi le retarder. Gérez les tentatives de reconnexion dans l'application et laissez la session périmée atteindre son délai d'inactivité. Voir les [limites TLS](doc:tls#limits).

**Résultat attendu.** Shutdown revient après la fin des callbacks. Une reconnexion produit une nouvelle session quand le pair peut l'accepter ; un ancien handle fermé ne redevient jamais connecté.

## OpenSSL est introuvable {#openssl}

**Vérifier.** Vérifiez `CYTRANSPORT_BUILD_TLS=ON` et la présence d'OpenSSL 3 pour l'architecture, le compilateur et le runtime choisis.

**Corriger.** Fournissez le préfixe d'installation via `OPENSSL_ROOT_DIR`, `CMAKE_PREFIX_PATH` ou une toolchain vcpkg. Séparez les répertoires après un changement de toolchain. CMake ne télécharge pas les dépendances. Voir [activer TLS](doc:build#tls-build).

**Résultat attendu.** La configuration détecte OpenSSL 3 et génère la cible TLS ; les bibliothèques correspondantes sont disponibles à l'édition de liens.
