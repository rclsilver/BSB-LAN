# HTTP réactif pendant les échanges avec le chauffage — plan d'implémentation

> **Pour les agents d'exécution :** sous-compétence REQUISE :
> superpowers:subagent-driven-development (recommandé) ou
> superpowers:executing-plans, tâche par tâche. Les étapes utilisent des cases
> à cocher (`- [ ]`).

**But :** servir `/JL`, `/JV` et `/dumpstate` pendant les attentes du bus BSB/LPB,
mettre en file les autres requêtes HTTP et les commandes MQTT, et découper la
journalisation, sans changer la chronologie du bus.

**Architecture :** le pilote `BSB` appelle un crochet facultatif pendant ses
attentes longues. Le sketch y branche un service qui gère une réception HTTP
non bloquante (table de places, liste blanche servie dans un contexte isolé,
503 en surcharge) et maintient MQTT. La boucle principale traite, à chaque
passage, une requête en file (code existant, via un client qui rejoue la ligne
déjà lue), une commande MQTT en file et un pas de journalisation. La logique
pure vit dans de petits en-têtes sous `BSB_LAN/src/`, testés sur l'hôte avec
g++.

**Pile technique :** Arduino C++ (cœur ESP32 3.3.13, cœur SAM pour la Due),
`arduino-cli`, g++ 12 pour les tests sur l'hôte, Python 3 (bibliothèque
standard) pour le script de mesure.

**Spec :** `DESIGN-HTTP-NONBLOCKING.md` (validé le 2026-12-04), et le brief
`BRIEF-HTTP-NONBLOCKING.md`.

## Contraintes globales

- Plateformes : ESP32 (`ESP32-PoE-ISO`, `ESP32-EVB`, ESP32 générique), Arduino
  Due. Pas de dépendance obligatoire à FreeRTOS, à un second cœur ni à un GPIO.
- Bus BSB, LPB et PPS : logique de trame, CRC, collisions, diffusion et
  retransmission inchangées. Sans crochet enregistré, le pilote se comporte à
  l'identique, octet pour octet et milliseconde pour milliseconde.
- Pas d'accès au bus depuis le crochet. Pas d'écriture dupliquée.
- Routes, formats, authentification, `PASSKEY` et IP de confiance inchangés.
  Seul nouveau code HTTP : `503` en surcharge ou après 30 s d'attente en file.
- Valeurs par défaut :
  - `BSB_HTTP_SLOTS` : 4 sur ESP32, 2 ailleurs ;
  - `BSB_HTTP_QUEUE_MAX_AGE` : 30000 ms ;
  - délai de lecture de la requête : 5000 ms ;
  - crochet appelé au plus une fois toutes les 10 ms ;
  - `Retry-After` : 5.
  Les deux premières se redéfinissent dans `BSB_LAN_config.h`, selon la
  convention de `QUERY_RETRIES` (`BSB_LAN.ino:116`).
- Code, commentaires et identifiants en anglais, dans le style du projet :
  indentation de 2 espaces, `printToDebug`/`printFmtToDebug` pour les traces.
- Jamais de `BSB_LAN_config.h` ni de `BSB_LAN_custom_defs.h` dans l'arbre : la
  compilation travaille sur une copie.
- Commits : uniquement avec le feu vert de Thomas, signés GPG (vérifier que la
  clé est en cache avant), sans ligne `Co-Authored-By`. Branche
  `http-nonblocking` ; les branches de PR amont seront refaites plus tard par
  cherry-pick, sans le brief, le design ni ce plan.

## Points d'attention pour la revue

Cas implicites dans la spec qu'aucune tâche ne teste naturellement, du plus
probable au moins probable. Chaque ligne est reprise par un test de la tâche
indiquée.
1. Un client qui envoie sa ligne de requête octet par octet, sur plusieurs
   passages, doit être classé exactement comme s'il l'avait envoyée d'un coup
   (tâche 6, `request_line_read_incrementally`).
2. Une ligne de requête plus longue que le tampon doit partir en file et être
   rejouée sans perte (tâche 6, `overlong_line_is_queued_and_replayed`).
3. Les échos de nos propres publications MQTT (`…/status`, `/meta/`) ne
   doivent jamais remplir la file des commandes (tâche 9,
   `status_topic_is_own`).
4. Une réponse qui arrive pendant le crochet, juste avant l'échéance de 3 s,
   doit être lue (tâche 3, `reply_arriving_during_hook_after_deadline_is_read`).
5. Un paramètre de journalisation vide (`number <= 0`) ne doit ni lire le bus
   ni consommer un passage (tâche 10, `empty_entries_are_skipped_in_one_step`).

---

### Tâche 1 : outillage de compilation, compilation de référence, script de mesure

**Fichiers :**
- Créer : `tests/build/compile.sh`
- Créer : `tests/hardware/measure_http_latency.py`

**Interfaces :**
- Produit : `tests/build/compile.sh <fqbn> [--src <sketch-dir>]
  [--build-dir <dir>]`. Le script copie le sketch (par défaut `BSB_LAN/`)
  dans `<dir>/BSB_LAN` (par défaut `$TMPDIR/bsb-build/<fqbn normalisé>`), y
  place `BSB_LAN_config.h` et `BSB_LAN_custom_defs.h` à partir des
  `.default`, compile avec `arduino-cli`, affiche les tailles (programme et
  RAM) et une dernière ligne `SIZE <fqbn> program=N/M ram=N/M`, et sort en
  erreur si la compilation échoue.
- Produit : `measure_http_latency.py --url URL [--user U --password P]
  [--count 300] [--interval 1.0] [--timeout 60] [--csv FILE]`. Affiche
  min, p50, p95, p99, max et le nombre d'échecs. Le délai est mesuré de
  l'envoi à la fin du corps.

