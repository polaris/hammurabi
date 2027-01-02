# Geführte Tour durch den Code von hammurabi

Diese Tour führt in 19 Stationen durch den ganzen Code, von den Bytes auf der Leitung bis zu den Programmen und
Tests. Sie ist der praktische Begleiter zum Systemhandbuch in [`docs/handbuch/`](handbuch/): Das Handbuch erklärt
Raft, das Design und die Entscheidungen; die Tour zeigt, wo das alles im Code steht und in welcher Reihenfolge man
es am besten liest.

**So benutzt du die Tour**

- Geh die Stationen der Reihe nach durch. Jede baut auf den vorigen auf; die Reihenfolge folgt den Schichten von
  unten nach oben.
- Jede Station nennt ihr *Ziel*, die Stellen zum *Lesen* (anklickbar, mit Zeilen), worauf du *achten* sollst,
  und manchmal etwas zum *Ausprobieren*.
- Am Ende jeder Station stehen Fragen. Beantworte sie erst selbst, bevor du die Antwort aufklappst.
- Der Verweis „Handbuch, Kapitel N“ sagt, wo die Theorie dazu steht. Das Handbuch baust du mit
  `typst compile --root . docs/handbuch/handbuch.typ`.
- Ist Raft neu für dich, lies vorher die Kapitel 1 bis 6 des Handbuchs. Die Tour setzt den Algorithmus voraus und
  zeigt, wie er im Code aussieht.
- Rechne mit sechs bis acht Stunden für alles. Die Stationen 5 bis 7 (der Raft-Kern) sind die wichtigsten.

Die Zeilenangaben gelten für den Stand dieses Dokuments; ein Skript prüft sie (siehe Ende).

---

## Station 0: Bauen, starten, ausprobieren

**Ziel:** Das System einmal laufen sehen, bevor du den Code liest.

```sh
python3 -m venv .venv && source .venv/bin/activate && pip install -r requirements.txt
conan profile detect --exist-ok
conan install . --build=missing -s build_type=Debug -s compiler.cppstd=23 -c tools.cmake.cmaketoolchain:generator=Ninja
cmake --preset conan-debug
cmake --build --preset conan-debug
ctest --preset conan-debug                 # alle 335 Tests
ctest --preset conan-debug -L chaos        # nur die drei Chaos-Tests
```

```sh
scripts/cluster.sh start 3
cli=./build/Debug/apps/cli/hammurabi-cli
$cli put city Babylon
$cli cas city --expect Babylon Ur
scripts/cluster.sh status
scripts/cluster.sh kill 1          # ein Absturz; war 1 der Leader, wird neu gewählt
$cli get city
scripts/cluster.sh restart 1
scripts/cluster.sh wipe            # alles anhalten und run/ löschen
```

**Ausprobieren:** Jeder Knoten schreibt nach `run/<id>.log`. Mit `tail -f run/2.log` siehst du nach `kill`, wie
ein Knoten Candidate und dann Leader eines neuen Terms wird. Mehr zeigt `--verbose`, wenn du es in `start_node` in
`scripts/cluster.sh` an den Aufruf des Servers anhängst.

---

## Station 1: Die Landkarte

**Ziel:** Wissen, welche Bibliothek was tut und wer wen kennt. *Handbuch, Kapitel 7.*

**Lesen**

