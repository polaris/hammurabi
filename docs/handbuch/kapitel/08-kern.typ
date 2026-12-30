#import "../vorlage.typ": *

= Der Raft-Kern im Code <kap-kern>

Die Kapitel 3 bis 5 haben die Funktionen des Kerns dort gezeigt, wo sie im Verfahren gebraucht werden. Dieses Kapitel betrachtet den Kern als Stück Code: welche Dateien es gibt, welchen Zustand ein Knoten hält, nach welchem Muster jedes Ereignis abläuft, welche Invarianten der Code selbst prüft und wie Tests ihn antreiben.

== Die Dateien

#figure(
  table(
    columns: (2.2fr, 3fr, 0.6fr),
    table.header[Datei][Inhalt][Zeilen],
    [`include/hammurabi/raft/types.h`], [`node_id`, `term_t`, `log_index`, `log_entry`], [25],
    [`include/hammurabi/raft/messages.h`], [die vier Nachrichten, `message` als `std::variant`, `envelope`], [58],
    [`include/hammurabi/raft/node.h`], [`config`, `hard_state`, `storage`, `memory_storage`, `output`, `node`], [177],
    [`src/raft/node.cpp`], [die ganze Logik von Raft], [430],
    [`include/hammurabi/raft/codec.h`, `src/raft/codec.cpp`], [Nachrichten und Log-Einträge als Bytes (@kap-replica)], [221],
    [`include/hammurabi/raft/format.h`], [`std::formatter` für Logs und Testausgaben], [71],
  ),
  caption: [Die Bibliothek `hammurabi_raft`. Das Verfahren selbst steckt in gut 400 Zeilen.],
) <tab-raft-dateien>

== Die Nachrichten

Jede Nachricht ist eine einfache Struktur mit dem Term vorneweg. Ein `envelope` sagt, von wem an wen:

#auszug("include/hammurabi/raft/messages.h", "struct request_vote {", bis: "static_assert(std::equality_comparable<envelope>);")

Drei Gewohnheiten ziehen sich durch den ganzen Code:

- *Designated Initializers.* Nachrichten werden mit Feldnamen gebaut: `request_vote{.term = 3, .last_log_index = 7, .last_log_term = 2}`. Bei drei `std::uint64_t` hintereinander zeigt der Aufruf so, welche Zahl welche ist. Einen eigenen Typ für Term und Index gibt es bewusst nicht; die Feldnamen verhindern die meisten Verwechslungen ohne zusätzliche Templates.
- *Vorgegebene Werte für jedes Feld.* Jedes Feld hat einen Startwert, `std::vector`- und `std::optional`-Felder bekommen `{}`. Sonst warnt GCC mit `-Wmissing-field-initializers`, wenn ein Aufruf ein Feld weglässt.
- *`operator== = default`.* Tests vergleichen ganze Nachrichten und Einträge mit `==`, ohne Feld für Feld zu prüfen.

== Der Zustand eines Knotens

#auszug("include/hammurabi/raft/node.h", "config cfg_;", zeilen: 12)

#figure(
  table(
    columns: (1.3fr, 0.9fr, 3fr),
    table.header[Feld][Art][Bedeutung],
    [`hard_`], [persistent], [aktueller Term und Stimme; geschrieben über `save_hard_state`],
    [`log_`], [persistent], [das Log; Eintrag _i_ an `log_[i - 1]`; geschrieben über `append` und `truncate`],
    [`commit_index_`], [flüchtig], [höchster bekannter committeter Index; wächst nur],
    [`handed_out_`], [flüchtig], [bis wohin `take_output` Einträge herausgegeben hat; im Papier `lastApplied`],
    [`role_`], [flüchtig], [Follower, Candidate oder Leader, jeweils mit eigenen Daten (@kap-wahl)],
    [`election_elapsed_`, `election_timeout_`], [flüchtig], [Ticks seit dem letzten Lebenszeichen und die gezogene Timeout],
    [`heartbeat_elapsed_`], [flüchtig], [Ticks seit dem letzten Heartbeat des Leaders],
    [`rng_`], [flüchtig], [`std::mt19937_64`, Seed aus der Konfiguration],
    [`out_`], [flüchtig], [gesammelte Ausgabe bis zum nächsten `take_output`],
  ),
  caption: [Was ein Knoten im Speicher hält. Persistent ist nur, was Raft verlangt (@kap-sicherheit); alles andere baut ein Neustart neu auf.],
) <tab-knoten-zustand>

Der Konstruktor lädt den persistenten Zustand und zieht die erste Election Timeout. Jeder Knoten beginnt als Follower, ohne bekannten Leader:

#auszug("src/raft/node.cpp", "node::node(config cfg, storage* store)")

== Ein Ereignis läuft immer gleich ab

Jede öffentliche Eingabe läuft vollständig durch, ohne zu warten: Sie liest und ändert den Zustand, schreibt Nötiges über `storage_` auf die Platte und sammelt Nachrichten in `out_`. Hinaus geht nichts, bis der Aufrufer `take_output()` ruft. @tab-funktionen ordnet den Funktionen in `node.cpp` ihre Aufgabe zu.

