# Design : HTTP réactif pendant les échanges avec le chauffage

Statut : proposition, à valider. Point de départ : commit `92843113` (5.1.54),
branche `http-nonblocking` du fork `rclsilver/BSB-LAN`. Complète
`BRIEF-HTTP-NONBLOCKING.md`. Ce document et le brief restent hors des PR amont.

## 1. Intention

BSB-LAN traite le bus, HTTP, MQTT et la journalisation dans une seule boucle
synchrone. Pendant qu'il attend le chauffage, plus rien d'autre n'avance : sur
un ESP32-PoE-ISO sans chauffage, `/JL` a mis 18 à 24 s à répondre. Le but est
que les ressources HTTP qui n'ont pas besoin du chauffage répondent pendant les
attentes du bus, que MQTT reste servi, et que les demandes qui lisent le
chauffage attendent leur tour sans bloquer les autres clients. Cela doit valoir
pour toutes les plateformes (ESP32, Due) et tous les bus (BSB, LPB, PPS).

Le travail vise une contribution à `fredlcore/BSB-LAN`, sous forme d'une série
de PR courtes, dans le style du projet, avec un diff minimal dans
`BSB_LAN.ino` (le mainteneur y commite presque tous les jours).

## 2. Objectifs, non-objectifs, anti-objectifs

Objectifs :
- O1. `/JL` et `/JV` répondent pendant toute attente longue du bus :
  réponse attendue, pause après bus occupé ou collision, fenêtre de découverte.
- O2. Les requêtes HTTP qui lisent ou écrivent le chauffage sont mises en file
  et traitées dans l'ordre d'arrivée, avec le code existant. La file est
  bornée ; en surnombre ou après 30 s d'attente, la requête reçoit 503 et n'est
  jamais exécutée.
- O3. MQTT reste servi pendant les attentes, et ses commandes passent par une
  file sans perte ni doublon.
- O4. La journalisation (MQTT, SD/UDP, moyennes 24 h) lit un paramètre par
  passage de boucle et s'intercale avec les requêtes.
- O5. Les routes, formats, authentification et comportements bus restent ceux
  d'aujourd'hui, sauf écarts listés en section 7.

Non-objectifs :
- Entrelacer deux requêtes qui lisent le chauffage au niveau du télégramme
  (approche B, éventuellement plus tard).
- Cache de valeurs ou réponses HTTP 202 : chaque lecture reste fraîche.
- Tâche FreeRTOS dédiée.
- Rendre non bloquants les traitements longs sans bus : téléchargement du
  journal `/D`, reconnexion WiFi, connexion initiale au broker MQTT.
- Changer la cadence de redécouverte sans chauffage (proposée à part, §11).

Anti-objectifs (échec même si « ça marche ») :
- Une écriture envoyée deux fois au chauffage, ou une réponse attribuée à la
  mauvaise demande.
- Un accès au bus depuis le service d'attente.
- Une sortie HTTP mélangée entre deux clients ou corrompue.
- Un changement de chronologie sur le fil (attente du bus libre, émission,
  écho, délais de retransmission).
- Une ancienne valeur présentée comme fraîche.

## 3. Ce que fait le code aujourd'hui

Coûts au pire (BSB/LPB, `src/BSB/bsb.cpp`) :
- `_send()` : attente du bus libre 63 à 82 ms, sondage de la broche RX ;
  activité ou collision → pause de 146 ms puis nouvel essai, abandon
  (`BUS_NOTFREE`) au-delà de 1 s ; émission octet par octet ; attente de
  l'écho jusqu'à 50 ms.
- `Send()` : après émission, attente de la réponse jusqu'à 3 000 ms ou
  15 trames. Les trames qui ne correspondent pas sont jetées.
- `query()` (`BSB_LAN.ino:3967`) : jusqu'à `QUERY_RETRIES` = 3 essais, soit
  environ 9,6 s sans réponse et environ 3,3 s si le bus paraît occupé.
- `set()` (`BSB_LAN.ino:2929`) : un seul `Send`, parfois précédé d'une lecture
  (valeur désactivée, `VT_CUSTOM_ENUM`). La route `/S` relit ensuite la valeur.