- [ ] **Étape 1 : installer `arduino-cli` dans `~/.local/bin`** (archive de
  release GitHub, sans sudo). Puis `arduino-cli core update-index` avec l'URL
  supplémentaire
  `https://espressif.github.io/arduino-esp32/package_esp32_index.json`,
  `arduino-cli core install esp32:esp32@3.3.13 arduino:sam`, et
  `arduino-cli lib install Ethernet` (comme la CI amont).
  Vérifier : `arduino-cli core list` affiche `esp32:esp32 3.3.13` et
  `arduino:sam`.
- [ ] **Étape 2 : écrire `tests/build/compile.sh`.** Utiliser
  `--libraries BSB_LAN/libraries` comme la CI amont seulement si le dossier
  existe. FQBN à couvrir :
  - `esp32:esp32:esp32-poe-iso:PartitionScheme=min_spiffs` ;
  - `esp32:esp32:esp32-evb:PartitionScheme=min_spiffs` ;
  - `esp32:esp32:esp32:PartitionScheme=min_spiffs` ;
  - `arduino:sam:arduino_due_x`.
  Si un C3/C6 Olimex est disponible (`arduino-cli board listall olimex`), noter
  son FQBN dans le script en commentaire, sans l'imposer.
- [ ] **Étape 3 : compiler les 4 cibles sur le commit de départ** et noter les
  tailles dans `$SCRATCH/baseline-sizes.txt`, où `$SCRATCH` est le dossier
  scratch de la session.
  Résultat attendu : 4 compilations réussies. Un échec de référence se signale
  à Thomas avant toute suite, puisque le brief valide seulement l'ESP32-PoE-ISO.
- [ ] **Étape 4 : écrire `measure_http_latency.py`** (urllib, authentification
  Basic, aucun module externe).
- [ ] **Étape 5 : vérifier le script** contre un serveur local
  `python3 -m http.server` lancé dans un dossier du scratch :
  `--count 20 --interval 0.05` affiche 20 succès et des centiles croissants.
- [ ] **Étape 6 : commit** (avec feu vert) :
  `Add build and latency measurement tooling for non-blocking HTTP work`.

### Tâche 2 : banc de test du pilote sur l'hôte, comportement actuel figé

**Fichiers :**
- Créer : `tests/host/Makefile` (cible `test` : compile et exécute tous les
  `*_test.cpp`, avec `-std=gnu++17 -DARDUINO=100 -Wall -Werror -Istubs
  -I../../BSB_LAN/src`)
- Créer : `tests/host/stubs/Arduino.h`, `tests/host/stubs/fake_arduino.cpp`
- Créer : `tests/host/test.h`, `tests/host/telegrams.h`
- Créer : `tests/host/bsb_driver_test.cpp`

**Interfaces :**
- Produit (`test.h`) : `TEST(name)`, `CHECK(cond)`, `CHECK_EQ(a, b)`. `main`
  exécute tous les tests, affiche `N passed, M failed` et renvoie un code non
  nul en cas d'échec.
- Produit (`stubs/Arduino.h`) :
  - types `byte` et `boolean` ;
  - `millis()` : avance l'horloge simulée de 10 µs à chaque appel, pour que
    les boucles d'attente active se terminent ;
  - `delay(ms)` et `delayMicroseconds(us)` : avancent l'horloge simulée ;
  - `random(min, max)` : renvoie `fake::randomValue`, qui vaut `min` par
    défaut ;
  - `pinMode`, `digitalWrite`, `OUTPUT`, `HEX`, `SERIAL_8O1`, `F(x)` ;
  - classes `Print` et `Stream` à méthodes virtuelles ;
  - `Serial` : sortie de trace capturée dans `fake::debugOutput` ;
  - `Serial1` de type `FakeSerial` ;
  - `digitalPinToPort`, `digitalPinToBitMask` et `portInputRegister`, qui
    lisent un niveau de broche interne au simulateur (1 = bus libre, 0 = bus
    tiré bas), piloté uniquement par `fake::setRxBusyBetween()`.
  - Le banc compile avec `-funsigned-char`, comme toutes les cibles : le
    contrôle d'écho de `_send()` compare un `char` à un `byte`. Les délais
    sont bornés des deux côtés, à 1–2 ms près, puisque la simulation est
    déterministe.
- Produit (`namespace fake`) :
  - `reset()` ;
  - `uint32_t nowUs()` ;
  - `scheduleTelegram(uint32_t atUs, const uint8_t* logical, size_t n)` : un
    octet toutes les 2 292 µs, inversé (`^ 0xFF`) comme sur l'UART ;
  - `setEcho(bool)` : écho de chaque octet émis à la fin de son émission ;
  - `corruptEchoOfNextTransmissions(int n)` ;
  - `setRxBusyBetween(uint32_t fromUs, uint32_t toUs)` ;
  - `std::vector<TxByte> txLog` (`{uint32_t atUs; uint8_t logical;}`).
  - `FakeSerial::write` étale les octets à 2 292 µs chacun ;
    `FakeSerial::flush` avance l'horloge jusqu'à la fin de l'émission.
- Produit (`telegrams.h`) : `bsbAnswer(src, dest, type, cmd, payload,
  len)` et `lpbAnswer(...)`, avec un CRC calculé comme `BSB::CRC` et
  `BSB::CRC_LPB` (copie locale). Octets 5 à 8 = `cmd` en ordre naturel,
  comme dans une réponse.

