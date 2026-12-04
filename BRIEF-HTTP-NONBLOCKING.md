# Brief de reprise : HTTP réactif pendant les échanges avec le chauffage

## Dépôt et point de départ

Travailler sur le fork **https://github.com/rclsilver/BSB-LAN**, branche **http-nonblocking** :

```sh
git clone --branch http-nonblocking https://github.com/rclsilver/BSB-LAN.git
cd BSB-LAN
```

Cette branche part du commit `92843113cce0ad87ac3c6fae6a340ee367f4fa49`, version **5.1.54-20261201222737**. Elle contient uniquement ce brief en plus du code de départ. Aucune solution non bloquante n’est encore implémentée.

## Demande

Faire évoluer **BSB-LAN dans son ensemble** pour que les échanges avec le système de chauffage ne monopolisent plus le traitement HTTP. Cela concerne aussi les périodes sans réponse du chauffage, les nouvelles tentatives et la journalisation périodique.

Ce travail n’est pas une adaptation Olimex. Un ESP32-PoE-ISO a servi à constater le problème, mais l’amélioration doit rester applicable aux plateformes et protocoles pris en charge par le projet. Ne pas introduire de dépendance obligatoire à FreeRTOS, à un second cœur ou à un GPIO particulier.

## Situation observée

Sur le firmware actuel, avec Ethernet fonctionnel, MQTT connecté et aucun chauffage détecté, l’API de configuration HTTP a répondu après environ **18 à 24 secondes**. Elle répond donc même sans chauffage, mais les traitements synchrones retardent son exécution. Le scénario utilisait une liste de **37 paramètres**, journalisés toutes les **10 secondes** ; ce sont des données de reproduction, pas des constantes à introduire dans le projet.

La compilation et le démarrage de cette version ont été validés sur un ESP32-PoE-ISO 4 Mo avec Arduino ESP32 **3.3.13** et la partition Minimal SPIFFS. Ce résultat valide le point de départ sur ce matériel, pas toutes les autres cibles ni une future refonte. Les adresses réseau, identifiants, paramètres personnels et binaires du banc de test ne font pas partie de cette branche.

## Où regarder dans le code

Les lignes ci-dessous se rapportent au commit de départ ; rechercher aussi les noms de fonctions si elles se déplacent.

- `BSB_LAN/BSB_LAN.ino`, `loop()` vers 4609 : traitement du bus, de HTTP, de MQTT et de la journalisation dans la même boucle.
- Même fichier, vers 4697 : `client = server->accept()` puis traitement synchrone de la requête HTTP.
- Même fichier, vers 7057–7090 : lot de lectures pour MQTT, avec `query(param.number)` pour chaque paramètre. Examiner également la journalisation SD/UDP à partir de 7109.
- Même fichier, `query(float)` vers 3967 : jusqu’à **trois essais**, via `QUERY_RETRIES` défini vers 116.
- `BSB_LAN/src/BSB/bsb.cpp`, `BSB::Send()` vers 516 : émission puis attente de la réponse, jusqu’à **3 000 ms** dans cette phase.
- Même fichier, `_send()` vers 353 : attente du bus libre, émission, contrôle d’écho et gestion des collisions ; plusieurs attentes supplémentaires.
- Même fichier, `GetMessage()` vers 179 : réception et assemblage des trames, à examiner pour les attentes et la conservation des trames partielles.
- `BSB_LAN/include/mqtt_handler.h` : callbacks et publications qui utilisent les résultats de décodage.
- `BSB_LAN/include/print2webclient.h` : sortie HTTP et tampon partagé.

Trois secondes ne constituent pas une borne pour toute une lecture : il faut compter les nouvelles tentatives et les phases de transmission. Examiner aussi la découverte du chauffage, les lectures HTTP directes, les écritures et leurs acquittements.

## Contraintes techniques importantes

Le code partage notamment `decodedTelegram`, `outBuf`, `bigBuff`, `client`, `client_flag`, la destination active et l’objet `bus`. Plusieurs chemins peuvent lancer une lecture ou une écriture et modifier ces objets.

Déplacer simplement `query()` dans une autre tâche, appeler récursivement `loop()` ou traiter arbitrairement une nouvelle requête HTTP pendant une transaction pourrait corrompre cet état. Un simple `yield()` ne suffit pas à faire exécuter le traitement HTTP de cette même boucle.