- `GetDevId()` (`BSB_LAN.ino:4137`) : diffusion, puis jusqu'à 10 s d'écoute,
  puis un `Send` par appareil trouvé. Sans chauffage (`my_dev_fam == 0`), la
  maintenance la relance toutes les 60 s et les 10 s s'écoulent en entier.
  `set_temp_destination()` l'appelle aussi.
- Journalisation (`BSB_LAN.ino:7057–7300`) : lots MQTT et SD/UDP sur la même
  liste, chacun avec son propre minuteur ; moyennes 24 h chaque minute.
- HTTP (`BSB_LAN.ino:4697`) : un client à la fois, lecture des en-têtes
  bloquante (5 s maximum), puis une grande chaîne de `if` qui se termine par
  `break`.
- Précédent : pendant `/QD`, `handleDumpStatusClient()` (`BSB_LAN.ino:797`)
  accepte une connexion depuis la boucle d'attente et ne sert que
  `/dumpstate` ; tout le reste est fermé.

État partagé à protéger : `client`, `bigBuff`/`bigBuffPos`, `outBuf`,
`decodedTelegram` (dont `telegramDump`, alloué par `malloc`), l'état interne
de `strtok` (le gestionnaire JSON s'en sert d'un paramètre à l'autre), la
destination du bus et `my_dev_fam`/`my_dev_var`/`my_dev_oc`/`my_dev_serial`.

Constat annexe : `listEnumValues()` lit `decodedTelegram` (`type`, `isswitch`,
`enable_byte`, `payload[0]`). La sortie de `/JL` dépend donc probablement du
dernier télégramme décodé. À confirmer sur matériel (§7).

## 4. Approches

- **A, retenue.** Le pilote du bus garde sa logique, mais appelle un service
  pendant ses attentes longues. Ce service sert une liste blanche de routes
  sans bus dans un contexte isolé et maintient MQTT. Les autres requêtes sont
  mises en file, puis la boucle principale les traite une par une avec le code
  existant. Diff réduit, chronologie du bus inchangée, et tous les chemins en
  profitent, y compris ceux qu'on ne migre pas. Limite : deux requêtes qui
  lisent le chauffage passent l'une après l'autre.
- **B, écartée pour l'instant.** Pilote en machine à états, ordonnanceur à
  priorités, routes réécrites en tâches qu'on peut reprendre. Meilleure équité,
  mais réécriture d'environ 600 lignes du gestionnaire JSON plus le rendu HTML
  et MQTT, délais fins du bus à revalider, et diff difficile à faire accepter.
  Peut venir plus tard, route par route, sur la base de A.
- Écartées : découper seulement la journalisation (chaque lecture bloque
  encore) ; tâche FreeRTOS comme solution principale (la Due en est exclue).

Choix de Thomas : A, en PR amont courtes.

## 5. Architecture

### 5.1 Vue d'ensemble

```
loop()
 ├─ (inchangé) maintenance réseau, écoute passive du bus, PPS
 ├─ httpReception(main)        accepte, lit les 1res lignes, sert la liste blanche
 ├─ 1 requête HTTP en file     → code existant, via un client « rejoué »
 ├─ 1 commande MQTT en file    → corps actuel du callback
 ├─ 1 pas de journalisation    → 1 paramètre (MQTT, SD/UDP ou moyennes)
 └─ (inchangé) reste de loop()

pendant toute attente longue du bus (pilote ou sketch) :
 bus->serviceWait(ms) → busWaitService()
   ├─ réception HTTP + service de la liste blanche (contexte isolé)
   └─ MQTTPubSubClient->loop() si connecté et si la file a de la place
   └─ jamais d'accès au bus (verrou)
```

### 5.2 Crochet d'attente du pilote (`src/BSB/bsb.*`)

- Nouvelle API : `void setWaitHook(void (*hook)())`, et
  `void serviceWait(unsigned long ms)`, qui attend au moins `ms` en appelant
  le crochet. Sans crochet, `serviceWait(ms)` équivaut à `delay(ms)` : le
  comportement reste identique tant que le sketch n'enregistre rien.
- Appels du crochet dans le pilote :
  - boucle d'attente de réponse de `Send()`, à la place de
    `delayMicroseconds(205)`, au plus une fois toutes les 10 ms ;
  - les deux `delay(146)` de `_send()`, après bus occupé ou collision.
- Pas d'appel pendant les phases sensibles au temps : sondage du bus libre,
  émission, attente de l'écho de 50 ms, attente PPS de 200 ms, `delay(4)` de
  `GetMessage()`.
- Verrou : le pilote lève un drapeau pendant l'exécution du crochet. Un
  `Send()` ou `_send()` appelé à ce moment renvoie immédiatement `BUS_NOTFREE`,
  écrit une ligne de débogage et ne touche ni à l'UART ni à la broche. Le
  crochet ne se rappelle pas lui-même : un second drapeau, côté sketch, l'en
  empêche.
- Après chaque appel du crochet, `Send()` relit l'UART au moins une fois
  avant de tester son échéance de 3 000 ms (aujourd'hui l'échéance est testée
  avant la lecture, `bsb.cpp:612`). Une réponse arrivée pendant le service est
  donc lue. Conséquence assumée : la fenêtre peut s'allonger de la durée du
  dernier service. Rien ne change sur le fil, et rien du tout sans crochet.
  [décision du rédacteur]
- Effet accepté : une pause de 146 ms peut s'allonger de la durée du service.
  La limite de 1 s de `_send()` court depuis le début ; un service long peut
  donc réduire le nombre de nouveaux essais avant `BUS_NOTFREE`. Une réponse
  peut aussi être lue avec le retard du service : elle attend dans le tampon
  UART (256 octets sur ESP32, 128 sur Due, soit au moins 290 ms de trafic
  continu à 4 800 bauds), et la correspondance se fait sur le contenu, pas sur
  l'heure d'arrivée.

Dans le sketch, les attentes longues passent aussi par `bus->serviceWait()` :
- fenêtre de 10 s de `GetDevId()` (son `delay(1)`) ;
- les `delay(500)` des boucles `/Q` et `/QD` ;
- les appels à `handleDumpStatusClient()` (voir §5.5).

### 5.3 Service pendant l'attente (`busWaitService()`)

Dans l'ordre, à chaque appel :
1. Sur ESP32, `esp_task_wdt_reset()`.
2. `httpReception(nested)` (§5.4) : au plus une requête de la liste blanche
   servie par appel.
3. MQTT : si le client est connecté et que la file de commandes a de la place,
   `MQTTPubSubClient->loop()`. Pas de reconnexion depuis le service, car
   `mqtt_connect()` peut bloquer sur la connexion TCP.

Isolation, avant de servir une route depuis le service :
- sauvegarder le contenu de `bigBuff[0..bigBuffPos)` et `bigBuffPos`,
  `client`, `outBuf` et `decodedTelegram` ;
- mettre `decodedTelegram.telegramDump = nullptr` pour la route servie ;
- servir, puis `forcedflushToWebClient()` et fermer le client servi ;
- libérer le `telegramDump` éventuellement alloué par la route, puis tout
  restaurer.

Zone de sauvegarde statique : environ 2 Ko. Règle à écrire en commentaire et
à vérifier en revue : les routes de la liste blanche n'appellent ni `strtok`,
ni le bus, ni rien qui modifie la configuration, la destination ou l'EEPROM.

### 5.4 Réception HTTP non bloquante et file

- Table de connexions de taille `BSB_HTTP_SLOTS`, valeur par défaut 4 sur
  ESP32 et 2 sur Due (sockets W5x00 limités), redéfinissable dans
  `BSB_LAN_config.h`. Chaque connexion garde :
  - le client ;
  - la ligne de requête (253 caractères, comme `cLineBuffer`) ;
  - un état : lecture de la ligne, lecture des en-têtes de la liste blanche,
    prête pour la boucle principale ;
  - l'heure d'acceptation.
- Acceptation : uniquement s'il reste une place libre. Sinon, sur ESP32, les
  connexions attendent dans la file d'attente de lwIP. Sur Due (W5x00), une
  seule connexion peut attendre sur le socket d'écoute et les suivantes sont
  refusées, comme aujourd'hui quand BSB-LAN est occupé.
- Adresse IP de confiance : même règle qu'aujourd'hui, vérifiée à
  l'acceptation. Elle passe dans une fonction commune.
- Lecture : uniquement les octets disponibles, jamais d'attente. Délai maximal
  de 5 s depuis l'acceptation, comme `httpRequestTimeout`, puis fermeture.
- Une fois la ligne complète, la réception classe la requête sans jamais la
  rejeter elle-même [décision du rédacteur] :
  - `GET` ou `HEAD` dont le chemin, une fois la clé `PASSKEY` correcte
    retirée, est exactement dans la liste blanche → candidate. On lit les
    en-têtes, on vérifie l'authentification Basic par une fonction commune
    avec le chemin existant, puis on sert. Sans authentification, la réponse
    401 est celle d'aujourd'hui. Si les en-têtes ne sont pas encore arrivés,
    on reprend à l'appel suivant ;
  - `GET /dumpstate` pendant un `/QD` → servie exactement comme aujourd'hui
    par `handleDumpStatusClient()` : la ligne doit commencer par
    `GET /dumpstate `, sans clé, sans authentification et sans contrôle d'IP.
    Ce comportement amont est conservé pour ne pas casser l'interface
    (`html_strings.h:445` appelle `/dumpstate` sans la clé) ; la PR le signale
    comme existant ;
  - tout le reste, y compris une clé fausse, `/favicon.*` et `/ipwe.cgi` →
    prête pour la boucle principale, dans l'ordre d'arrivée. Le code existant
    y applique ses règles dans leur ordre actuel : IPWE et favicon, puis 401,
    puis clé.
- Remise à la boucle principale : `client` devient une classe enveloppe qui
  hérite de `ComClient`. Elle relit d'abord la ligne déjà consommée, puis les
  octets du socket (`available`, `read`, `peek`). Le code existant de lecture
  de la ligne, des en-têtes et du corps POST, puis la chaîne de routes, ne
  changent pas. Seul l'appel `client = server->accept()` est remplacé.
- Saturation et expiration (choix de Thomas) :
  - au plus `BSB_HTTP_SLOTS - 1` requêtes prêtes attendent la boucle
    principale. Une place reste toujours libre pour lire une nouvelle ligne de
    requête : la liste blanche reste donc accessible ;
  - une requête à mettre en file alors que la file est pleine reçoit
    `503 Service Unavailable` avec `Retry-After` et `Connection: close`, puis
    est fermée sans être exécutée ;
  - une requête qui attend dans la file depuis plus de
    `BSB_HTTP_QUEUE_MAX_AGE` (30 s par défaut, compté depuis la ligne de
    requête complète, réglable dans `BSB_LAN_config.h`) reçoit la même
    réponse 503 et n'est jamais exécutée. Le contrôle a lieu avant la remise à
    la boucle principale et à chaque appel de réception. La requête en cours de
    traitement n'expire pas ;
  - cela vaut pour toute requête en file : pages HTML, fichiers statiques et
    routes qui lisent ou écrivent le chauffage ;
  - le 503 est envoyé sans lire les en-têtes ni vérifier l'authentification :
    il ne révèle rien et n'exécute rien.
- Client disparu (`!connected()` et plus rien à lire) : la place est libérée
  sans traitement.
- Les commandes reçues par le port série gardent leur chemin actuel.

### 5.5 Liste blanche, première version

| Chemin | Corps | Remarque |
|---|---|---|
| `/JL` | `generateJSONwithConfig()` entouré de `{` et `}` | réinitialiser les champs de `decodedTelegram` lus par `listEnumValues()` avant la génération, dans les deux chemins (§7) |
| `/JV` | version de l'API JSON | — |
| `/dumpstate` | état de `/QD` (déplacé depuis `handleDumpStatusClient()`) | pendant un `/QD` seulement, accès inchangé (§5.4) |

`/JI` reste hors de la première version [décision du rédacteur] : sur Due
avec carte SD, il calcule l'espace libre par `freeClusterCount()`, qui
parcourt toute la FAT (`MAINTAIN_FREE_CLUSTER_COUNT` = 0) et peut prendre
plusieurs secondes. On l'ajoutera quand l'espace libre sera mis en cache par la
boucle principale (§11).

Aucune limite de durée n'est imposée aux réponses de la liste blanche : couper
une réponse changerait le contrat. Les routes retenues sont courtes ; les cas
longs restants sont listés en §8. [décision du rédacteur]

Chaque corps est extrait dans une fonction, appelée à la fois par la chaîne
existante (port série compris) et par la liste blanche. La sortie doit rester
identique octet pour octet : en-tête `printHTTPheader`, `ETag`, terminaisons
`\r\n`.

Pendant `/QD`, `handleDumpStatusClient()` est remplacé par `serviceWait()`, et
`/dumpstate` passe par la réception. Changement : pendant un vidage, les
autres requêtes ne sont plus fermées. Celles de la liste blanche sont servies,
les autres attendent la fin du vidage.

Fichiers statiques et pages HTML : hors première version (§11).

### 5.6 Ordonnancement dans `loop()`

À chaque passage, au plus un élément de chaque source, dans cet ordre :
1. une requête HTTP prête ;
2. une commande MQTT en file ;
3. un pas de journalisation.

C'est un tourniquet par source. Aucune source ne peut monopoliser le bus
au-delà d'un élément tant que les autres ont du travail en attente. Un élément
reste traité d'un bloc, en synchrone : une page `/K` de 100 paramètres passe
d'un seul tenant, avec la liste blanche servie pendant ses attentes.

### 5.7 Journalisation découpée

- Lot MQTT, lot SD/UDP et moyennes 24 h ont chacun un curseur (-1 = inactif).
  L'échéance démarre le lot, chaque pas lit un paramètre, la fin du lot
  finalise.
- Minuteurs inchangés : `lastMQTTTime` au début du lot, `lastLogTime` à la
  fin, moyennes à la minute. Un lot qui déborde sur l'intervalle suivant
  repart dès qu'il se termine, comme aujourd'hui.
- Par pas, et sans changer de règle sur le fond, le pilote de journalisation
  enchaîne :
  1. si le paramètre a une destination explicite, `set_temp_destination()` ;
  2. `query()` ;
  3. sortie (publication MQTT, ligne SD/UDP, mise à jour de la moyenne) ;
  4. retour à la destination par défaut et restauration de `my_dev_*` à la fin
     du pas, puisqu'une autre source peut passer avant le pas suivant.
- SD : les lignes du lot sont gardées dans un tampon RAM de 2 Ko
  (`DATALOG_BUFFER_LEN`) et écrites en une fois en fin de lot. Le tampon est
  aussi vidé quand il est plein, avant une mise à jour de l'index de dates (la
  position notée est donc celle de la ligne), au début de la route `/D` et
  dans `resetBoard()`. Le fichier reste fermé entre deux passages. `log_now`
  déclenche un lot complet. [décision de Thomas après la relecture finale :
  une ouverture par ligne usait la flash LittleFS jusqu'à 40 fois plus]
- Moyennes : `avgCounter++` et l'écriture du fichier des moyennes se font en
  fin de lot.
- Les lots MQTT et SD/UDP continuent à lire chacun la liste : pas de
  mutualisation dans cette série (§11).

### 5.8 MQTT

- Le callback ne fait plus que copier le sujet et la charge utile dans une
  file bornée (`MQTT_CMD_QUEUE_LEN`, par exemple 4 entrées, avec un plafond
  d'octets total), puis rend la main. La boucle principale traite une
  commande par passage avec le corps actuel, déplacé dans
  `mqtt_process_command()` : `set`, puis `query`, puis publication.
- On n'appelle `MQTTPubSubClient->loop()` que si la file a au moins une place.
  Une commande n'est donc jamais perdue : les paquets suivants attendent dans
  TCP. `loop()` lit au plus un paquet par appel.
- Le maintien de la connexion (PINGREQ, keepalive de 120 s) passe aussi par le
  service d'attente. `mqtt_connect()` (reconnexion espacée de 10 s) reste
  appelé uniquement depuis la boucle principale.
- Publication : uniquement depuis la boucle principale, jamais depuis le
  service. Le tampon unique de PubSubClient, partagé entre émission et
  réception, n'est donc pas écrasé pendant un callback.

### 5.9 Découverte, heure, PPS

- `GetDevId()` et `SetDateTime()` : logique et cadence inchangées. Leurs
  attentes servent la liste blanche via le crochet.
- PPS : aucun changement de logique. `query()` lit `pps_values`, et les envois
  PPS n'ont pas d'attente de réponse, donc pas d'appel au crochet. La
  réception HTTP, la file et la journalisation découpée s'appliquent comme
  pour les autres bus.

## 6. Chemins migrés et chemins restant synchrones

| Chemin | Après la série |
|---|---|
| `/JL`, `/JV`, `/dumpstate` | servis tout de suite, y compris pendant les attentes du bus |
| `/JI`, `/JQ`, `/JS`, `/JR`, `/JK`, `/JC`, `/JY`, `/JB`, `/JW`, `/<n>`, `/<a-b>`, `/K…`, `/S`, `/I`, `/R`, `/Q`, `/QD`, `/Y`, `/M`, `/P`, `/N`, `/C…`, `/L…`, `/D…`, `/E`, `/V`, fichiers statiques, `/ipwe.cgi` | en file, puis traités en synchrone par le code existant ; la liste blanche est servie pendant leurs attentes |
| Commandes MQTT `set`, `inf`, `poll`, URL héritées | en file, une par passage |
| Lots MQTT, SD/UDP, moyennes | un paramètre par passage |
| `GetDevId`, `SetDateTime`, PPS, MAX!, 1-Wire, OTA, telnet | inchangés (attentes servies si elles passent par le crochet) |

## 7. Compatibilité et écarts assumés

- Routes, formats JSON et texte, authentification, clé dans l'URL, IP de
  confiance : inchangés.
- Nouveau code HTTP, en surcharge seulement : `503` avec `Retry-After` quand
  la file est pleine ou qu'une requête y attend depuis plus de 30 s. La
  requête n'est alors pas exécutée. Sur Due (2 places), une deuxième requête
  simultanée qui doit attendre reçoit 503 au lieu d'attendre comme
  aujourd'hui. À mettre en avant dans la PR et dans la documentation
  utilisateur.
- L'ordre de traitement entre clients peut changer : une requête de la liste
  blanche arrivée plus tard peut passer avant une requête en file.
- Pendant `/QD`, les autres requêtes ne sont plus fermées.
- `/dumpstate` hors d'un vidage : la chaîne principale répond par le dernier
  état connu en JSON. Avant, ce chemin faisait une lecture bus et renvoyait du
  HTML sans rapport. L'IP de confiance s'applique aussi à `/dumpstate`.
  [après revue de la tâche 7]
- SD : le contenu et le format des lignes ne changent pas. Les lignes d'un lot
  en cours sont en RAM jusqu'à sa fin : une coupure de courant pendant un lot
  perd ces lignes, au plus un lot. La position notée dans l'index lors d'un
  lot à cheval sur minuit est maintenant exacte ; l'original pouvait noter une
  position trop petite.
- MQTT : une commande est exécutée au passage suivant au lieu de l'être dans
  le callback. Les effets (une écriture, une relecture, une publication) ne
  changent pas.
- `/JL` : si le constat de §3 se confirme, l'énumération des valeurs possibles
  devient indépendante du dernier télégramme. C'est une correction, à
  présenter comme telle au mainteneur, dans une PR à part si possible.

Relevés par la relecture finale de la branche [après revue] :
- **Fichier journal ouvert et fermé à chaque ligne.** Réglé : les lignes
  passent par un tampon RAM, voir §5.7.
- **MQTT QoS 1.** L'accusé de réception part dès la mise en file. Une commande
  encore en file est donc perdue si la carte redémarre, ou si MQTT est coupé
  ou reconfiguré (`mqtt_disconnect()` vide la file). En contrepartie, le
  broker rejoue moins, donc moins de doublons.
- **« Journaliser maintenant » arrivé pendant un lot.** Un changement de valeur
  PPS ou `/LN` est différé : un nouveau lot démarre dès que le lot en cours se
  termine.
- **Destination explicite, découverte incomplète.** Comme la destination est
  rétablie à chaque pas, un paramètre `!dest` relance `GetDevId()` à chaque
  pas. Tant que la découverte n'a pas abouti (chauffage absent, appareils
  manquants), chacun de ces pas coûte donc un scan de 10 s, contre un par
  changement de destination dans le lot auparavant.
- **`BSB_HTTP_*` et `MQTT_CMD_*` sont définies avant l'inclusion de
  `BSB_LAN_config.h`.** Pour les redéfinir, il faut un `#undef`, comme pour
  les autres valeurs de ce bloc.

## 8. Limites de réactivité restantes

- Entre deux appels du crochet, la liste blanche ne répond pas pendant :
  - attente du bus libre, émission et écho, environ 200 ms au pire ;
  - décodage, `LogTelegram` sur SD et publications ;
  - le reste de `loop()`.
- La durée d'un appel du service n'est pas bornée. Un client de la liste
  blanche qui ne lit plus sa réponse bloque l'écriture (pas de délai dans la
  bibliothèque Ethernet W5x00), et `PubSubClient::loop()` peut attendre
  jusqu'à 15 s la fin d'un paquet entamé (`MQTT_SOCKET_TIMEOUT`). Un service
  long peut faire déborder le tampon UART (Due : environ 290 ms de trafic
  continu) ou faire manquer une réponse, ce qui coûte alors un nouvel essai.
  Le critère de taux d'échec de lecture (§9) mesure cet effet.