- [ ] **Étape 1 : écrire les tests de caractérisation.** Adresse 0x42,
  destination 0, commande 0x053D0064, type `QUR` (0x06), `fake::randomValue`
  = 1, soit une attente du bus libre de 63 ms :
  - `normal_reply_returns_ok` : réponse à +100 ms →
    `CHECK_EQ(rc, BUS_OK)`, `rx_msg` identique à la réponse, durée < 500 ms ;
    `txLog` = `DC C2 00 0B 06 3D 05 00 64` + CRC.
  - `no_reply_returns_nomatch_after_3000ms` : `rc == BUS_NOMATCH`, durée
    totale dans [3000, 3300) ms.
  - `busy_bus_returns_notfree_without_transmitting` : bus occupé en
    permanence → `rc == BUS_NOTFREE`, `txLog` vide, durée dans
    [1000, 1300) ms.
  - `bus_busy_then_free_transmits_after_backoff` : occupé de 0 à 100 ms →
    `BUS_OK`, premier octet émis à ≥ 146 + 63 ms.
  - `collision_retransmits_telegram` : premier écho corrompu → le télégramme
    apparaît 2 fois dans `txLog`, et le second commence ≥ 146 ms après la fin
    du premier ; `BUS_OK` si la réponse suit.
  - `late_reply_inside_window_is_accepted` (réponse à fin d'émission +
    2 900 ms → `BUS_OK`) ; `reply_after_window_is_ignored` (+3 100 ms →
    `BUS_NOMATCH`).
  - `bad_crc_frame_is_skipped` : trame à CRC faux à +50 ms, bonne trame à
    +200 ms → `BUS_OK`, `rx_msg` = bonne trame.
  - `truncated_frame_is_skipped` : 6 octets puis 50 ms de silence, puis bonne
    trame → `BUS_OK`.
  - `foreign_frame_is_skipped` : réponse pour la destination 0x7F, puis
    commande différente, puis la nôtre → `BUS_OK`.
  - `fifteen_foreign_frames_end_wait` : 15 trames étrangères en 1 s →
    `BUS_NOMATCH` avant 3 000 ms.
  - `iq1_reply_matches_on_type` : type 0x12, réponse de type 0x13 adressée à
    0x42 → `BUS_OK`.
  - `lpb_normal_reply_returns_ok` : `setBusType(BUS_LPB, 0x42, 0x00)`, réponse
    LPB → `BUS_OK`.
  - `pps_send_does_not_wait_for_reply` : `setBusType(BUS_PPS)` → `BUS_OK` et
    durée < 300 ms.
- [ ] **Étape 2 : lancer `make -C tests/host test`.** Attendu : tous PASS,
  sans aucune modification du pilote.
- [ ] **Étape 3 : prouver que les tests peuvent échouer.** Remplacer
  temporairement `3000` par `2000` dans `BSB::Send()`. `make` doit faire
  échouer `no_reply_returns_nomatch_after_3000ms` et
  `late_reply_inside_window_is_accepted`. Revenir en arrière, puis vérifier que
  `git diff BSB_LAN/` est vide.
- [ ] **Étape 4 : commit** : `Add host-side characterization tests for the
  BSB bus driver`.

### Tâche 3 : crochet d'attente facultatif dans le pilote