Le bus doit conserver **un seul propriétaire et un seul échange actif**. Préserver l’association entre une réponse, sa commande, sa source et sa destination, ainsi que les règles de CRC, de collisions, de diffusion et de retransmission. Éviter les écritures dupliquées et ne pas changer les règles d’accès en écriture.

## Approches à examiner

1. **Découper les lots de journalisation** : une lecture par passage de boucle, éventuellement avec temporisation après les échecs. C’est une première amélioration limitée ; chaque lecture reste synchrone et peut encore retarder HTTP plusieurs secondes. Elle ne satisfait pas seule l’objectif complet.
2. **Échanges coopératifs non bloquants — piste privilégiée à évaluer** : conserver l’état d’un échange entre les passages de boucle et avancer par étapes courtes : attente du bus libre, émission, attente/assemblage de la réponse, validation, nouvelle tentative ou fin. Une file bornée peut coordonner les demandes HTTP, MQTT et de journalisation. Les résultats doivent avoir une durée de vie explicite ; un cache peut exposer valeur, date et validité sans relire le bus.
3. **Tâche dédiée sur ESP32** : envisageable comme intégration optionnelle après isolation de l’état, avec messages et copies des résultats. Elle ne doit pas devenir la seule solution du projet, qui prend aussi en charge d’autres plateformes.

La machine à états est une recommandation issue de l’analyse, pas un design détaillé déjà approuvé. Commencer par proposer un périmètre et une architecture à partir des appels réels avant d’implémenter.

## Comportement attendu et décisions à expliciter

- Les ressources HTTP qui n’ont pas besoin d’une nouvelle lecture du chauffage doivent rester réactives pendant une attente ou une nouvelle tentative BSB/LPB.
- Les traitements réseau et le maintien de la connexion MQTT doivent continuer à progresser.
- Une valeur fraîche dépend toujours d’une réponse du chauffage : définir comment une requête HTTP attend cette réponse tout en laissant servir les autres clients.
- Si un cache est utilisé, distinguer dernière valeur connue, valeur périmée et lecture en échec. Ne pas présenter silencieusement une ancienne valeur comme fraîche.
- Conserver les routes, formats JSON/texte, authentification et comportements existants autant que possible. Toute modification nécessaire de contrat HTTP/MQTT doit être identifiée et discutée ; ne pas remplacer silencieusement une réponse existante par un statut 202 ou un résultat en cache.
- Prévoir les limites de file, la priorité et l’équité entre clients, la disparition d’un client HTTP, les délais d’expiration et le redémarrage du chauffage.
- Préserver les comportements BSB, LPB et PPS ainsi que les plateformes existantes ; identifier explicitement les chemins migrés et les chemins restant synchrones.

## Validation attendue

Établir une mesure avant/après de la latence HTTP, par exemple sur la configuration JSON `/JL`, avec authentification activée. Définir un budget de latence mesurable avant de conclure ; une compilation réussie seule ne démontre pas la réactivité.

Prévoir des tests déterministes avec horloge et transport simulés pour : réponse normale, absence de réponse, bus occupé, collision, réponse tardive, trame partielle/invalide et message non lié à la transaction. Vérifier les délais, les nouvelles tentatives, les transitions et la correspondance des résultats.

Tester des demandes HTTP/MQTT/logging qui se chevauchent, la saturation d’une file éventuelle, l’équité et l’absence d’écritures dupliquées. Vérifier la validité des valeurs exposées et le retour à un fonctionnement normal après une panne.

Compiler les plateformes impactées, puis mesurer sur matériel avec et sans chauffage les latences, la stabilité MQTT, la mémoire et le fonctionnement du bus. Documenter les vérifications réellement exécutées et celles qui nécessitent encore un banc physique.

## Livrables de la nouvelle session

- Une proposition d’architecture et de migration par étapes, incluant la compatibilité des API et les limites de réactivité restantes.
- Une implémentation et des tests cohérents avec ce périmètre une fois cadré.
- Les mesures avant/après, les cibles compilées et les limitations connues.
- Une branche du fork et une description de changement lisible pour un contributeur qui n’a pas suivi cette conversation.

Le firmware actuellement utilisé pour le test n’a pas encore reçu cette évolution. La présence d’un fork et de ce brief ne signifie pas qu’un correctif a été développé ou validé.