- Pas de crochet pendant les traitements longs sans bus : téléchargement de
  `/D`, envoi d'un fichier statique, `mqtt_connect()` vers un broker
  injoignable, scan WiFi, écritures SD.
- Une requête qui lit le chauffage attend la fin de l'élément en cours de
  chaque source. Sans chauffage, une lecture de journalisation peut prendre
  9,6 s et une commande MQTT jusqu'à environ 13 s.
- Une requête longue (`/K` complet sans chauffage, `/QD`) occupe le bus jusqu'à
  sa fin, ou jusqu'à la déconnexion du client quand le code existant la
  vérifie déjà.
- Sur Due, deux places : une seule requête peut attendre en file, les
  suivantes reçoivent 503. Le W5100 n'a que 4 sockets, en partie pris par
  MQTT, UDP et mDNS.
- Une requête en cours de traitement n'expire pas : une page `/K` complète sans
  chauffage peut durer plusieurs minutes, et une écriture déjà commencée va à
  son terme.
- **`/dumpstate` derrière un `/QD` encore en file.** Si `/QD` attend en file
  quand l'interface interroge `/dumpstate` (200 ms après le clic), cette
  requête part aussi en file : sur Due elle reçoit tout de suite un 503, sur
  ESP32 elle attend la fin du vidage ou les 30 s. L'interface réessaie
  chaque seconde et retrouve la progression dès que `/QD` a démarré.
  [après revue]