#figure(
  table(
    columns: (2.2fr, 0.8fr, 3fr, 0.8fr),
    table.header[Funktion][Zeile][Aufgabe][Kapitel],
    [`tick`], [49], [Heartbeat fällig? Election Timeout abgelaufen?], [3],
    [`receive`], [60], [Term vergleichen, dann `reject_stale` oder `handle`], [3],
    [`reject_stale` (4×)], [75], [Nachricht aus altem Term: „nein“ oder verwerfen], [3],
    [`handle(request_vote)`], [93], [Stimme vergeben oder nicht], [3],
    [`handle(request_vote_reply)`], [108], [Stimme zählen], [3],
    [`handle(append_entries)`], [115], [Konsistenzprüfung, anhängen, Commit übernehmen], [4],
    [`truncate_log_from`, `append_to_log`], [158–167], [Log ändern: erst über `storage_` auf die Platte, dann im Speicher], [4],
    [`advance_commit_index`], [169], [Commit-Index übernehmen; er sinkt nie], [4],
    [`handle(append_entries_reply)`], [175], [`match_index`, `next_index`, Runden], [4, 6],
    [`maybe_advance_commit`], [207], [Commit-Regel mit sortierten `match_index`], [4],
    [`request_read`, `start_reads`, `confirmed`, `fail_reads`], [223–263], [ReadIndex], [6],
    [`propose`], [265], [Befehl anhängen und verteilen], [4],
    [`send_append_entries`, `broadcast_append_entries`], [279–312], [Stapel bauen und senden], [4],
    [`take_output`], [314], [Ausgabe herausgeben], [8],
    [`adopt_term`, `become_follower`, `become_candidate`, `become_leader_if_won`, `become_leader`], [362–414], [Rollenwechsel], [3, 8],
    [`reset_election_timer`], [416], [neue zufällige Timeout], [3],
    [`send`], [422], [Nachricht in `out_` legen], [8],
    [`term_at`], [426], [Term an einem Index, 0 für Index 0], [4],
  ),
  caption: [Die Funktionen in `src/raft/node.cpp`, ohne die einfachen Abfragen (Zeilen 334–360) und `memory_storage` (Zeilen 20–36).],
) <tab-funktionen>

Die Überladungen von `handle` und `reject_stale` gehören zum Muster von `receive` (@kap-wahl): `std::visit` packt die Nachricht aus, und der Compiler wählt die passende Überladung. Kommt eine fünfte Nachrichtenart hinzu, übersetzt der Code erst, wenn es für sie ein `handle` und ein `reject_stale` gibt.

== Rollenwechsel

Ein Rollenwechsel ist eine Zuweisung an `role_`. Der alte Zustand wird zerstört, der neue gebaut. `become_follower` ist der häufigste Wechsel; er tritt bei jedem höheren Term ein und bei jedem AppendEntries im eigenen Term:

#auszug("src/raft/node.cpp", "void node::become_follower(std::optional<node_id> leader) {")

Die Reihenfolge ist Absicht: `fail_reads()` braucht den Leader-Zustand noch, also läuft es vor der Zuweisung. In hammurabi endet eine Amtszeit nur auf diesem Weg, denn ein Leader tritt nur bei einem höheren Term zurück. Deshalb ist `become_follower` die eine Stelle, an der wartende Lesezugriffe scheitern müssen.

#figure(
  table(
    columns: (1.3fr, 1.3fr, 2.6fr),
    table.header[von][nach][ausgelöst durch],
    [Follower, Candidate], [Candidate], [`tick`: Election Timeout abgelaufen → `become_candidate`],
    [Candidate], [Leader], [`handle(request_vote_reply)` oder `become_candidate` → `become_leader_if_won` → `become_leader`],
    [Candidate], [Follower], [AppendEntries im eigenen Term → `become_follower(from)`],
    [jede Rolle], [Follower], [höherer Term in irgendeiner Nachricht → `adopt_term` → `become_follower(nullopt)`],
  ),
  caption: [Alle Rollenwechsel und wo sie im Code stehen. Ein Leader kann nur durch einen höheren Term Follower werden.],
) <tab-wechsel>

== Die Ausgabe

`take_output` gibt in einem Rutsch heraus, was sich seit dem letzten Aufruf angesammelt hat:

#auszug("src/raft/node.cpp", "output node::take_output() {")

- *Zeile 315* prüft die Ordnung der drei Zähler: Herausgegeben wird nur Committetes, und committed ist nur, was im Log steht.
- *Zeilen 316–320* geben die neu committeten Einträge mit ihrem Index heraus. `std::views::zip` läuft dabei im Gleichschritt über `iota(handed_out_ + 1)` und den Ausschnitt des Logs.
- *Zeilen 322–330* geben bestätigte Lesezugriffe frei, deren Read-Index erreicht ist (@kap-clients-readindex).
- *Zeile 331* gibt `out_` zurück und hinterlässt einen leeren Puffer. `std::exchange` erledigt beides in einem Ausdruck.

== Invarianten im Code