**Fichiers :**
- Modifier : `BSB_LAN/src/BSB/bsb.h` (API publique et membres privés)
- Modifier : `BSB_LAN/src/BSB/bsb.cpp`, dans `_send()` (les deux
  `delay(146)`), `Send()` (boucle d'attente de la réponse) et
  `GetMessage()` (verrou)
- Test : `tests/host/bsb_hook_test.cpp`

**Interfaces :**
- Produit (`bsb.h`) :
  ```cpp
  typedef void (*BusWaitHook)();
  #define BUS_WAIT_HOOK_INTERVAL_MS 10
  void setWaitHook(BusWaitHook hook);
  void serviceWait(unsigned long ms); // waits at least ms, servicing the hook
  bool inWaitHook();
  ```
- Règles :
  - **`serviceWait(ms)`.** Sans crochet, ou si le crochet est déjà en cours,
    c'est `delay(ms)`. Sinon, jusqu'à `ms` écoulées : un appel du crochet dès
    que 10 ms sont passées depuis la fin du précédent, y compris à l'entrée, et
    `delay(1)` entre deux. `serviceWait(0)` sert donc le crochet une fois au
    plus, et seulement s'il est dû. Partout, deux appels du crochet sont
    séparés d'au moins 10 ms. [décision après revue]
  - **Verrou.** Pendant le crochet, `Send()` et `_send()` renvoient
    `BUS_NOTFREE`, et `GetMessage()` renvoie `false`. Aucun accès à l'UART ni
    à la broche, et la trace `"Bus access refused inside wait hook"`.
  - **Boucle d'attente de la réponse.** Si `GetMessage()` ne donne rien, que
    le crochet est enregistré, que l'échéance n'est pas passée et que 10 ms
    se sont écoulées : appel du crochet. Ensuite, la boucle continue à lire
    tant que `GetMessage()` rend des trames, même après l'échéance, dans la
    limite des 15 trames. Une trame en erreur arrête cette lecture. Sinon,
    `delayMicroseconds(205)`, comme aujourd'hui. [décision après revue]

- [ ] **Étape 1 : écrire les tests qui échouent.**
  - `servicewait_without_hook_is_plain_delay` : la durée est exactement `ms`.
  - `hook_called_during_reply_wait_at_most_every_10ms` (scénario sans
    réponse) : au moins 250 appels, intervalle minimal ≥ 10 ms.
  - `hook_not_called_before_transmission_and_echo_end` : premier appel ≥
    fin du dernier octet émis.
  - `backoff_calls_hook` : bus occupé de 0 à 300 ms → au moins un appel avant
    le premier octet émis.
  - `send_from_hook_is_refused` : le crochet appelle `bus.Send(...)` une fois →
    `BUS_NOTFREE` ; `txLog` ne contient que le télégramme extérieur.
  - `getmessage_from_hook_is_refused` : une trame en attente reste lisible
    après le crochet.
  - `reply_arriving_during_hook_after_deadline_is_read` : à partir de
    2 800 ms, le crochet avance l'horloge de 300 ms ; réponse planifiée à
    2 950 ms → `BUS_OK`.
  - `noop_hook_keeps_outcomes_and_wire_bytes` : les scénarios normal, sans
    réponse, bus occupé et collision de la tâche 2, rejoués avec un crochet
    vide, donnent les mêmes codes et le même `txLog`.
- [ ] **Étape 2 : lancer `make -C tests/host test`.** Attendu : les nouveaux
  tests échouent (API absente), ceux de la tâche 2 passent.
- [ ] **Étape 3 : implémenter.** Membres privés `BusWaitHook waitHook =
  nullptr`, `bool hookRunning = false`, `unsigned long lastHookMs = 0`, et une
  méthode privée `void runWaitHook()`.
- [ ] **Étape 4 : lancer `make -C tests/host test`.** Attendu : tout PASS.
- [ ] **Étape 5 : compiler les 4 cibles** (`tests/build/compile.sh`). Attendu :
  succès, tailles proches de la référence.
- [ ] **Étape 6 : commit** : `bus: add an optional wait hook serviced during
  long bus waits`.

### Tâche 4 : classement des requêtes et contrôle d'authentification

**Fichiers :**
- Créer : `BSB_LAN/src/HttpQueue/HttpRouting.h` (en-tête seul, ne dépend que
  de `<string.h>`)
- Test : `tests/host/http_routing_test.cpp`

**Interfaces :**
- Produit :
  ```cpp
  enum class HttpRoute : uint8_t { Queue, JsonConfig, JsonVersion, DumpStatus };
  HttpRoute classifyRequestLine(const char* line, size_t len, const char* passkey, bool dumpActive);
  bool headerLineGrantsBasicAuth(const char* headerLine, const char* expectedBase64);
  ```
- Règles de `classifyRequestLine` :
  - `dumpActive` et la ligne commence par `GET /dumpstate ` (15 octets) →
    `DumpStatus`, sans regarder la clé ;
  - méthode autre que `GET ` ou `HEAD ` → `Queue` ;
  - chemin = de l'octet qui suit le premier espace jusqu'à l'espace, `\r`,
    `\n` ou la fin suivants ;
  - si `passkey` n'est pas vide, le chemin doit commencer par
    `/<passkey>/`, qu'on retire en gardant le `/` final ; sinon → `Queue` ;
  - chemin exactement `/JL` → `JsonConfig`, exactement `/JV` →
    `JsonVersion`, tout le reste → `Queue`.
- `headerLineGrantsBasicAuth` reproduit la règle actuelle
  (`BSB_LAN.ino:4776`) : `strstr(line, "uthorization: Basic")` et
  `strstr(line, expectedBase64)`.

- [ ] **Étape 1 : écrire les tests qui échouent.**
  - `get_jl_is_json_config`, `head_jv_is_json_version` ;
  - `post_jl_is_queued` ;
  - `jl_with_suffix_is_queued` (`/JL=1`, `/JLx`) ;
  - `passkey_is_required_and_stripped` (`/1234/JL` avec `1234` →
    `JsonConfig` ; `/JL` avec la clé → `Queue` ; `/9999/JL` → `Queue`) ;
  - `dumpstate_only_while_active` ;
  - `dumpstate_ignores_passkey` ;
  - `other_paths_are_queued` (`/JQ=8700`, `/`, `/favicon.ico`, `/ipwe.cgi`,
    `/JI`) ;
  - `authorization_header_matches`, `lowercase_authorization_matches`,
    `wrong_credentials_are_rejected`, `other_header_is_rejected`.
- [ ] **Étape 2 : lancer `make -C tests/host test`.** Attendu : échec à la
  compilation (en-tête absent).
- [ ] **Étape 3 : implémenter `HttpRouting.h`.**
- [ ] **Étape 4 : lancer `make -C tests/host test`.** Attendu : tout PASS.
- [ ] **Étape 5 : commit** : `http: add request-line classification and
  Basic auth helpers`.

### Tâche 5 : client qui rejoue les octets déjà lus

**Fichiers :**
- Créer : `BSB_LAN/src/HttpQueue/PrefixedClient.h`
- Test : `tests/host/prefixed_client_test.cpp` (avec un `FakeClient`
  scriptable dans `tests/host/fake_client.h`, réutilisé à la tâche 6)

**Interfaces :**
- Produit :
  ```cpp
  template <typename Base, uint16_t CAP = 256>
  class PrefixedClient : public Base {
   public:
    PrefixedClient& operator=(const Base& other); // also clears the prefix
    void setPrefix(const uint8_t* data, uint16_t len); // len <= CAP
    int available();
    int read();
    int read(uint8_t* buf, size_t size);
    int peek();
    uint8_t connected(); // true while prefix bytes remain
    void stop();         // also drops the bytes left to replay [after review]
  };
  ```
- `FakeClient` : `available`, `read`, `read(buf, n)`, `peek`, `connected`,
  `stop` (compteur), `write(const uint8_t*, size_t)` (capture), constructible
  par défaut et copiable ; octets entrants et fermeture distante scriptables.

- [ ] **Étape 1 : écrire les tests qui échouent.**
  `prefix_bytes_come_first`, `available_counts_prefix_and_socket`,
  `bulk_read_spans_prefix_and_socket`, `peek_does_not_consume`,
  `assigning_base_clears_prefix`, `connected_while_prefix_remains`.
- [ ] **Étape 2 : lancer `make -C tests/host test`.** Attendu : échec.
- [ ] **Étape 3 : implémenter.** Pas de mot-clé `override` : les signatures
  doivent rester compatibles avec `NetworkClient` et `EthernetClient` même là
  où la méthode de base n'est pas virtuelle.
- [ ] **Étape 4 : lancer `make -C tests/host test`.** Attendu : tout PASS.
- [ ] **Étape 5 : commit** : `http: add a client wrapper that replays
  already-read request bytes`.

### Tâche 6 : file HTTP (places, lecture, classement, 503, ordre d'arrivée)

**Fichiers :**
- Créer : `BSB_LAN/src/HttpQueue/HttpQueue.h`
- Test : `tests/host/http_queue_test.cpp`

**Interfaces :**
- Consomme : `HttpRoute`, `classifyRequestLine` et
  `headerLineGrantsBasicAuth` (tâche 4) ; `FakeClient` (tâche 5).
- Produit :
  ```cpp
  struct HttpQueueConfig {
    unsigned long readTimeoutMs;   // 5000
    unsigned long maxQueueAgeMs;   // BSB_HTTP_QUEUE_MAX_AGE
    const char* passkey;           // "" when unset
    const char* authBase64;        // nullptr when no USER_PASS
  };
  template <typename ClientT, uint8_t SLOTS, uint16_t LINE_CAP = 256>
  class HttpQueue {             // static_assert(SLOTS >= 2)
   public:
    static const char RESPONSE_503[];
    void configure(const HttpQueueConfig& cfg);
    bool canAdmit() const;
    void admit(const ClientT& client, unsigned long now);
    void poll(unsigned long now, bool dumpActive);
    int8_t nextToServe() const;          // whitelist slot ready, or -1
    HttpRoute routeOf(int8_t slot) const;
    bool authorized(int8_t slot) const;
    ClientT& clientOf(int8_t slot);
    void releaseServed(int8_t slot);     // stop() + free
    bool takeQueued(unsigned long now, ClientT& out, uint8_t* prefix, uint16_t& prefixLen);
    uint8_t queuedCount() const;
  };
  ```
- `RESPONSE_503` vaut exactement
  `"HTTP/1.1 503 Service Unavailable\r\nRetry-After: 5\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"`.
- Règles :
  - **Lecture de la ligne.** On consomme les octets disponibles jusqu'au
    premier `\n` inclus, ou jusqu'à `LINE_CAP` octets. Tout ce qui est
    consommé est gardé tel quel, pour être rejoué.
  - **Délai.** Lecture de la ligne ou des en-têtes au-delà de
    `readTimeoutMs` depuis `admit` → `stop()` sans réponse.
  - **Requête en file.** Classée `Queue`, elle est refusée si
    `queuedCount() >= SLOTS - 1` : écriture de `RESPONSE_503`, `stop()`,
    jamais remise. Sinon elle reçoit son heure de mise en file et un numéro
    d'ordre.
  - **Expiration.** Une requête en file depuis plus de `maxQueueAgeMs`
    (strictement) reçoit `RESPONSE_503`. Le contrôle a lieu dans `poll` et
    dans `takeQueued`.
  - **Liste blanche** (`JsonConfig` ou `JsonVersion`) : lecture des lignes
    d'en-tête dans le tampon de la place, `authorized = true` si
    `authBase64 == nullptr` ou si une ligne passe
    `headerLineGrantsBasicAuth`. Prête à servir après la ligne vide.
  - **`DumpStatus`** : prête tout de suite, `authorized = true`.
  - **Client disparu.** Pendant la lecture, `!connected()` et rien à lire →
    `stop()` et place libérée.
  - **Remise.** `takeQueued` rend la plus ancienne requête en file avec ses
    octets consommés, et libère la place sans appeler `stop()`.

- [ ] **Étape 1 : écrire les tests qui échouent** (`SLOTS` = 3, horloge passée
  en paramètre) :
  - `admits_until_slots_are_full` ;
  - `request_line_read_incrementally` (ligne reçue en 3 morceaux) ;
  - `overlong_line_is_queued_and_replayed` (300 octets avant `\n` → `Queue`,
    préfixe = 256 octets) ;
  - `line_timeout_closes_without_response` (rien écrit, `stop` appelé) ;
  - `queued_requests_come_out_fifo_with_exact_prefix` ;
  - `overflow_gets_503_and_is_never_handed_over` (deux en file, la troisième
    reçoit exactement `RESPONSE_503`) ;
  - `reserved_slot_still_serves_whitelist_when_queue_is_full` ;
  - `expired_request_gets_503` (+30 001 ms) ;
  - `request_at_exact_max_age_is_handed_over` (+30 000 ms) ;
  - `whitelist_waits_for_headers_then_is_ready` ;
  - `whitelist_auth_required_when_configured` ;
  - `dumpstate_ready_without_headers` ;
  - `gone_client_is_freed_while_reading` ;
  - `take_does_not_stop_client` ;
  - `release_served_stops_client`.
- [ ] **Étape 2 : lancer `make -C tests/host test`.** Attendu : échec.
- [ ] **Étape 3 : implémenter `HttpQueue.h`.**
- [ ] **Étape 4 : lancer `make -C tests/host test`.** Attendu : tout PASS.
- [ ] **Étape 5 : commit** : `http: add a bounded non-blocking request queue
  with whitelist and overload handling`.

### Tâche 7 : branchement dans le sketch (réception, liste blanche, `/dumpstate`, attentes)

**Fichiers :**
- Créer : `BSB_LAN/include/http_reception.h`, inclus dans `BSB_LAN.ino` après
  `print2webclient.h` et `mqtt_handler.h`
- Modifier `BSB_LAN/BSB_LAN.ino` :
  - valeurs par défaut près de `QUERY_RETRIES` (l. 116) ;
  - `ComClient client;` (l. 410) → `PrefixedClient<ComClient> client;` ;
  - `handleDumpStatusClient()` (l. 797) ;
  - `GetDevId()` : `delay(1)` de la fenêtre de 10 s ;
  - point d'acceptation (l. 4697) et contrôle d'IP (l. 4702) ;
  - contrôle d'authentification (l. 4776) et réponse 401 (l. 4803) ;
  - `/Q` et `/QD` : `delay(500)` et `delay(10)` ;
  - fin de `/QD` ;
  - blocs `/JV` (l. 5845) et `/JL` (l. 6016) ;
  - `setup()`, après `server->begin()` (l. 8332).

**Interfaces :**
- Consomme : tâches 3 à 6.
- Produit (`http_reception.h`) :
  ```cpp
  struct DumpStatusInfo { bool active; DumpState state; uint8_t device; uint16_t current; uint16_t total; uint32_t served; };
  extern DumpStatusInfo dumpStatus;
  bool isTrustedClient(IPAddress ip);   // current rule of BSB_LAN.ino:4702, unchanged
  void printAuthRequired();             // 401 header + auth_req_html, as today
  void printJsonConfigBody();           // generateJSONwithConfig() + "\r\n}\r\n"
  void printJsonVersionBody();          // "\"api_version\": ..." + "\r\n}"
  void printDumpStatus(ComClient& c);   // body moved from handleDumpStatusClient
  void httpReception();                 // admit + poll + serve at most one whitelist slot
  void busWaitService();                // registered with bus->setWaitHook()
  ```
- Règles :
  - **Contexte isolé.** `serveWhitelistSlot()` (statique, interne) sauvegarde
    `client` (objet entier), `bigBuffPos` et `bigBuff[0..bigBuffPos)`,
    `outBuf` et `decodedTelegram`. Elle met `decodedTelegram.telegramDump =
    nullptr`, sert la requête, libère un `telegramDump` éventuel, puis
    restaure tout. Ce contexte est utilisé aussi depuis la boucle principale.
  - **En-tête des réponses JSON.** Pour `/JL` et `/JV`, la liste blanche
    écrit les mêmes octets que la chaîne actuelle :
    `printHTTPheader(HTTP_OK, MIME_TYPE_APP_JSON, HTTP_ADD_CHARSET_TO_HEADER,
    HTTP_FILE_NOT_GZIPPED, HTTP_NO_DOWNLOAD, HTTP_DO_NOT_CACHE)`, puis
    `"\r\n"`, puis `"{\r\n"`, puis le corps. Sans authentification :
    `printAuthRequired()`.
  - **`handleDumpStatusClient(...)`** garde sa signature. Elle met à jour
    `dumpStatus` (`active = true`), appelle `bus->serviceWait(0)` (crochet
    servi s'il est dû) et renvoie `true` si `dumpStatus.served` a augmenté.
    Les boucles de `/QD` l'appellent à répétition, donc une requête
    `/dumpstate` est servie en 10 ms au plus. `dumpStatus.active = false`
    juste avant le `forcedflushToWebClient(); break;` final de `/QD`.
  - **`busWaitService()`** : verrou statique contre la récursion, puis
    `esp_task_wdt_reset()` sur ESP32, puis `httpReception()`.
    `httpReception()` reconfigure la file à chaque appel : `PASSKEY`, base64
    de `USER_PASS` ou `nullptr`, 5000, `BSB_HTTP_QUEUE_MAX_AGE`. Elle sort
    tout de suite si `server == nullptr`.
  - **Boucle principale.** `client = server->accept();` devient
    `httpReception();`, puis, si `client_flag == false`, `takeQueued(...)`
    → `client = next; client.setPrefix(...)`, sinon `client = ComClient();`.
    Le reste du bloc HTTP ne change pas.
  - **`/dumpstate` après revue.** `/QD` publie l'état « en cours » dès son
    démarrage (`handleDumpStatusClient(DUMP_RUNNING, 0, 0, 0)`), et la chaîne
    répond à `/dumpstate` par `printDumpStatus(client)`, à côté de
    `/favicon.svg`, avant la clé. Ainsi, une requête `/dumpstate` lue avant le
    démarrage de `/QD`, et restée en file derrière lui, reçoit l'état final au
    lieu de passer par la chaîne générique. La taille de la ligne rejouée est
    la constante `BSB_HTTP_LINE_CAP` (256).
  - **Attentes du sketch.** Les 7 `delay(500)` et 2 `delay(10)` de `/Q` et
    `/QD`, ainsi que le `delay(1)` de `GetDevId()`, deviennent
    `bus->serviceWait(...)` avec la même durée.

- [ ] **Étape 1 : écrire `http_reception.h`.** Extraire `isTrustedClient`,
  `printAuthRequired` et les deux corps JSON, puis remplacer les blocs
  correspondants de la chaîne par ces appels, sans autre changement.
- [ ] **Étape 2 : vérifier par lecture que les fonctions de la liste blanche
  n'atteignent ni `strtok`, ni `query`, ni `set`, ni `bus->Send`/`GetMessage`,
  ni l'EEPROM**, en suivant le graphe d'appels de
  `generateJSONwithConfig()`. Noter le résultat dans le message de commit.
- [ ] **Étape 3 : lancer `make -C tests/host test`.** Attendu : PASS.
- [ ] **Étape 4 : compiler les 4 cibles.** Attendu : succès. Noter les tailles
  et comparer à la référence : le surcoût en RAM statique doit rester sous
  4 Ko sur Due et 5 Ko sur ESP32, sauvegarde et file comprises. [après revue :
  mesuré +3,4 Ko et +4,4 Ko]
- [ ] **Étape 5 : commit** : `http: serve /JL, /JV and /dumpstate during bus
  waits and queue other requests`.

### Tâche 8 : `/JL` indépendant du dernier télégramme décodé

**Fichiers :**
- Modifier : `BSB_LAN/include/http_reception.h` (`printJsonConfigBody`)

**Interfaces :**
- Consomme : `printJsonConfigBody()` (tâche 7), `resetDecodedTelegram()`
  (`BSB_LAN.ino:1470`).

- [ ] **Étape 1 : appeler `resetDecodedTelegram()` en tête de
  `printJsonConfigBody()`**, avec un commentaire qui explique que
  `listEnumValues()` lit `decodedTelegram`.
- [ ] **Étape 2 : compiler les 4 cibles.** Attendu : succès.
- [ ] **Étape 3 : commit séparé** (pour pouvoir en faire une PR à part) :
  `Make /JL output independent of the last decoded telegram`.
- [ ] **Étape 4 : ajouter le contrôle matériel à la tâche 11.** Lire un
  paramètre ENUM désactivable (`enable_byte > 1`) avec `/JQ`, puis `/JL`, et
  comparer la première entrée `possibleValues` avant et après.

### Tâche 9 : file des commandes MQTT et service pendant les attentes

**Fichiers :**
- Créer : `BSB_LAN/src/MqttCommandQueue/MqttCommandQueue.h`
- Modifier : `BSB_LAN/include/mqtt_handler.h` (callback, l. 553)
- Modifier : `BSB_LAN/include/http_reception.h` (`busWaitService`)
- Modifier : `BSB_LAN/BSB_LAN.ino` (l. 7055, valeurs par défaut)
- Test : `tests/host/mqtt_command_queue_test.cpp`

**Interfaces :**
- Produit :
  ```cpp
  template <uint8_t N, uint16_t TOPIC_CAP, uint16_t PAYLOAD_CAP>
  class MqttCommandQueue {
   public:
    bool hasRoom() const;
    bool empty() const;
    bool push(const char* topic, const uint8_t* payload, unsigned int length); // copies, NUL-terminates; false if full or too long
    bool front(char*& topic, uint8_t*& payload, unsigned int& length);         // in place, stable until popFront()
    void popFront();
  };
  bool mqttIsOwnPublication(const char* topic, const char* prefix);
  ```
- Valeurs par défaut (`BSB_LAN.ino`) : `MQTT_CMD_QUEUE_LEN 2`,
  `MQTT_CMD_TOPIC_LEN 256`, `MQTT_CMD_PAYLOAD_LEN 2048` (comme
  `setBufferSize(2048)`).
- `mqttIsOwnPublication` : vrai si `topic` commence par `prefix` et que la
  suite commence par `/meta/` ou se termine par `/status`.
- Sketch :
  - **Renommage.** L'actuel `mqtt_callback` devient
    `mqtt_process_command(char*, byte*, unsigned int)`, corps inchangé.
  - **Nouveau `mqtt_callback`.** On ignore nos propres publications ; sinon
    `push`, avec une trace si `push` échoue.
  - **`mqtt_process_queued_command()`.** `front`, puis
    `mqtt_process_command`, puis `popFront`.
  - **Boucle principale.** `MQTTPubSubClient->loop()` n'est appelé que si
    `hasRoom()`, suivi d'une commande traitée par passage.
  - **Dans `busWaitService()`.** Même condition d'activation MQTT que dans la
    boucle (`!localAP`, broker défini, `CF_LOGMODE_MQTT`), client non nul et
    connecté, et `hasRoom()` → `MQTTPubSubClient->loop()`. Jamais de
    `mqtt_connect()`.

- [ ] **Étape 1 : écrire les tests qui échouent.**
  - `push_until_full_then_refuse`, `fifo_order` ;
  - `front_is_stable_while_pushing` ;
  - `payload_is_copied_and_nul_terminated` (le tampon source est modifié
    après `push`) ;
  - `too_long_topic_is_refused`, `max_payload_is_accepted` ;
  - `pop_removes_exactly_one` ;
  - `status_topic_is_own`, `main_status_is_own`, `meta_is_own` ;
  - `set_command_is_not_own`, `main_poll_is_not_own`,
    `legacy_prefix_topic_is_not_own`, `other_prefix_is_not_own`.
- [ ] **Étape 2 : lancer `make -C tests/host test`.** Attendu : échec.
- [ ] **Étape 3 : implémenter le module, puis le branchement dans le
  sketch.**
- [ ] **Étape 4 : lancer `make -C tests/host test` et compiler les 4 cibles.**
  Attendu : PASS et succès.
- [ ] **Étape 5 : commit** : `mqtt: queue incoming commands and keep the
  client serviced during bus waits`.

### Tâche 10 : journalisation découpée (MQTT, SD/UDP, moyennes 24 h)

**Fichiers :**
- Créer : `BSB_LAN/src/LogBatch/LogBatch.h`
- Modifier : `BSB_LAN/BSB_LAN.ino`
  - lot MQTT (l. 7057–7101) ;
  - lot SD/UDP (l. 7107–7220) ;
  - moyennes (l. 7224–7300) ;
  - début de `loop()` (arbitre).
- Test : `tests/host/log_batch_test.cpp`

**Interfaces :**
- Produit :
  ```cpp
  class LogBatch {
   public:
    bool active() const;
    void start();                  // cursor = 0, active = true
    int16_t next(int16_t count);   // next index, or -1; becomes inactive after returning the last index
  };
  bool logIntervalDue(unsigned long now, unsigned long last, unsigned long intervalSec, bool force);
  template <typename P>
  int16_t nextNonEmpty(LogBatch& batch, const P* params, int16_t count); // skips params[i].number <= 0
  class LogStepArbiter {
   public:
    static const uint8_t SOURCES = 3; // 0 = MQTT, 1 = SD/UDP, 2 = averages
    void beginPass();
    bool request(uint8_t source);    // records the wish; true if this source may do its single step now
  };
  ```
- `logIntervalDue` = `((now - last >= intervalSec * 1000) && intervalSec > 0)
  || force`, valable au passage à zéro de `millis()`.
- `LogStepArbiter` : au plus un pas par passage. À `beginPass()`, la source
  autorisée est la première, après la dernière qui a fait un pas (ordre
  circulaire), parmi celles qui en voulaient un au passage précédent. Si
  aucune n'en voulait, le premier demandeur du passage est servi.
- Sketch, pour chacune des trois sources :
  - **Démarrage.** Le lot démarre s'il est inactif et à échéance. Les
    minuteurs gardent leur sémantique : `lastMQTTTime` au démarrage,
    `lastLogTime` à la fin, `lastAvgTime` à la fin. `log_now` déclenche un
    démarrage s'il est inactif ; `log_now = 0` au démarrage du lot SD/UDP.
  - **Un pas.** Si `logArbiter.request(source)` est vrai : sauter les entrées
    `number <= 0` dans le même pas, appliquer la destination explicite
    (`set_temp_destination`), `query()`, produire la sortie actuelle, puis
    revenir à la destination par défaut et restaurer `my_dev_*` avant la fin du
    pas.
  - **SD/UDP.** L'espace libre et l'adresse de diffusion sont calculés au
    démarrage du lot. Le fichier est ouvert et fermé à chaque ligne.
  - **Moyennes.** Le passage de `avgCounter == 1441` se fait au démarrage ;
    `avgCounter++` et l'écriture du fichier des moyennes, en fin de lot.

- [ ] **Étape 1 : écrire les tests qui échouent.**
  - `batch_visits_each_index_once_in_order` ;
  - `batch_is_inactive_after_last_index` ;
  - `next_on_empty_count_returns_minus_one` ;
  - `due_when_interval_elapsed`, `never_due_with_zero_interval_unless_forced`,
    `forced_is_due`, `due_across_millis_wraparound` ;
  - `single_source_steps_every_pass`, `three_sources_rotate`,
    `at_most_one_step_per_pass`, `new_source_gets_turn_within_one_pass` ;
  - `empty_entries_are_skipped_in_one_step` : avec `{0, 8700, -1, 8740}`,
    deux appels à `nextNonEmpty` rendent 1 puis 3, puis le lot est inactif.
- [ ] **Étape 2 : lancer `make -C tests/host test`.** Attendu : échec.
- [ ] **Étape 3 : implémenter `LogBatch.h`, puis réécrire les trois blocs**
  autour de `LogBatch`, `nextNonEmpty` et `LogStepArbiter`. Un helper
  statique `logQueryParameter(const parameter&, ...)` porte le changement et
  la restauration de destination, commun aux trois.
- [ ] **Étape 4 : lancer `make -C tests/host test` et compiler les 4 cibles.**
  Attendu : PASS et succès.
- [ ] **Étape 5 : commit** : `logging: read one logged parameter per loop pass`.

### Tâche 11 : kit de validation sur matériel et résultats

**Fichiers :**
- Créer : `tests/hardware/SCENARIOS.md` (procédures S0 à S4, critères,
  tableau de résultats à remplir)
- Hors dépôt : correctif d'instrumentation dans le scratch, à ne pas commiter.
  Il trace `uxTaskGetStackHighWaterMark(NULL)` et `ESP.getMinFreeHeap()` après
  chaque service imbriqué sur ESP32.

- [ ] **Étape 1 : rédiger `SCENARIOS.md`.**
  - **Budget :** `/JL` authentifié en moins de 500 ms au 95e centile et en
    moins de 1,5 s au pire, sur 300 requêtes à 1 par seconde.
  - **Scénarios :** S0 au repos ; S1 sans chauffage, 37 paramètres toutes les
    10 s, MQTT actif ; S2 avec chauffage ; S3 = S2 + `/JQ` de 10 paramètres en
    boucle ; S4 = S1 + `/K` complet.
  - **Critères annexes :**
    - en 30 min de S2, pas de déconnexion MQTT ;
    - `freeram` de `/JI` stable ;
    - nombre d'erreurs 261 en S2 et S3 pas plus élevé qu'avant ;
    - sorties `/JL`, `/JQ` et `/JS` identiques avant et après (`diff`) ;
    - contrôle `/JL` de la tâche 8 ;
    - après un paramètre journalisé avec `!<dest>`, `/JI` montre la
      destination par défaut ;
    - un `/S` en file au-delà de 30 s reçoit 503 et l'écriture n'a pas lieu ;
    - pile minimale sur ESP32 au-dessus de 1 Ko.
- [ ] **Étape 2 : construire les deux firmwares** (référence et branche) pour
  ESP32-PoE-ISO, et les publier à Thomas avec `SCENARIOS.md`.
- [ ] **Étape 3 : Thomas exécute les scénarios.** Reporter ses chiffres dans
  le tableau, sans rien inventer, et marquer comme « non exécuté » tout ce qui
  manque (LPB, PPS, Due).
- [ ] **Étape 4 : commit** : `Add hardware validation scenarios for
  non-blocking HTTP`.

### Tâche 12 : descriptions de PR amont

**Fichiers :**
- Hors dépôt : `$SCRATCH/pr-descriptions.md`, publié comme artefact.

- [ ] **Étape 1 : rédiger, en anglais, une description par PR** (1 : crochet et
  tests ; 2 : réception et liste blanche, avec tâche 7 ; 3 : correction `/JL` ;
  4 : MQTT ; 5 : journalisation). Pour chacune : problème mesuré, changement,
  compatibilité, avec le 503 mis en avant dans la PR 2, chemins restant
  synchrones, limites, vérifications réellement exécutées.
- [ ] **Étape 2 : publier l'artefact et attendre Thomas.** Rien n'est poussé
  ni ouvert en amont sans son accord explicite pour chaque PR.