## 9. Validation

Budget de latence (proposition à valider) : `/JL` authentifié répond en
moins de 500 ms au 95e centile et en moins de 1,5 s au pire. Mesure : 300
requêtes à 1 par seconde, sur ESP32-PoE-ISO, dans ces scénarios :
- S0 : au repos ;
- S1 : sans chauffage, 37 paramètres journalisés toutes les 10 s, MQTT actif ;
- S2 : avec chauffage, même journalisation ;
- S3 : S2, plus un client qui enchaîne des `/JQ` de 10 paramètres ;
- S4 : S1, plus un `/K` complet en cours.

Même mesure avant et après. Critères annexes :
- en 30 min de S2, pas de déconnexion MQTT ;
- tas minimal stable ;
- taux d'échec de lecture (erreur 261) en S2 et S3 pas plus élevé qu'avant ;
- sorties de `/JL`, `/JQ` et `/JS` identiques avant et après, comparées par
  capture.

Tests sur l'hôte (g++, sans Arduino, horloge et UART simulés), dans
`tests/host/` à la racine du dépôt, hors du dossier du sketch :
- Pilote, comportement actuel figé : réponse normale ; pas de réponse
  (`BUS_NOMATCH` après 3 000 ms) ; bus occupé (`BUS_NOTFREE` après environ
  1 s) ; collision (renvoi) ; réponse tardive dans la fenêtre et hors
  fenêtre ; trame partielle, longueur ou CRC invalide (ignorée, on attend
  encore) ; trame d'un tiers (ignorée, compte dans les 15) ; réponses
  `IQ1`/`IQ2`.