- [CMakeLists.txt](../CMakeLists.txt): Optionen, Abhängigkeiten, Unterverzeichnisse.
- Die Bibliotheken und ihre Abhängigkeiten, je eine Zeile `target_link_libraries`:
  [wire](../src/wire/CMakeLists.txt), [raft](../src/raft/CMakeLists.txt#L4), [kv](../src/kv/CMakeLists.txt#L5),
  [replica](../src/replica/CMakeLists.txt#L4), [storage](../src/storage/CMakeLists.txt#L5),
  [net](../src/net/CMakeLists.txt#L10).
- [cmake/HammurabiTargetOptions.cmake](../cmake/HammurabiTargetOptions.cmake): Warnungen und Sanitizer pro Ziel,
  immer `PRIVATE`.

**Achte auf:** `wire` ist die Basis; `raft` und `kv` kennen sich nicht; `replica` verbindet beide; nur `net`
linkt `asio::asio`.

**Fragen**

1. Warum hängt `hammurabi_storage` von `hammurabi_raft` ab, aber nicht von `hammurabi_kv`?
2. Warum setzt `hammurabi_target_warnings` seine Optionen `PRIVATE`?

<details><summary>Antworten</summary>

1. Der Speicher schreibt Raft-Zustand: Term, Stimme und Log-Einträge. Was in einem Eintrag steht, ist für ihn
   eine Folge von Bytes; Befehle muss er nicht verstehen.
2. Damit die Warnungen nur beim Übersetzen dieser Bibliothek gelten und nicht an alle weitergereicht werden, die
   sie benutzen, etwa an Tests mit eigenen Einstellungen.

</details>

---

## Station 2: Bytes lesen und schreiben

**Ziel:** Den Baukasten aller Formate verstehen. *Handbuch, Kapitel 9 und Anhang A.*

**Lesen**

- [`wire::writer`](../include/hammurabi/wire/codec.h#L34-L57): Zahlen big-endian mit `std::byteswap`,
  Strings mit Längenpräfix.
- [`wire::reader`](../include/hammurabi/wire/codec.h#L59-L98), dazu
  [`finish`](../src/wire/codec.cpp#L70-L78) und [`take_bytes`](../src/wire/codec.cpp#L80-L91).
- [`crc32`](../src/wire/crc32.cpp#L16-L41): die Tabelle entsteht zur Übersetzungszeit (`constexpr`).

**Achte auf:** den *klebrigen Fehler*: Nach dem ersten Fehler liest der `reader` nichts mehr und liefert
Nullwerte; geprüft wird einmal am Ende in `finish`.

**Fragen**

1. Was liefert `take_bytes(10)`, wenn nur noch 4 Bytes übrig sind, und was passiert bei den Aufrufen danach?
2. Aus welchen Gründen kann `finish` eine Ablehnung melden?

<details><summary>Antworten</summary>

1. Eine leere Sicht; der Fehler `truncated` wird gespeichert. Jeder weitere Aufruf liefert sofort eine leere
   Sicht, ohne Eingabe zu verbrauchen; `finish` meldet am Ende `truncated`.
2. Mit dem gespeicherten ersten Fehler, etwa `truncated`, wenn Bytes fehlten, oder `invalid_value`, wenn ein Wert
   ungültig war; oder mit `trailing_bytes`, wenn nach dem Lesen noch Bytes übrig sind.

</details>

---

## Station 3: Raft-Typen und Nachrichten

**Ziel:** Die Daten kennen, mit denen der Raft-Kern arbeitet. *Handbuch, Kapitel 4, 8 und 9.*

**Lesen**

- [`log_entry`](../include/hammurabi/raft/types.h#L47-L52) und die Typ-Aliase darüber. `member` und
  `configuration` dazwischen kommen in Station 17 dran.
- [Die sechs Nachrichten und der Umschlag](../include/hammurabi/raft/messages.h#L14-L77). Die beiden für Snapshots
  kommen in Station 16 dran.
- Kodierung: [`encode(envelope)`](../src/raft/codec.cpp#L199-L207),
  [`read_entries`](../src/raft/codec.cpp#L128-L141),
  [`decode_envelope`](../src/raft/codec.cpp#L254-L297).

**Achte auf:** `operator== = default` in jeder Nachricht (Tests vergleichen ganze Nachrichten) und die geschweiften
Initialisierungen in den `read_…`-Funktionen, die die Lesereihenfolge festlegen.

**Fragen**

1. Ein leeres Datagramm kommt an. Welchen Fehler meldet `decode_envelope`, und warum nicht `invalid_value`, obwohl
   die gelesene Version 0 statt 4 ist?
2. Warum prüft `read_entries` die Anzahl gegen `r.remaining() / min_encoded_entry_size`?

<details><summary>Antworten</summary>

1. `truncated`. Schon das Lesen der Version schlägt fehl und speichert `truncated`; der spätere Aufruf von
   `fail(invalid_value)` ändert den gespeicherten ersten Fehler nicht.
2. Jeder Eintrag braucht mindestens 13 Byte. Kündigt ein Absender mehr Einträge an, als in die übrigen Bytes
   passen, lügt er; ohne die Prüfung würde `reserve` womöglich Gigabytes anfordern.

</details>

---

## Station 4: Die Schnittstelle des Raft-Knotens

**Ziel:** Verstehen, was ein `raft::node` bekommt, was er liefert und was er sich merkt. *Handbuch, Kapitel 7
und 8.*

**Lesen**

- [`config`](../include/hammurabi/raft/node.h#L21-L31): die erste Konfiguration eines neuen Clusters, Timeouts in
  Ticks, Seed.
- [`storage`](../include/hammurabi/raft/node.h#L45-L62) und
  [`memory_storage`](../include/hammurabi/raft/node.h#L64-L77).
- [`output`](../include/hammurabi/raft/node.h#L99-L111): Nachrichten, ein Snapshot zum Neuaufsetzen, committete
  Einträge, fertige und gescheiterte Leseanfragen.
- [`class node`](../include/hammurabi/raft/node.h#L113-L251): öffentliche Funktionen, die drei Rollen
  ([Zeilen 152–177](../include/hammurabi/raft/node.h#L152-L177)) und die Member
  ([Zeilen 233–250](../include/hammurabi/raft/node.h#L233-L250)).

**Achte auf:** Der Knoten hat keine Sockets, keine Uhr, keine Threads. Die einzige Wirkung nach außen sind Aufrufe
von `storage`.

**Fragen**

1. Was ginge kaputt, wenn ein Treiber `take_output()` aufriefe und die `committed`-Einträge wegwürfe?
2. Welche Member sind persistent, und woran erkennt man das im Header?

<details><summary>Antworten</summary>

1. Der Knoten hat sie als ausgegeben verbucht (`handed_out_`) und gibt sie nie wieder aus. Die Zustandsmaschine
   übersprünge Befehle und liefe auseinander mit denen der anderen Server. Verlorene `messages` dagegen verkraftet
   Raft wie verlorene Datagramme.
2. `hard_`, `snapshot_` und `log_`; die Kommentare sagen „persistent“. Alle drei werden über `storage`
   geschrieben, bevor der Knoten sich auf sie beruft.

</details>

---

## Station 5: Die Wahl

**Ziel:** Den Weg vom Timeout zum Leader im Code nachvollziehen. *Handbuch, Kapitel 3 und 8.*

**Lesen, in dieser Reihenfolge**

1. [Konstruktor](../src/raft/node.cpp#L81-L105): lädt Term, Stimme und Log.
2. [`tick`](../src/raft/node.cpp#L107-L120): Heartbeat für den Leader, Timeout für alle anderen.
3. [`become_candidate`](../src/raft/node.cpp#L723-L736): Term erhöhen, für sich stimmen, speichern, fragen.
4. [`receive`](../src/raft/node.cpp#L132-L148): die Regel für höhere und niedrigere Terms, bevor irgendein Handler läuft.
5. [`handle(request_vote)`](../src/raft/node.cpp#L174-L187): die Wahlregel.
6. [`handle(request_vote_reply)`](../src/raft/node.cpp#L189-L194) und
   [`become_leader_if_won`](../src/raft/node.cpp#L738-L747).
7. [`become_leader`](../src/raft/node.cpp#L749-L757): `next_index`, `match_index`, No-op.
8. [`adopt_term`](../src/raft/node.cpp#L709-L715), [`become_follower`](../src/raft/node.cpp#L717-L721),
   [`reset_election_timer`](../src/raft/node.cpp#L759-L763).

**Tests dazu:** [die Wahlregel als Tabelle](../tests/unit/raft_node_tests.cpp#L267-L304),
[eine doppelte Antwort ist eine Stimme](../tests/unit/raft_node_tests.cpp#L400-L412).

**Achte auf:** [Zeile 178](../src/raft/node.cpp#L178) vergleicht Paare: erst der letzte Term, dann der letzte
Index. [Zeile 183](../src/raft/node.cpp#L183) speichert die Stimme, bevor die Antwort hinausgeht.

**Fragen**

1. Ein Candidate bekommt ein AppendEntries aus *seinem* Term. Was passiert, und wo steht das?
2. Warum darf ein Server, der schon für B gestimmt hat, B noch einmal zusagen (`*hard_.voted_for == from`)?
3. Wo genau entsteht die Zufälligkeit des Timeouts, und warum ist sie reproduzierbar?

<details><summary>Antworten</summary>

1. Er wird Follower: [`handle(append_entries)`](../src/raft/node.cpp#L196-L198) ruft `become_follower(from)`.
   Ein Leader desselben Terms hat die Wahl schon gewonnen.
2. Das ist dieselbe Stimme, nur eine verdoppelte oder wiederholte Anfrage. Eine zweite Zusage an denselben
   Candidate kann keinen zweiten Leader erzeugen.
3. In `reset_election_timer`: Der Timeout ist `election_timeout_ticks` plus `rng_()` modulo
   `election_timeout_ticks`, also 15 bis 29 Ticks. `rng_` ist ein `std::mt19937_64` mit dem Seed aus `config`;
   derselbe Seed ergibt dieselbe Folge.

</details>

---

## Station 6: Die Replikation

**Ziel:** Einen Befehl vom Vorschlag bis zum Commit verfolgen. *Handbuch, Kapitel 4, 5 und 8.*

**Lesen, in dieser Reihenfolge**

1. [`propose`](../src/raft/node.cpp#L511-L523): anhängen, Commit prüfen, sofort senden.
2. [`send_append_entries`](../src/raft/node.cpp#L586-L614) und
   [`broadcast_append_entries`](../src/raft/node.cpp#L635-L641): Stapel bis 1300 Byte.
3. [`handle(append_entries)`](../src/raft/node.cpp#L196-L242): Konsistenzprüfung, vorhandene Einträge
   überspringen, nur bei Konflikt abschneiden, Commit bis `last_verified`.
4. [`truncate_log_from` und `append_to_log`](../src/raft/node.cpp#L314-L330): erst speichern, dann im Speicher ändern.
5. [`handle(append_entries_reply)`](../src/raft/node.cpp#L380-L411): Fortschritt oder schnell zurück.
6. [`maybe_advance_commit`](../src/raft/node.cpp#L444-L465): die Mehrheit über sortierte `match_index`-Werte, nur
   Einträge des eigenen Terms.
7. [`take_output`](../src/raft/node.cpp#L643-L661) und [`term_at`](../src/raft/node.cpp#L769-L775).

**Tests dazu:** [ein verspätetes älteres AppendEntries schneidet nichts ab](../tests/unit/raft_node_tests.cpp#L535-L551),
[Abbildung 8 des Papers](../tests/unit/raft_node_tests.cpp#L774-L812).

**Fragen**

1. Warum nutzt der Erfolgsfall in `handle(append_entries_reply)` `std::max` für `next_index` und reagiert nur,
   wenn `match_index` wächst?
2. In `maybe_advance_commit`: Warum ist `matched[majority() - 1]` der höchste Index, der auf einer Mehrheit liegt?
3. Warum hängt der Leader in `propose` an und ruft `maybe_advance_commit`, obwohl noch kein Follower den Eintrag hat?

<details><summary>Antworten</summary>

1. Antworten können verdoppelt und vertauscht ankommen. Eine alte Erfolgsmeldung mit kleinerem `match_index`
   darf `next_index` nicht zurücksetzen, und eine doppelte soll kein weiteres Senden auslösen.
2. Die Liste enthält den `match_index` jedes Followers und den letzten Index des Leaders, absteigend sortiert. Der
   Eintrag an Position `majority() - 1` ist auf mindestens `majority()` Servern vorhanden: auf ihm selbst und auf
   allen davor.
3. In einem Cluster aus einem einzigen Server ist der Leader allein die Mehrheit; dann ist der Eintrag sofort
   committed. Bei mehr Servern ändert der Aufruf nichts.

</details>

---

## Station 7: ReadIndex

**Ziel:** Linearisierbares Lesen ohne Log-Eintrag verstehen. *Handbuch, Kapitel 6.*

**Lesen**

- [`request_read`](../src/raft/node.cpp#L467-L480): warten, bis ein Eintrag des eigenen Terms committed ist.
- [`start_reads`](../src/raft/node.cpp#L482-L489): `read_index` merken, neue Runde, sofort senden.
- [`confirmed`](../src/raft/node.cpp#L491-L497): der Leader und alle, die die Runde bestätigt haben.
- [Die Leseanfragen in `maybe_advance_commit`](../src/raft/node.cpp#L459-L463) und in
  [`take_output`](../src/raft/node.cpp#L643-L661).
- [`fail_reads`](../src/raft/node.cpp#L499-L509), aufgerufen aus `become_follower`.

**Test dazu:** [eine Leseanfrage zählt nur Bestätigungen ihrer Runde](../tests/unit/raft_node_tests.cpp#L1074-L1107).

**Fragen**

1. Warum ruft `start_reads` sofort `broadcast_append_entries` auf, statt auf den nächsten Heartbeat zu warten?
2. Warum zählt auch eine *ablehnende* AppendEntries-Antwort als Bestätigung der Runde?

<details><summary>Antworten</summary>

1. Sonst wartete jede Leseanfrage bis zu einem Heartbeat-Intervall (5 Ticks) zusätzlich. So genügt eine
   Nachrichtenrunde.
2. Auch ein Follower, der ablehnt, antwortet im Term des Leaders und erkennt ihn damit als Leader an. Das ist
   alles, was ReadIndex wissen muss; ob die Logs schon übereinstimmen, spielt dafür keine Rolle.

</details>

---

## Station 8: Zustandsmaschine und Sessions

**Ziel:** Sehen, wie Befehle ausgeführt und Wiederholungen erkannt werden. *Handbuch, Kapitel 6 und 9.*

**Lesen**

- [Die Operationen und `command`](../include/hammurabi/kv/command.h#L11-L48).
- [`class state_machine`](../include/hammurabi/kv/state_machine.h#L21-L59).
- [`state_machine::apply`](../src/kv/state_machine.cpp#L90-L135): Anmeldung, Befehle ohne Session, Wiederholungen,
  Lücken.
- [`evict_if_full`](../src/kv/state_machine.cpp#L219-L227) und [`execute(cas)`](../src/kv/state_machine.cpp#L251-L262).
- Formate: [`encode(command)`](../src/kv/state_machine.cpp#L264-L270),
  [`read_operation`](../src/kv/state_machine.cpp#L299-L315), [`request`](../include/hammurabi/kv/protocol.h#L23-L28),
  [`decode_request`](../src/kv/protocol.cpp#L159-L182).

**Fragen**

1. Warum prüft `apply` `cmd.sequence != 0`, bevor es eine Wiederholung erkennt?
2. Was antwortet `apply` auf Nummer 5, wenn die Session zuletzt Nummer 3 ausgeführt hat, und warum wird nichts
   ausgeführt?
3. Warum darf `evict_if_full` die ganze Map durchsuchen (O(n))?

<details><summary>Antworten</summary>

1. Direkt nach der Anmeldung ist `last_sequence` 0, und es gibt kein Ergebnis zum Wiederholen. Eine Anfrage mit
   Nummer 0 würde sonst als „Wiederholung“ beantwortet, ohne je ausgeführt zu werden.
2. `malformed`. Eine Lücke heißt, dass der Client falsch nummeriert; ein echter Client schickt erst Nummer 4.
   Ausgeführt wird nur genau die nächste Nummer.
3. Nur `register_client` lässt die Map wachsen, also läuft die Suche nur bei einer Anmeldung, nicht bei jedem
   Befehl.

</details>

---

## Station 9: Die Replica

**Ziel:** Die Verbindung zwischen Raft, Zustandsmaschine und wartenden Clients verstehen. *Handbuch, Kapitel 9.*

**Lesen**

- [`class replica`](../include/hammurabi/replica/replica.h#L40-L83).
- [`follows_session_rules`](../src/replica/replica.cpp#L41-L50): offensichtlich falsche Anfragen kommen gar nicht
  erst ins Log.
- [`submit`](../src/replica/replica.cpp#L95-L121): Leseanfragen über ReadIndex, Schreibzugriffe über `propose`.
  Die zweite Fassung von `submit`, für Admin-Anfragen, kommt in Station 17 dran.
- [`take_output`](../src/replica/replica.cpp#L171-L269): erst einen Snapshot einspielen, falls einer kommt, dann
  anwenden, vielleicht kompaktieren, Leseanfragen beantworten und aufräumen. Die Snapshots kommen in Station 16
  dran.
- [`to_response`](../src/replica/replica.cpp#L297-L305): aus dem Leader-Hinweis wird mit `std::optional::transform`
  eine Client-Adresse.

**Test dazu:** [eine wartende Leseanfrage nach Verlust der Mehrheit](../tests/unit/replica_tests.cpp#L599-L619).

**Fragen**

1. Woran erkennt `take_output`, dass ein committeter Eintrag wirklich der ist, auf den ein Client wartet?
2. Warum beantwortet `take_output` Leseanfragen erst *nach* der Schleife über die committeten Einträge?

<details><summary>Antworten</summary>

1. Am Term: `pending_` merkt sich Index *und* Term des Vorschlags. Ein Leader schreibt jeden Index nur einmal pro
   Term; stimmt der Term überein, ist es derselbe Eintrag. Sonst hat ein anderer Leader ihn überschrieben, und der
   Client bekommt „nicht Leader“.
2. Der Knoten meldet eine Leseanfrage als bereit, sobald die Einträge bis zu ihrem `read_index` ausgegeben sind.
   Diese Einträge müssen erst angewendet sein, sonst läse die Anfrage einen veralteten Zustand.

</details>

---

## Station 10: Die Simulation

**Ziel:** Verstehen, wie ein ganzer Cluster samt Netzfehlern in einem Prozess läuft und wie Fehler gefunden
werden. *Handbuch, Kapitel 12.*

**Lesen**

- Das Netz: [`send`](../tests/sim/network.h#L121-L137) und [`deliver`](../tests/sim/network.h#L140-L150).
- Der Cluster: [`step`](../tests/sim/cluster.cpp#L91-L144), [`distribute`](../tests/sim/cluster.cpp#L175-L205),
  [`crash` und `restart`](../tests/sim/cluster.cpp#L277-L287).
- Der Invariantenprüfer: [`observe_leader`](../tests/sim/invariant_checker.cpp#L41-L51),
  [`check_log_matching`](../tests/sim/invariant_checker.cpp#L65-L83),
  [`check_leader_completeness`](../tests/sim/invariant_checker.cpp#L125-L150).
- Der simulierte Client: [`tick`](../tests/sim/client.cpp#L44-L58), [`receive`](../tests/sim/client.cpp#L60-L97),
  [`abandon`](../tests/sim/client.cpp#L154-L169).
- Der Linearisierbarkeitsprüfer: [die Spezifikation](../tests/sim/linearizability.cpp#L35-L65),
  [die Suche](../tests/sim/linearizability.cpp#L100-L134),
  [pro Schlüssel](../tests/sim/linearizability.cpp#L158-L173).
- Chaos: [Fehlerlagen](../tests/sim/sim_tests.cpp#L97-L120), [Abstürze](../tests/sim/sim_tests.cpp#L139-L155),
  [Invarianten unter Chaos](../tests/sim/sim_tests.cpp#L745-L794),
  [Linearisierbarkeit unter Chaos](../tests/sim/sim_tests.cpp#L835-L875),
  [die vergessene Stimme](../tests/sim/sim_tests.cpp#L1165-L1208).

**Ausprobieren**

```sh
HAMMURABI_SEED=7 ./build/Debug/tests/sim/sim_tests "cluster: under chaos, the clients' history stays linearizable"
```

Baue absichtlich einen Fehler ein, etwa in [`handle(request_vote)`](../src/raft/node.cpp#L177-L178) `>=` durch `>`
ersetzen oder `log_ok` ganz weglassen, und sieh zu, welcher Test ihn findet. Danach `git checkout src/`.

**Fragen**

1. Warum wird der Chaos-Generator mit `seed ^ 0x9E3779B97F4A7C15` gestartet und nicht mit `seed`?
2. Warum gibt `abandon` nach einem aufgegebenen nummerierten Schreibzugriff die Session auf?
3. Was zeigt der Test „die vergessene Stimme“ außer dem Fehler selbst?
4. Der Test „chaos with proposals“ schlägt `put`s in einer Session vor, die nie angemeldet wurde. Warum genügt das,
   und warum fragt er am Ende den Invariantenprüfer, wie viele Befehle committed wurden, statt ins Log zu sehen?

<details><summary>Antworten</summary>

1. Der Cluster leitet seine eigenen Generatoren schon aus `seed` ab. Mit demselben Startwert lieferte der
   Chaos-Generator dieselbe Zahlenfolge, und Fehlerlagen und Timeouts hingen voneinander ab.
2. Wurde der aufgegebene Zugriff nie ausgeführt, ließe die nächste Nummer eine Lücke, und die Zustandsmaschine
   lehnte jede weitere Anfrage als `malformed` ab. Mit einer neuen Session beginnt die Nummerierung bei 1.
3. Dass der Invariantenprüfer anschlägt. Ein Prüfer, der nie anschlägt, könnte auch nichts prüfen.
4. Der Test braucht nur Einträge im Log, die sich voneinander unterscheiden; was die Zustandsmaschine antwortet
   (`session_expired`), ist ihm gleich. Die Prüfung am Ende stellt sicher, dass wirklich Befehle committed wurden,
   nicht nur No-ops. Früher schlug er `get`s ohne Session vor und prüfte nur, dass er etwas vorgeschlagen hatte.
   Seit ReadIndex (Schritt 8.2) kamen diese `get`s nie ins Log, und der Test bestand mit No-ops allein (Handbuch,
   Kapitel 12). Ins Log zu sehen reicht seit den Snapshots nicht mehr: Die Befehle können schon kompaktiert sein.
   Der Invariantenprüfer hat jeden committeten Eintrag gesehen und zählt sie.

</details>

---

## Station 11: Persistenz

**Ziel:** Sehen, wie Term, Stimme und Log einen Absturz überstehen. *Handbuch, Kapitel 10.*

**Lesen**

- [`class file`](../include/hammurabi/storage/file.h#L18-L44): der einzige Besitzer eines Dateideskriptors.
- [`write_all`](../src/storage/file.cpp#L61-L72) und [`sync`](../src/storage/file.cpp#L99-L114)
  (`F_FULLFSYNC` auf macOS).
- [`encode_hard_state`](../src/storage/file_storage.cpp#L65-L73) und
  [`decode_hard_state`](../src/storage/file_storage.cpp#L75-L90).
- [`open_locked`](../src/storage/file_storage.cpp#L180-L187): ein Verzeichnis, ein Prozess.
- [`replace_file`](../src/storage/file_storage.cpp#L167-L178): atomar ersetzen, für `hard_state`, `snapshot` und
  jede neue Log-Datei.
- [`load`](../src/storage/file_storage.cpp#L245-L302), [`save_hard_state`](../src/storage/file_storage.cpp#L304-L306),
  [`append`](../src/storage/file_storage.cpp#L308-L319), [`truncate`](../src/storage/file_storage.cpp#L321-L329).
  Was `load` mit dem Snapshot und dem Kopf des Logs macht, kommt in Station 16.

**Test dazu:** [ein abgerissenes Ende](../tests/unit/file_storage_tests.cpp#L212-L257).

**Ausprobieren:** `xxd run/data/1/hard_state` und `xxd run/data/1/log | head` nach einem Cluster-Start, und mit
Anhang A des Handbuchs Byte für Byte lesen. Die ersten 17 Byte des Logs sind sein Kopf.

**Fragen**

1. Warum schneidet `load` die Datei am letzten guten Datensatz ab (`truncate` und `sync`), statt die kaputten
   Bytes nur zu überspringen?
2. Warum wirft `load` bei einer kaputten `hard_state`, statt mit Term 0 zu beginnen?

<details><summary>Antworten</summary>

1. `append` schreibt ans Dateiende. Blieben die kaputten Bytes stehen, landeten neue Datensätze dahinter, und
   beim nächsten Laden endete das Lesen wieder an der kaputten Stelle: Die neuen Einträge gingen verloren.
2. Mit Term 0 und ohne Stimme könnte der Knoten in einem Term, in dem er schon gestimmt hat, ein zweites Mal
   stimmen. Eine abgerissene `hard_state` ist durch das atomare Ersetzen unmöglich; ist sie kaputt, ist die
   Platte beschädigt.

</details>

---

## Station 12: Netz und Host

**Ziel:** Verstehen, wie Asio, Koroutinen und der sans-I/O-Kern zusammenkommen. *Handbuch, Kapitel 11.*

**Lesen**

- [`udp_transport::send`](../src/net/udp_transport.cpp#L47-L55) und
  [`receive`](../src/net/udp_transport.cpp#L57-L75).
- [`frame_stream::read`](../src/net/frame_stream.cpp#L25-L55) und [`write`](../src/net/frame_stream.cpp#L57-L65).
- [`class host`](../include/hammurabi/net/host.h#L42-L98), besonders die Reihenfolge der Member.
- [Konstruktor](../src/net/host.cpp#L132-L168), [`stop`](../src/net/host.cpp#L176-L189),
  [`spawn`](../src/net/host.cpp#L195-L203).
- Die Koroutinen: [`tick_loop`](../src/net/host.cpp#L205-L218), [`receive_loop`](../src/net/host.cpp#L220-L232),
  [`accept_loop`](../src/net/host.cpp#L234-L249), [`serve_client`](../src/net/host.cpp#L266-L302).
- [`async_submit`](../src/net/host.cpp#L251-L264) und [`flush`](../src/net/host.cpp#L339-L365).

**Fragen**

1. Warum wartet `accept_loop` nach einem Fehler 100 ms, statt sofort weiterzumachen oder den Server anzuhalten?
2. Warum baut `async_submit` eine eigene asynchrone Operation mit `asio::async_initiate`, statt einen Callback
   entgegenzunehmen?
3. Was passiert, wenn `submit` in `async_submit` wegen eines Plattenfehlers wirft?
4. Warum liefert `frame_stream::read` nach dem ersten Fehler sofort `closed`, ohne den Socket noch einmal zu lesen?
   Und warum fiel das Problem, das diese Regel löst, nur unter Linux auf?
5. Warum wählt `serve_client` seine Antwort mit einfachen `if` und nicht mit einem verschachtelten `?:`? Und warum
   fiel das nur mit GCC auf?

<details><summary>Antworten</summary>

1. Ein Fehler wie „zu viele offene Dateien“ ist meist vorübergehend und kein Grund, den Knoten anzuhalten. Ohne
   Pause liefe die Schleife ununterbrochen gegen denselben Fehler und verbrauchte die ganze CPU.
2. So funktioniert sie mit jedem Completion Token; `serve_client` wartet mit `co_await … use_awaitable` darauf
   wie auf jede Asio-Operation. Den Handler legt der Host typgelöscht als `asio::any_completion_handler` in
   `waiting_` ab, bis die Replica antwortet.
3. Die Exception verlässt `async_submit`, bevor ein Handler in `waiting_` liegt, also bleibt kein Handler zurück,
   der nie aufgerufen würde. Sie läuft durch die Koroutine bis `spawn`, das sie weiterwirft, und beendet den
   Server.
4. Nach `too_large` steht der Rest des Frames noch im Strom; ein weiteres Lesen hielte Nutzlast für einen Kopf.
   Nach dem Ende des Stroms käme ein zweites Lesen unter Linux nie zurück. Asio benutzt epoll dort
   flankengesteuert: Nach einem Lesen von 0 Bytes wartet es auf die nächste Meldung des Kernels, und hat die
   Gegenseite aufgelegt, kommt keine mehr. Unter macOS (kqueue) versucht Asio das Lesen sofort und bekommt wieder
   das Ende des Stroms. Ein Test, der nach einem abgeschnittenen Frame zweimal liest, hing deshalb nur in der CI
   unter Linux. `serve_client` und der Client lesen nach einem Fehler nie weiter; im Betrieb hing also nichts.
5. Im verschachtelten `?:` stand `co_await async_submit(…)` im letzten Zweig. GCC 14 führt dieses `co_await` aus,
   sobald die äußere Bedingung den inneren Ausdruck wählt, auch wenn der dann `invalid_change` wählt. So erreichte
   ein Mitglied mit Adressen, die der Host nicht lesen kann, doch die Replica und wurde committed, während der
   Client `invalid_change` hörte. Clang übersetzt den Ausdruck richtig, deshalb scheiterte der Integrationstest
   nur in den GCC-Jobs der CI (Pull Request #2). Einfache `if` behandeln beide Compiler gleich.

</details>

---

## Station 13: Der Client

**Ziel:** Leader-Suche, Wiederholungen und ehrliche Fehlermeldungen verstehen. *Handbuch, Kapitel 11.*

**Lesen**

- [`client::execute`](../src/net/client.cpp#L96-L124): erst anmelden, dann dieselbe Anfrage bis zur Antwort.
- [`client::send`](../src/net/client.cpp#L166-L210): Server der Reihe nach, Leader-Hinweis, Pause.
- [`client::try_server`](../src/net/client.cpp#L219-L248): ein Versuch.

**Test dazu:** [eine verlorene Antwort](../tests/integration/client_tests.cpp#L127-L142).

**Fragen**

1. Warum läuft jeder Versuch als eigene Koroutine mit `asio::cancel_after`, statt jeder Operation einzeln eine
   Frist zu geben?
2. `send` meldet im Feld `sent`, ob die Anfrage ganz hinausging. Wozu braucht `execute` diese Information?

<details><summary>Antworten</summary>

1. So deckt eine einzige Frist den ganzen Versuch ab: Verbindungsaufbau, Schreiben und Warten auf die Antwort.
   Läuft sie ab, bricht Asio genau die Operation ab, auf die der Versuch gerade wartet.
2. Um `unavailable` von `outcome_unknown` zu unterscheiden: Ging ein Schreibzugriff nie ganz hinaus, hat er
   sicher nicht gewirkt; ging er hinaus und kam keine Antwort, weiß niemand, ob er gewirkt hat.

</details>

---

## Station 14: Programme und Skripte

**Ziel:** Die Bedienung kennen und wissen, wo Optionen geprüft werden. *Handbuch, Kapitel 11.*

**Lesen**

- [`hammurabi-server`](../apps/server/main.cpp#L95-L139): Optionen, Signale, eine Exception beendet mit Code 1.
- [`hammurabi-cli`](../apps/cli/main.cpp#L148-L246) und [`report`](../apps/cli/main.cpp#L68-L93): Unterbefehle,
  Größenprüfung vor dem Senden, Exit-Codes.
- [`scripts/cluster.sh`](../scripts/cluster.sh#L132-L161) (`cmd_start`) und die übrigen Befehle darunter; welche
  Knoten zum Cluster gehören, liest [`node_ids`](../scripts/cluster.sh#L43-L50) aus `run/nodes`. `add` und
  `remove` kommen in Station 17 dran.
- [`scripts/smoke_test.sh`](../scripts/smoke_test.sh).

**Fragen**

1. Warum prüft die Kommandozeile die Größe von Schlüssel und Werten selbst, obwohl der Server sie auch prüft?
2. Warum unterscheiden die Exit-Codes 1 und 2?

<details><summary>Antworten</summary>

1. Sie kann sofort und ohne Netz antworten; dieselbe Funktion `payload_bytes` und dieselbe Grenze
   `max_payload_bytes` gelten auf beiden Seiten. Der Server prüft trotzdem, denn ihm kann jeder Client schreiben.
2. Code 1 heißt: ausgeführt, die Antwort ist nur „nein“ (nicht gefunden, `cas` passte nicht). Code 2 heißt:
   nicht ausgeführt, oder niemand weiß es. Ein Skript muss darauf verschieden reagieren.

</details>

---

## Station 15: Qualitätssicherung

**Ziel:** Fuzzing, Sanitizer und CI kennen. *Handbuch, Kapitel 12 und 14.*

**Lesen**

- [`check_round_trip`](../fuzz/decode_fuzzer.cpp#L24-L32) und
  [`LLVMFuzzerTestOneInput`](../fuzz/decode_fuzzer.cpp#L36-L53).
- [`make_corpus`](../fuzz/make_corpus.cpp): eine gültige Kodierung jeder Nachrichtenart und zwei Snapshots der
  Zustandsmaschine.
- [Die CI](../.github/workflows/ci.yml): die Matrix [`build`](../.github/workflows/ci.yml#L9),
  [`fuzz`](../.github/workflows/ci.yml#L97) und [`format`](../.github/workflows/ci.yml#L151).
- [`scripts/check.sh`](../scripts/check.sh): Format, Bauen, Testen in einem Befehl.

**Fragen**

1. Warum läuft der Fuzzer nicht als normaler `ctest`-Test?
2. Was würde ohne `-fsanitize=fuzzer-no-link` auf den Bibliotheken passieren?

<details><summary>Antworten</summary>

1. Er braucht LLVM-Clang mit libFuzzer (GCC hat ihn nicht, Apple-Clang liefert ihn nicht mit) und läuft eine
   feste Zeit, statt nach einem Durchlauf fertig zu sein. Deshalb hat er einen eigenen CMake-Schalter und einen
   eigenen CI-Job.
2. libFuzzer sähe nur die Zweige der kleinen Fuzzer-Datei, nicht die in den Decodern. Er wüsste nicht, welche
   Eingabe neuen Code erreicht, und könnte nicht gezielt tiefer vordringen.

</details>

---

## Station 16: Snapshots

**Ziel:** Verstehen, wie hammurabi das Log begrenzt: der Zustand als Bytes, ein Snapshot vor dem Log,
InstallSnapshot in Stücken für Follower, die zu weit zurückliegen, die Replica, die entscheidet, wann ein
Snapshot entsteht, und die beiden Dateien, die auch nach einem Absturz zusammenpassen. *Handbuch, Kapitel 13.*

**Lesen**

- [`state_machine::snapshot`](../src/kv/state_machine.cpp#L141-L159) mit dem Format im Kommentar darüber, und
  [`state_machine::restore`](../src/kv/state_machine.cpp#L161-L217): Was lehnt es ab, und warum?
- [`struct snapshot`](../include/hammurabi/raft/types.h#L57-L63) und der Vertrag von
  [`storage::save_snapshot`](../include/hammurabi/raft/node.h#L58-L61).
- [`term_at`](../src/raft/node.cpp#L769-L775) rechnet mit dem Versatz, [`compact`](../src/raft/node.cpp#L663-L679)
  ersetzt den Anfang des Logs.
- In [`handle(append_entries)`](../src/raft/node.cpp#L196-L242) die drei Stellen, an denen der Snapshot zählt:
  [Zeilen 202–203](../src/raft/node.cpp#L202-L203), [Zeilen 218–219](../src/raft/node.cpp#L218-L219) und
  [Zeile 232](../src/raft/node.cpp#L232).
- [Die beiden Nachrichten für Snapshots](../include/hammurabi/raft/messages.h#L46-L67).
- Der Leader: [`send_snapshot_piece`](../src/raft/node.cpp#L616-L633) und
  [`handle(install_snapshot_reply)`](../src/raft/node.cpp#L413-L442).
- Der Follower: [`handle(install_snapshot)`](../src/raft/node.cpp#L244-L292),
  [`has_entry`](../src/raft/node.cpp#L294-L296) und [`install`](../src/raft/node.cpp#L298-L312).
- Die Tests in [`raft_snapshot_tests.cpp`](../tests/unit/raft_snapshot_tests.cpp), zuletzt
  [`lagging_cluster`](../tests/unit/raft_snapshot_tests.cpp#L176-L278) und
  [der Test mit der verlustbehafteten Verbindung](../tests/unit/raft_snapshot_tests.cpp#L793-L836).
- Die Replica: [wann sie kompaktiert](../src/replica/replica.cpp#L229-L235) und
  [wie sie einen Snapshot einspielt](../src/replica/replica.cpp#L179-L194).
- Die Simulation: [`log_view`](../tests/sim/invariant_checker.h#L24-L35), wie der Invariantenprüfer ein
  kompaktiertes Log sieht; [`chaos_options`](../tests/sim/sim_tests.cpp#L83-L93), wie oft die Chaos-Läufe
  Snapshots nehmen; und die gezielten Tests [InstallSnapshot nach einem
  Absturz](../tests/sim/sim_tests.cpp#L938-L959) und [Neustart aller Knoten aus ihren
  Snapshots](../tests/sim/sim_tests.cpp#L961-L981).
- Die Platte: [`save_snapshot`](../src/storage/file_storage.cpp#L331-L336) und
  [`replace_log`](../src/storage/file_storage.cpp#L338-L358); in [`load`](../src/storage/file_storage.cpp#L245-L302)
  das Überspringen in [Zeile 282](../src/storage/file_storage.cpp#L282) und das Aufräumen in
  [Zeilen 295–300](../src/storage/file_storage.cpp#L295-L300); dazu
  [`read_log_header`](../src/storage/file_storage.cpp#L141-L162) und der Test für den
  [Absturz zwischen den beiden Schritten](../tests/unit/file_storage_tests.cpp#L342-L378).
- Der Server: [`log_changes`](../src/net/host.cpp#L367-L382) und der Abschnitt des Smoke-Tests, in dem
  [ein Follower über den Snapshot des Leaders aufholt](../scripts/smoke_test.sh#L105-L125).

**Achte auf:** die Reihenfolge der Speicheraufrufe in `compact` und in `install`; sie ist verschieden, und beide
Reihenfolgen haben ihren Grund. Darauf, dass `restore` in `output` vor `committed` steht und die Replica ihn
deshalb vor der Schleife über die Einträge einspielt. Und auf die Reihenfolge in `save_snapshot`: erst die
Snapshot-Datei, dann das Log, eine Ebene tiefer dieselbe Regel wie in `compact`.

**Ausprobieren**

```sh
./build/Debug/tests/unit/unit_tests "[install]"
./build/Debug/tests/unit/unit_tests "[storage][snapshot]"
./build/Debug/tests/sim/sim_tests "[snapshot]"
```

Und im echten Cluster, mit einem Snapshot alle 5 Einträge (vorher `scripts/cluster.sh wipe`, falls `run/` noch
Daten einer älteren Fassung enthält, ein Log ohne Kopf oder eine Snapshot-Datei der Version 1; die Server halten
dann an):

```sh
HAMMURABI_SNAPSHOT_EVERY=5 scripts/cluster.sh start 3
for i in 1 2 3 4 5; do ./build/Debug/apps/cli/hammurabi-cli put k$i v$i; done
grep -hE "compacted|installed" run/*.log
ls -l run/data/1 && xxd run/data/1/snapshot | head
```

**Fragen**

1. Warum darf `compact` nur Einträge bis `handed_out_` ersetzen und nicht bis `commit_index_`?
2. Ein Stück kommt an, dessen Versatz nicht zu dem passt, was der Follower hat. Was antwortet er, und was macht
   der Leader damit?
3. Warum zählt eine `install_snapshot_reply` für ReadIndex?
4. Warum ruft die Replica `compact` direkt nach der Schleife über die committeten Einträge und mit dem Index des
   letzten davon?
5. Der Server stürzt in `save_snapshot` ab, nachdem die Snapshot-Datei ersetzt ist, aber bevor das neue Log
   umbenannt ist. Was findet `load`, und was tut es?
6. Warum muss `load` das Log danach selbst ersetzen? Würde es nicht reichen, die Datensätze zu überspringen, die
   der Snapshot abdeckt?

<details><summary>Antworten</summary>

1. Die Bytes sind der Zustand der Zustandsmaschine, und die hat nur herausgegebene Einträge angewendet. Ein
   committeter, aber noch nicht herausgegebener Eintrag stünde weder im Snapshot noch, nach dem Kompaktieren, im
   Log; er ginge verloren.
2. Er hängt nichts an und antwortet mit dem Versatz, den er hat. Ist der für den Leader neu, schickt er sofort das
   Stück, das dort beginnt; eine Antwort mit demselben Versatz wie zuvor übergeht er, und der Heartbeat schickt das
   Stück noch einmal.
3. Jede Antwort im aktuellen Term beweist, dass der Follower diesen Leader anerkannte, als er sie schickte; die
   Runde darin sagt, wann. Ohne sie fehlte während einer Übertragung die Bestätigung dieses Followers, und
   Lesezugriffe warteten länger oder scheiterten.
4. Die Bytes müssen zu genau einem Index passen. Nach der Schleife hat die Zustandsmaschine alles bis zum letzten
   herausgegebenen Eintrag angewendet und nichts darüber hinaus; genau das ist dieser Index. An einer anderen
   Stelle gehörte der Zustand zu einem anderen Index, und Einträge gingen verloren oder wirkten doppelt.
5. Den neuen Snapshot und das alte Log, dessen Kopf einen kleineren ersten Index nennt. Die Einträge bis zum
   Snapshot stehen doppelt auf der Platte. `load` überspringt die Datensätze, die der Snapshot abdeckt, und
   ersetzt am Ende das Log durch eines, das direkt hinter dem Snapshot beginnt. Ohne den Kopf wüsste es nicht,
   dass das alte Log zu früh beginnt, und nummerierte seine Datensätze falsch.
6. Nach einer Installation kann das alte Log vor dem Snapshot enden, etwa mit den Einträgen 1 und 2 bei einem
   Snapshot bis 5. Das nächste `append` hinge Eintrag 6 hinter Datensatz 2, und beim nächsten Laden hieße er
   Index 3, den der Snapshot abdeckt: Er würde übersprungen und wäre verloren, obwohl der Knoten ihn bestätigt
   hat. Der Test für diesen Absturz findet genau das, wenn der Aufruf fehlt.

</details>

---

## Station 17: Mitglieder

**Ziel:** Verstehen, woher ein Server weiß, wer zum Cluster gehört, und wie der Leader das ändert: die
Konfiguration als Eintrag im Log, die erste als Snapshot bei Index 0, gezählt werden nur Voter, der Host liest die
Adressen aus der Konfiguration, und jede Änderung betrifft höchstens einen Voter. Zuletzt der Weg von außen:
Admin-Anfragen von `hammurabi-cli` bis zum Konfigurationseintrag. Und schließlich die Simulation: ein Admin, der
Mitglieder ändert, und ein Chaos-Test, der dabei einen Fehler im Kern fand, behoben durch Regel 8. *Handbuch,
Kapitel 14 und 12.*

**Lesen**

- [`member` und `configuration`](../include/hammurabi/raft/types.h#L16-L42) und die dritte Art von Eintrag,
  [`entry_kind::configuration`](../include/hammurabi/raft/types.h#L45).
- Kodierung: [`write(configuration)`](../src/raft/codec.cpp#L27-L35),
  [`read_configuration`](../src/raft/codec.cpp#L93-L114) mit ihren Prüfungen,
  [`read_log_entry`](../src/raft/codec.cpp#L119-L126), das einen Konfigurationseintrag mit ungültigen Daten
  ablehnt, und [`decode_snapshot_payload`](../src/raft/codec.cpp#L243-L252).
- Der Start: [`config::bootstrap`](../include/hammurabi/raft/node.h#L21-L31) und der
  [Konstruktor](../src/raft/node.cpp#L81-L105), der nur einen leeren Speicher bootstrappt.
- Die aktuelle Konfiguration: [`configuration_at`](../src/raft/node.cpp#L332-L342),
  [`truncate_log_from` und `append_to_log`](../src/raft/node.cpp#L314-L330), dann
  [`set_configuration` und `sync_peers`](../src/raft/node.cpp#L344-L366).
- Wer zählt: [`majority` und `is_voter`](../include/hammurabi/raft/node.h#L204-L206),
  [`maybe_advance_commit`](../src/raft/node.cpp#L444-L465), [`confirmed`](../src/raft/node.cpp#L491-L497),
  [`become_leader_if_won`](../src/raft/node.cpp#L738-L747) und in [`tick`](../src/raft/node.cpp#L107-L120) die
  Frage [`may_campaign`](../src/raft/node.cpp#L122-L130), wer eine Wahl beginnt: jeder Voter und, bis seine
  Entfernung committed ist, ein früherer Voter (Regel 8).
- Snapshots: [`slice_of_two`](../src/raft/node.cpp#L24-L39), [`set_snapshot`](../src/raft/node.cpp#L368-L372),
  in [`compact`](../src/raft/node.cpp#L663-L679) die Konfiguration am Index und in
  [`handle(install_snapshot)`](../src/raft/node.cpp#L244-L292) das Zerlegen der Nutzlast in
  [Zeilen 282–286](../src/raft/node.cpp#L282-L286).
- Der Host: [`raft_config`](../src/net/host.cpp#L79-L89), im [Konstruktor](../src/net/host.cpp#L132-L168) die
  Prüfung der eigenen Adressen in [Zeilen 152–163](../src/net/host.cpp#L152-L163),
  [`accept_from`](../src/net/host.cpp#L304-L318), [`follow_configuration`](../src/net/host.cpp#L328-L337) und
  der Anfang von [`flush`](../src/net/host.cpp#L339-L365). Dazu
  [`replica::to_response`](../src/replica/replica.cpp#L297-L305), das die Client-Adresse des Leaders aus der
  Konfiguration nimmt.
- Eine Änderung: [`change_refused` und `change_error`](../include/hammurabi/raft/node.h#L87-L95),
  [`propose_configuration`](../src/raft/node.cpp#L525-L543) mit [`one_voter_apart`](../src/raft/node.cpp#L41-L51)
  und [`change_blocked`](../src/raft/node.cpp#L545-L553) für die Regeln 2 und 3.
- Was der Leader selbst ändert: [`maybe_change_members`](../src/raft/node.cpp#L555-L576) tritt nach dem eigenen
  Entfernen zurück (Regel 5) oder befördert einen Learner (Regel 4). Es läuft zuletzt in
  [`handle(append_entries_reply)`](../src/raft/node.cpp#L402) und im fertigen Zweig von
  [`handle(install_snapshot_reply)`](../src/raft/node.cpp#L432).
- Regel 6: der Anfang von [`receive`](../src/raft/node.cpp#L132-L135) und
  [`hears_from_leader`](../src/raft/node.cpp#L578-L584).
- Von außen: die [Admin-Anfragen](../include/hammurabi/kv/protocol.h#L30-L55) im Client-Protokoll, Version 2.
  In der Replica [`submit` für Admin-Anfragen](../src/replica/replica.cpp#L123-L135),
  [`requested`](../src/replica/replica.cpp#L59-L79) für die verlangte Konfiguration,
  [`change_members`](../src/replica/replica.cpp#L146-L169) mit ReadIndex für „nichts zu ändern“,
  [`read_then_answer`](../src/replica/replica.cpp#L137-L144), [`answer`](../src/replica/replica.cpp#L279-L286) und
  [`to_response(change_error)`](../src/replica/replica.cpp#L315-L330). In `take_output` beantwortet
  [Zeile 208](../src/replica/replica.cpp#L208) einen committeten Konfigurationseintrag.
- Im Host: [`addresses_valid`](../src/net/host.cpp#L105-L116), bevor die Replica die Anfrage sieht, und
  [`accept_from` und `endpoint_of`](../src/net/host.cpp#L304-L326) mit der Tabelle der Fremden, die höchstens
  [64](../src/net/host.cpp#L49) Einträge hält.
- Im Client [`administer`](../src/net/client.cpp#L145-L164), in der Kommandozeile die Unterbefehle `add-node`,
  `remove-node` und `members` in [`main`](../apps/cli/main.cpp#L148-L246) mit
  [`report`](../apps/cli/main.cpp#L105-L117) für die Liste, in `cluster.sh`
  [`cmd_add` und `cmd_remove`](../scripts/cluster.sh#L189-L218).
- Die Tests in [`raft_membership_tests.cpp`](../tests/unit/raft_membership_tests.cpp), für die Änderungen ab
  [„a leader refuses a configuration change“](../tests/unit/raft_membership_tests.cpp#L459-L511). Der letzte,
  [der Fehler von 2015](../tests/unit/raft_membership_tests.cpp#L647-L731), stellt Nachrichten von Hand zu,
  Runde für Runde mit `deliver_round`. Die Admin-Anfragen prüfen die
  [Tests der Replica ab „an admin request at a follower“](../tests/unit/replica_tests.cpp#L798-L916) und mit
  echten Hosts [`membership_tests.cpp`](../tests/integration/membership_tests.cpp).
- Regel 8 in den Tests: [„a former voter campaigns until its removal is committed, a former learner
  never“](../tests/unit/raft_membership_tests.cpp#L311-L348) und das Beispiel aus Abbildung 4.6 der Dissertation,
  [„a leader that removed itself and lost its leadership wins again“](../tests/unit/raft_membership_tests.cpp#L350-L387).
- In der Simulation: der Admin mit [`tick`](../tests/sim/admin.cpp#L34-L53) und
  [`receive`](../tests/sim/admin.cpp#L55-L88); im Cluster [`start_node` bis `node_ids`](../tests/sim/cluster.cpp#L299-L340)
  und in `step` die Zeilen für den Admin, [`take_done`](../tests/sim/cluster.cpp#L106-L111) und
  [`tick`](../tests/sim/cluster.cpp#L123-L127). Im Invariantenprüfer
  [`check_configurations`](../tests/sim/invariant_checker.cpp#L85-L118) mit
  [`voters_changed`](../tests/sim/invariant_checker.cpp#L22-L30). Zuletzt der Chaos-Test
  [„members change under chaos“](../tests/sim/sim_tests.cpp#L1076-L1135) mit
  [`change_random_member`](../tests/sim/sim_tests.cpp#L238-L259),
  [`leader_voters`](../tests/sim/sim_tests.cpp#L232-L236) und [`configured`](../tests/sim/sim_tests.cpp#L225-L230).

**Achte auf:** wann der Kern die Konfiguration neu berechnet und wann nicht: beim Start, beim Anhängen eines
Konfigurationseintrags, wenn das Kürzen ihren Eintrag entfernt, beim Installieren. Darauf, dass `compact`
`configuration_index_` vorrückt, ohne die Konfiguration zu ändern. Und darauf, dass der Host ganze
Konfigurationen vergleicht, nicht ihre Indizes. Bei den Änderungen: dass `propose_configuration` erst prüft, ob
die Konfiguration gültig ist, und dann, ob gerade eine Änderung erlaubt ist; dass ein Leader, der sich entfernt
hat, bis zum Commit weiterführt, ohne sich mitzuzählen; und dass ein Leader RequestVote immer ignoriert. Bei den Admin-Anfragen: dass nur der Leader antwortet, dass
„nichts zu ändern“ über ReadIndex geht oder `change_in_progress` ergibt, und dass der Host Fremde von überall
annimmt, Mitglieder aber nur von ihrer Adresse. Bei Regel 8: dass ein früherer Voter nur bis zum Commit wirbt, dass
seine eigene Stimme dabei nicht zählt und dass ein früherer Learner nie wirbt. In der Simulation: dass der Prüfer
die Konfigurationen in jedem Log prüft, nicht nur im Log des Leaders, und dass der Chaos-Test nie den letzten
Voter entfernt, aber auch nicht wartet, bis ein neuer Knoten Voter ist.

**Ausprobieren**

```sh
./build/Debug/tests/unit/unit_tests "[membership]"
scripts/cluster.sh start 3
grep -h "members" run/*.log
```

Ein vierter Server ohne `--bootstrap` in einem leeren Verzeichnis wartet nur. Er meldet „no members yet“, legt
die Sperrdatei und eine leere Log-Datei an und beginnt keine Wahl (mit Strg-C beenden):

```sh
./build/Debug/apps/server/hammurabi-server --id 4 --data-dir run/data/4 --node 4=127.0.0.1:7004:8004
ls -l run/data/4
```

Jetzt nimm ihn auf, diesmal über `cluster.sh`, das ihn startet und `add-node` schickt. Bis du `members`
tippst, hat er längst aufgeholt und ist Voter; `run/4.log` zeigt beide Schritte, erst als Learner, dann als Voter:

```sh
scripts/cluster.sh add 4
cli=./build/Debug/apps/cli/hammurabi-cli
$cli --servers "$(scripts/cluster.sh servers)" members
scripts/cluster.sh remove 1
$cli --servers "$(scripts/cluster.sh servers)" members
grep -h "members" run/4.log
```

In der Simulation: erst die gezielten Tests und der Chaos-Test mit seinen 20 Seeds, dann ein einzelner Seed, in
dem der Leader von zwei Votern sich entfernt.

```sh
./build/Debug/tests/sim/sim_tests "[membership]"
HAMMURABI_SEED=14 ./build/Debug/tests/sim/sim_tests "cluster: members change under chaos\, and the history stays linearizable"
```

Schalte Regel 8 ab, in [`may_campaign`](../src/raft/node.cpp#L122-L130) nur noch `return is_voter();`, und
wiederhole den Seed: Der Lauf bleibt stehen, bis die Frist abläuft, und die Meldung zeigt zwei Knoten, von denen
einer Candidate bleibt. Danach `git checkout src/`.

**Fragen**

1. Warum berechnet `append_to_log` die Konfiguration nur neu, wenn ein neuer Eintrag eine Konfiguration ist, und
   `truncate_log_from` nur, wenn `configuration_index_ >= index`?
2. Warum vergleicht `follow_configuration` die ganze Konfiguration mit der zuletzt gesehenen und nicht nur
   `configuration_index()`?
3. Warum rückt `compact` `configuration_index_` auf mindestens `up_to` vor?
4. Die Stücke eines Snapshots kommen vollständig an, die CRC stimmt, aber die Konfiguration darin lässt sich nicht
   lesen. Warum antwortet der Follower wie auf eine falsche CRC?
5. Warum prüft `propose_configuration` die Gültigkeit vor `change_blocked` und nicht umgekehrt?
6. Warum endet die Schleife in `maybe_change_members` nach der ersten Beförderung, auch wenn ein zweiter Learner
   schon aufgeholt hat?
7. Die minimale Election Timeout ist 150 ms. Ein Follower hat seit 100 ms nichts vom Leader gehört und bekommt ein
   RequestVote mit höherem Term. Was tut er? Und was täte er nach 200 ms?
8. Warum antwortet die Replica auf `add_member` für ein Mitglied, das schon da ist, nicht einfach sofort „ok“?
9. Warum prüft der Host die Adressen in `add_member` und nicht die Replica?
10. Ein neuer Server bekommt sein erstes AppendEntries. Warum verwirft `accept_from` es nicht, obwohl der Absender
    in keiner Konfiguration steht, die der Server kennt?
11. Warum prüft der Invariantenprüfer die Konfigurationen in jedem Log und nicht nur im Log des Leaders?
12. Warum läuft ein entfernter Knoten in der Simulation bis zur nächsten Epoche weiter, statt sofort angehalten zu
    werden?
13. Warum fragt `may_campaign` nach `configuration_at(configuration_index_ - 1)` und nicht einfach, ob der Knoten in
    seiner neuesten Konfiguration fehlt?
14. Warum entfernt der Chaos-Test niemanden, solange der Leader weniger als zwei Voter zählt, wartet aber auch nicht,
    bis ein neuer Knoten Voter ist?

<details><summary>Antworten</summary>

1. Eine neue Konfiguration kann nur aus einem neuen Konfigurationseintrag kommen; hängt keiner an, bleibt die
   neueste dieselbe. Beim Kürzen ändert sie sich nur, wenn ihr eigener Eintrag wegfällt, also wenn er bei `index`
   oder dahinter stand. Beides erspart die Suche rückwärts durch das Log bei jedem Eintrag.
2. Der Index kann sich ändern, ohne dass sich die Konfiguration ändert: `compact` rückt ihn vor. Und die
   Konfiguration kann sich ändern, ohne dass sich der Index ändert: Ein Follower schneidet einen
   Konfigurationseintrag an Index 5 ab, und der neue Leader schickt an Index 5 eine andere Konfiguration. Nur der
   Vergleich der Konfigurationen erkennt beides richtig.
3. Stand ihr Eintrag unter den kompaktierten, gibt es ihn nicht mehr; die Konfiguration stammt jetzt aus dem
   Snapshot. Dann sagt `configuration_index_` dasselbe wie nach einem Neustart, wo `configuration_at` den Index
   des Snapshots liefert, und der Host meldet denselben Index.
4. Er kann sie nicht installieren: Ohne Konfiguration wüsste er nach dem Installieren nicht, wer zählt, denn sein
   Log ist danach leer. Eine Nutzlast, die sich nicht zerlegen lässt, ist für ihn so unbrauchbar wie eine
   beschädigte, und für diesen Fall hat das Protokoll schon eine Antwort: alles verwerfen und mit Versatz 0 neu
   beginnen. Einen eigenen Fehlerweg bräuchte sonst auch der Leader.
5. Eine ungültige Konfiguration bleibt ungültig, eine blockierte Änderung geht später vielleicht durch. Wer zuerst
   `change_pending` hörte, versuchte es wieder und wieder, nur um am Ende `invalid` zu hören. So erfährt er den
   endgültigen Grund sofort.
6. Eine zweite Beförderung wäre nach Regel 2 ohnehin verboten, solange die erste nicht committed ist;
   `propose_configuration` lehnte sie mit `change_pending` ab. Der zweite Learner kommt dran, sobald die erste
   Beförderung committed ist und er den Commit-Index wieder erreicht hat. Dazu kommt: Die Schleife läuft über
   `match_index`, und `propose_configuration` erreicht über `sync_peers` Code, der diese Map ändern kann. Bei
   einer Beförderung tut er das nicht, denn niemand kommt dazu oder geht; die Schleife verlässt sich trotzdem
   nicht darauf.
7. Nach 100 ms ignoriert er es ganz (Regel 6): kein neuer Term, keine Stimme, keine Antwort. Nach 200 ms nimmt er
   den Term an, vergisst den Leader und stimmt für den Candidate, wenn dessen Log mindestens so aktuell ist wie
   seines; so verläuft jede Wahl nach dem Ausfall eines Leaders.
8. Nur eine committete Konfiguration sagt sicher, wer Mitglied ist. Einen Eintrag, der noch nicht committed ist,
   kann ein neuer Leader abschneiden; dann antwortet die Replica `change_in_progress`, und der Client fragt
   wieder. Auch eine committete Konfiguration kann ein neuerer Leader schon geändert haben, ohne dass dieser
   Server davon weiß. Deshalb bestätigt erst eine ReadIndex-Runde, dass er noch Leader ist, wie bei
   `get_members`.
9. Die Replica liest Adressen nie, so wenig wie der Kern; beide sollen nicht wissen, was eine Adresse ist. Nur der
   Host kann sie mit `parse_endpoint` lesen und mit `to_string` in seiner eigenen Schreibweise vergleichen. Dass
   es genau diese Schreibweise sein muss, liegt am Vergleich als Text: in `requested` und beim Neustart des neuen
   Servers, der seine `--node`-Angabe mit der Konfiguration vergleicht.
10. Der neue Server hat noch gar keine Konfiguration; jeder Absender ist für ihn ein Fremder. Verwürfe der Host
    Fremde, hörte der neue Server den Leader nie und holte nie auf. `accept_from` merkt sich die Absenderadresse,
    und `endpoint_of` schickt die Antwort dorthin. Sobald der Server eine Konfiguration hat, in der der Leader
    steht, muss dieser von seiner Adresse aus der Konfiguration senden.
11. Eine Konfiguration gilt ab dem Anhängen, auf jedem Server, auch wenn ihr Eintrag nie committed wird. Ein
    Follower zählt nach ihr, sobald er Candidate wird. Zwei Konfigurationen, die sich in zwei Votern unterscheiden,
    in irgendeinem Log, genügen schon für zwei Mehrheiten ohne gemeinsamen Server. Und der Leader hat nicht jedes
    Log gesehen: Ein Follower kann Einträge eines früheren Leaders halten, die der heutige nie hatte.
12. Damit der Test sieht, was ein entfernter Server tut, der weiterläuft: Hat er seine Entfernung verpasst, wirbt
    er in immer höheren Terms um Stimmen, und Regel 6 muss den Leader schützen. So ist es auch in Wirklichkeit:
    `cluster.sh remove` hält den Server erst nach dem „ok“ an, und ein vergessener Prozess läuft vielleicht noch
    länger.
13. Fehlen allein reicht nicht: Auch ein entfernter Learner fehlt, und ein Server, der nie Mitglied war. Ihre
    Stimmen zählten nie, also hängt keine Mehrheit von ihnen ab; ihre Wahlen störten nur. Gebraucht werden kann
    nur, wer in der Konfiguration davor Voter war, denn mit der zählen die Server vielleicht noch, die den neuen
    Eintrag nicht haben. Weil der neueste Konfigurationseintrag noch nicht committed ist, liegt er hinter dem
    Snapshot, und die Konfiguration davor steht im Log oder im Snapshot; `configuration_at` findet sie in beiden
    Fällen.
14. Den letzten Voter zu entfernen lehnt der Leader ab, und der Admin hielte die Ablehnung für einen Fehler im Test;
    das ist die einzige Änderung, die der Test nie verlangen darf. Auf Beförderungen zu warten hieße dagegen, die
    schwierigen Zustände zu meiden: Änderungen, die sich mit Beförderungen überschneiden (Regel 2), und
    Zweier-Cluster, in denen ohne Regel 8 alles stehen bleibt. Eine Fassung des Tests, die wartete, fand beide
    Fehler nicht mehr.

</details>

---

## Station 18: Einmal durch alles

**Ziel:** Einen Schreibzugriff von der Kommandozeile bis zur Platte und zurück verfolgen. Danach kannst du das
System erklären.

Der Weg von `hammurabi-cli put city Ur` bei drei Servern, Knoten 1 als Leader:

1. [CLI `main`](../apps/cli/main.cpp#L148-L246) baut die Operation und ruft
   [`client::execute`](../src/net/client.cpp#L96-L124).
2. `execute` meldet eine Session an und schickt dann die Anfrage mit Nummer 1 über
   [`send`](../src/net/client.cpp#L166-L210) und [`try_server`](../src/net/client.cpp#L219-L248).
3. Auf Knoten 1 liest [`serve_client`](../src/net/host.cpp#L266-L302) den Frame, dekodiert die Anfrage und wartet
   in [`async_submit`](../src/net/host.cpp#L251-L264).
4. [`replica::submit`](../src/replica/replica.cpp#L95-L121) kodiert den Befehl und ruft
   [`node::propose`](../src/raft/node.cpp#L511-L523).
5. `propose` hängt den Eintrag über [`append_to_log`](../src/raft/node.cpp#L323-L330) an; das landet in
   [`file_storage::append`](../src/storage/file_storage.cpp#L308-L319) mit einem `fsync`.
6. [`send_append_entries`](../src/raft/node.cpp#L586-L614) erzeugt die Nachrichten; nach
   [`flush`](../src/net/host.cpp#L339-L365) schickt [`udp_transport::send`](../src/net/udp_transport.cpp#L47-L55)
   sie ab.
7. Auf Knoten 2 nimmt [`receive_loop`](../src/net/host.cpp#L220-L232) das Datagramm an;
   [`handle(append_entries)`](../src/raft/node.cpp#L196-L242) speichert den Eintrag und antwortet.
8. Zurück auf Knoten 1: [`handle(append_entries_reply)`](../src/raft/node.cpp#L380-L411) erhöht `match_index`,
   [`maybe_advance_commit`](../src/raft/node.cpp#L444-L465) erkennt die Mehrheit.
9. [`replica::take_output`](../src/replica/replica.cpp#L171-L269) wendet den Eintrag mit
   [`state_machine::apply`](../src/kv/state_machine.cpp#L90-L135) an und findet den wartenden Client in `pending_`.
10. [`flush`](../src/net/host.cpp#L339-L365) postet den Handler, `serve_client` schreibt die Antwort, und
    [`report`](../apps/cli/main.cpp#L68-L93) druckt „ok“.

**Zum Schluss:** Erkläre jemandem in fünf Minuten, ohne Notizen,

- warum ein Schreibzugriff erst nach dem Commit „ok“ bekommt und was „committed“ genau heißt,
- wie die Wahlregel dafür sorgt, dass committete Einträge nie verloren gehen,
- warum eine Wiederholung nach einem Timeout nicht doppelt wirkt,
- warum ein `get` nicht einfach aus dem Zustand des Leaders antworten darf,
- und warum du dem Code das alles glauben kannst: die Simulation, die Invarianten, der Linearisierbarkeitsprüfer.

Wenn das gelingt, hat die Tour ihr Ziel erreicht.

---

*Die Links in diesem Dokument prüft `python3 -I scripts/check_tour_links.py`: Jede Datei muss existieren und jeder
Zeilenbereich in ihr liegen.*
