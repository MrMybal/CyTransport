---
id: troubleshooting
title: Résoudre les problèmes
description: Diagnostiquer les connexions, la contre-pression, la livraison et la fermeture.
section: Manuel
order: 70
sourceRevision: 1
parent: overview
---

## La connexion ne démarre pas {#connection}

Vérifiez le `Status` immédiat de `connect()`. `InvalidArgument` et `ShuttingDown` signifient
qu'aucun callback ne suivra. Après un succès, gardez l'état capturé en vie jusqu'à son unique
complétion. Pour TLS, donnez un PeerId attendu non nul, une adresse joignable et une paire
certificat/clé qui correspond.

`PeerUnreachable` oriente vers l'adresse, le listener ou le chemin réseau. `AuthenticationFailed`
oriente vers la négociation d'identité ou l'épinglage de l'empreinte. Vérifiez l'empreinte complète
du certificat attendu, pas sa forme abrégée des journaux. `Timeout` demande de contrôler la
réactivité du pair et les délais configurés.

## Un flux est refusé ou n'accepte plus les écritures {#stream}

Enregistrez le même identifiant de protocole valide côté récepteur avant d'ouvrir le flux.
`ProtocolNotSupported` arrive de façon asynchrone par `onClosed` si aucun gestionnaire n'est enregistré.

Pour `BufferFull`, conservez le bloc refusé entier et réessayez depuis `onWritable`. Ne bouclez
pas activement et ne bloquez pas un callback du backend en attendant. Si le récepteur a appelé
`setReadEnabled(false)`, reprenez la lecture lorsque l'application peut consommer les données
en tampon. Découpez les gros transferts en blocs bornés.

## Un datagramme ou le dernier message manque {#delivery}

Installez un gestionnaire sur le canal convenu et respectez `maxDatagramSize()`. Zéro signifie
que les datagrammes ne sont pas pris en charge. Une file pleine peut perdre un datagramme malgré
un statut d'envoi réussi. Avec TLS, les datagrammes partagent aussi l'ordre et le blocage en tête de ligne de TCP.

La fermeture de session et l'arrêt du backend abandonnent les données en attente. Pour un dernier
message important, échangez un acquittement applicatif ou terminez son flux avant la session.

## L'arrêt ou la reconnexion tarde {#shutdown}

Gardez les callbacks courts et non bloquants. Un arrêt depuis un thread applicatif attend leur fin.
La résolution de noms TLS utilise le résolveur système et peut retarder la destruction tant qu'une
recherche est en cours. Une session TLS préférée devenue périmée peut persister jusqu'à son délai
d'inactivité ; la reconnexion est gérée par l'application.

## OpenSSL est introuvable {#openssl}

Activez `CYTRANSPORT_BUILD_TLS`, installez OpenSSL 3 pour l'architecture et le runtime choisis,
puis configurez son préfixe via `OPENSSL_ROOT_DIR`, `CMAKE_PREFIX_PATH` ou une toolchain vcpkg.
Utilisez un nouveau répertoire de compilation après un changement de toolchain.
La configuration ne télécharge pas les dépendances.