- Crochet : appelé seulement aux points prévus, au plus une fois toutes les
  10 ms ; aucun octet émis ni lu pendant son exécution ; `Send()` depuis le
  crochet renvoie `BUS_NOTFREE` sans activité ; délais identiques sans
  crochet.
- Réception :
  - analyse de la ligne de requête, clé `PASSKEY` et liste blanche ;
  - délai maximal de 5 s ;
  - ordre FIFO, client disparu ;
  - place réservée toujours disponible ; requête en surnombre → 503, jamais
    exécutée ; expiration à 30 s → 503, jamais exécutée ; requête en cours non
    expirée ;
  - le client rejoué relit exactement la ligne puis le socket ;
  - authentification commune avec le chemin existant.
- File MQTT : bornée, ordre conservé, aucune perte quand elle est pleine
  (`loop()` non appelé), une seule exécution par commande.
- Journalisation : séquence des curseurs, destination rétablie après chaque
  pas, échéance pendant un lot, `log_now`, retour à la normale après une
  panne (le chauffage revient au milieu d'un lot).
- Tourniquet : sources HTTP, MQTT et journalisation qui se chevauchent ; pas
  de famine ; une seule écriture par demande.

La logique testable sur l'hôte (réception, file MQTT, curseurs) vit dans de
petits fichiers d'en-tête sans dépendance au reste du sketch. Le câblage dans
`loop()` reste mince.

Compilation, avec `arduino-cli` installé dans le répertoire utilisateur :
- `esp32:esp32` 3.3.13 : `esp32-poe-iso` (Minimal SPIFFS), `esp32` générique,
  `esp32-evb`, et une cible C3 ou C6 si le cœur l'accepte ;
- `arduino:sam:arduino_due_x` (la cible de la CI amont).

Sur matériel, par Thomas : scénarios S0 à S4 avant et après, avec un script de
mesure fourni (curl authentifié, centiles), plus un essai LPB ou PPS si un
banc existe. À documenter : ce qui a été exécuté, et ce qui ne l'a pas été.

## 10. Découpage en PR amont

1. **bus : crochet d'attente facultatif et tests sur l'hôte.** Aucun
   changement de comportement sans crochet.
2. **http : réception non bloquante, file, liste blanche servie pendant les
   attentes du bus.** Inclut `/dumpstate`, les fonctions communes
   (authentification, IP de confiance, clé) et le branchement du crochet. Le
   cas mesuré dans le brief est couvert dès cette PR. Elle peut fusionner avec
   la PR 1 si le mainteneur préfère.
3. **mqtt : file des commandes et service pendant les attentes.**
4. **journalisation : un paramètre par passage de boucle.**
5. **(à part)** correction de `/JL` liée à `decodedTelegram`, si elle se
   confirme.

Proposition de méthode : ouvrir une discussion GitHub avec le mainteneur avant
la PR 2, pour valider l'idée de liste blanche servie pendant les attentes.
C'est une action publique, à faire par Thomas ou avec son accord.

## 11. Suites possibles, hors de cette série

- `/JI` dans la liste blanche, avec un espace libre SD mis en cache par la
  boucle principale.
- Fichiers statiques de l'interface web dans la liste blanche, en extrayant
  le service de fichiers (`BSB_LAN.ino:4880–5016`) et en découpant les gros
  envois.
- Espacer la redécouverte quand aucun chauffage ne répond (aujourd'hui 10 s
  par minute) : décision du mainteneur.
- Mutualiser les lectures des lots MQTT et SD/UDP.
- Journalisation à un essai par pas, les échecs étant remis en file, pour
  réduire l'attente maximale à environ 3,2 s.
- Approche B, route par route, si l'équité entre requêtes qui lisent le
  chauffage devient nécessaire.

## 12. Laissé au développeur

- Noms exacts, emplacement des nouveaux fichiers (`include/*.h` ou
  `src/…`), taille des tampons de la file MQTT.
- Mécanisme d'extraction des corps `/JI` et `/dumpstate`, tant que la sortie
  reste identique.
- Détail des bouchons Arduino pour les tests sur l'hôte.
- Filtrer, dans le callback MQTT et avant la file, les échos de nos propres
  messages `…/status` et `/meta/`, comme le callback actuel le fait déjà.
- PR qui porte la remise à zéro de `decodedTelegram` pour `/JL`.
- Ordre de passage entre les trois lots de journalisation.
- Vérifier la profondeur de pile des appels imbriqués du service, surtout sur
  ESP32 (pile de la tâche `loop`).

## 13. Risques

- Une route de la liste blanche qui touche, sans qu'on le voie, un état
  partagé. Parades : liste courte, règle écrite, sauvegarde et restauration,
  verrou du bus.
- La classe enveloppe de `ComClient` doit fonctionner sur `NetworkClient`
  (ESP32 3.x) et `EthernetClient` (Due) : à vérifier à la compilation, dès la
  PR 2.
- Rebases sur un amont très actif : PR courtes, diff surtout dans de nouveaux
  fichiers.
- Acceptation par le mainteneur : discussion en amont, mesures à l'appui.