Der Kern prüft seine wichtigsten Annahmen mit `assert`. Alle Tests laufen im Debug-Build, also schlägt jede Verletzung in einem Test sofort an.

#figure(
  table(
    columns: (1.6fr, 2.3fr, 2.1fr),
    table.header[Stelle][Prüfung][Was sie bedeutet],
    [Konstruktor], [`election_timeout_ticks > 0`, `storage_ != nullptr`], [Konfiguration und Speicher sind brauchbar],
    [`handle(append_entries)`], [der Knoten ist kein Leader], [Election Safety: kein zweiter Leader im selben Term; zugleich Leader Append-Only],
    [`truncate_log_from`], [`index >= 1`], [Index 0 ist kein Eintrag],
    [`send_append_entries`], [`next_index <= last_log_index() + 1`], [der Leader schickt nichts hinter seinem Log-Ende],
    [`take_output`], [`handed_out_ <= commit_index_ <= last_log_index()`], [die drei Zähler sind geordnet],
    [`adopt_term`], [`term > hard_.term`], [Terms wachsen nur],
  ),
  caption: [Die `assert`s in `node.cpp`. Sie prüfen Programmierfehler, keine Eingaben. Der Codec prüft nur die Form einer Nachricht; dass ihr Inhalt stimmt, setzt Raft voraus, denn kein Server lügt (@tab-fehlermodell).],
) <tab-asserts>

== Wie Tests den Kern antreiben

Für Tests gibt es eine Speicherschnittstelle im Arbeitsspeicher. Sie ist so einfach, dass sie offensichtlich richtig ist:

#auszug("src/raft/node.cpp", "memory_storage::memory_storage(persistent_state initial)", zeilen: 17)

In der Simulation lebt eine `memory_storage` länger als ihr Knoten. Ein „Absturz“ zerstört den Knoten mit allem Flüchtigen; der „Neustart“ baut einen neuen Knoten auf derselben `memory_storage`. Das bildet eine perfekte Platte nach und erlaubt Tausende Neustarts pro Sekunde (@kap-tests).

Ein Unit-Test baut die Lage, die er braucht, direkt auf: ein vorbereitetes Log, Nachrichten von Hand. Der Test für das Szenario aus @abb-figur8 spielt Situation (c) nach. S1 hat das Log mit den Terms 1 und 2 und gewinnt Term 4; dann kommen von Hand gebaute Antworten an:

#auszug("tests/unit/raft_node_tests.cpp", "// Figure 8: prepare the logs of situation 3")

Erst als S3 bestätigt, dass auch er den No-op an Index 3 hat, liegt ein Eintrag aus Term 4 auf drei von fünf Servern, und mit ihm werden alle drei Einträge committed. Davor lag der Eintrag aus Term 2 schon auf S1, S2 und S3, und der Commit-Index blieb trotzdem 0. Genau das verlangt die Commit-Regel.

== C++ im Kern

#figure(
  table(
    columns: (1.6fr, 1.8fr, 2.6fr),
    table.header[Mittel][Wo][Wozu],
    [`std::variant`, `std::visit`], [`role_`, `message`], [Rollen und Nachrichten als geschlossene Menge von Werten; der Compiler prüft, dass jeder Fall behandelt ist],
    [`std::expected`], [`propose`, `request_read`], [Fehler als Wert in der Signatur: `not_leader`, `command_too_large`],
    [`std::optional`], [`voted_for`, `leader_hint`], [ein Wert, der fehlen darf, ohne Sonderwerte wie 0],
    [`std::span`], [`log()`, `storage::append`], [Sicht auf zusammenhängende Einträge, ohne zu kopieren],
    [Ranges: `views::values`, `ranges::to`, `ranges::sort`, `ranges::count_if`], [`maybe_advance_commit`, `confirmed`], [die Commit-Regel in vier Zeilen],
    [`views::zip`, `views::iota`], [`take_output`], [Index und Eintrag im Gleichschritt, ohne Zähler],
    [`std::exchange`], [`take_output`, `maybe_advance_commit`], [herausgeben und zurücksetzen in einem Ausdruck],
    [`[[nodiscard]]`], [`propose`, `take_output`, `request_read`], [ein ignoriertes Ergebnis ist ein Fehler],
  ),
  caption: [C++-Mittel im Raft-Kern. Eine Übersicht über das ganze Projekt steht in @kap-entscheidungen.],
) <tab-cpp-kern>

#fragen(
  [Welche Felder eines `node` sind persistent, welche flüchtig? Warum darf `handed_out_` flüchtig sein?],
  [Warum ruft `become_follower` zuerst `fail_reads()` und weist erst danach `role_` zu?],
  [Was prüft das `assert` in `take_output`, und warum kann es nie fehlschlagen, solange der Rest des Codes stimmt?],
  [Im Test „figure 8, situation 3“: Warum ist der Commit-Index nach der ersten Antwort mit `match_index` 3 noch 0?],
  [Warum genügt `memory_storage` als Modell einer Platte, obwohl sie nie `fsync` ruft?],
  [Wie würdest du testen, dass ein Follower ein doppelt zugestelltes AppendEntries richtig behandelt?],
)
