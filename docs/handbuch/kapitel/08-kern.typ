#import "../vorlage.typ": *
#let node-cpp = "src/raft/node.cpp"

= Der Raft-Kern im Code <kap-kern>

Die Kapitel 3 bis 5 haben die Funktionen des Kerns dort gezeigt, wo sie im Verfahren gebraucht werden. Dieses Kapitel betrachtet den Kern als Stück Code: welche Dateien es gibt, welchen Zustand ein Knoten hält, nach welchem Muster jedes Ereignis abläuft, welche Invarianten der Code selbst prüft und wie Tests ihn antreiben.

== Die Dateien

#figure(
  table(
    columns: (2.2fr, 3fr, 0.6fr),
    table.header[Datei][Inhalt][Zeilen],
    [`include/hammurabi/raft/types.h`], [`node_id`, `term_t`, `log_index`, `member`, `configuration`, `log_entry`, `snapshot`], [#umfang("include/hammurabi/raft/types.h")],
    [`include/hammurabi/raft/messages.h`], [die sechs Nachrichten, `message` als `std::variant`, `envelope`], [#umfang("include/hammurabi/raft/messages.h")],
    [`include/hammurabi/raft/node.h`], [`config`, `hard_state`, `storage`, `memory_storage`, die Fehler von `propose` und `propose_configuration`, `output`, `node`], [#umfang("include/hammurabi/raft/node.h")],
    [`src/raft/node.cpp`], [die ganze Logik von Raft], [#umfang(node-cpp)],
    [`include/hammurabi/raft/codec.h`, `src/raft/codec.cpp`], [Nachrichten und Log-Einträge als Bytes (@kap-replica)], [#(umfang("include/hammurabi/raft/codec.h") + umfang("src/raft/codec.cpp"))],
    [`include/hammurabi/raft/format.h`], [`std::formatter` für Logs und Testausgaben], [#umfang("include/hammurabi/raft/format.h")],
  ),
  caption: [Die Bibliothek `hammurabi_raft`. Das ganze Verfahren, mit Snapshots und Mitgliedern, steckt in einer Datei.],
) <tab-raft-dateien>

== Die Nachrichten

Jede Nachricht ist eine einfache Struktur mit dem Term vorneweg. Ein `envelope` sagt, von wem an wen:

#auszug("include/hammurabi/raft/messages.h", "struct request_vote {", bis: "static_assert(std::equality_comparable<envelope>);")

Drei Gewohnheiten ziehen sich durch den ganzen Code:

- *Designated Initializers.* Nachrichten werden mit Feldnamen gebaut: `request_vote{.term = 3, .last_log_index = 7, .last_log_term = 2}`. Bei drei `std::uint64_t` hintereinander zeigt der Aufruf so, welche Zahl welche ist. Einen eigenen Typ für Term und Index gibt es bewusst nicht; die Feldnamen verhindern die meisten Verwechslungen ohne zusätzliche Templates.
- *Vorgegebene Werte für jedes Feld.* Jedes Feld hat einen Startwert, `std::vector`- und `std::optional`-Felder bekommen `{}`. Sonst warnt GCC mit `-Wmissing-field-initializers`, wenn ein Aufruf ein Feld weglässt.
- *`operator== = default`.* Tests vergleichen ganze Nachrichten und Einträge mit `==`, ohne Feld für Feld zu prüfen.

== Der Zustand eines Knotens

#auszug("include/hammurabi/raft/node.h", "config cfg_;", bis: "output out_;")

#figure(
  table(
    columns: (1.3fr, 0.9fr, 3fr),
    table.header[Feld][Art][Bedeutung],
    [`hard_`], [persistent], [aktueller Term und Stimme; geschrieben über `save_hard_state`],
    [`snapshot_`], [persistent], [der Snapshot: Index, Term, Konfiguration und Bytes; geschrieben über `save_snapshot` (@kap-snapshots)],
    [`snapshot_config_`], [flüchtig], [die Konfiguration des Snapshots, kodiert; InstallSnapshot schickt sie vor dem Zustand (@kap-mitglieder-snapshots)],
    [`snapshot_crc_`], [flüchtig], [CRC-32 dieser Nutzlast, Konfiguration und Zustand; geht mit jedem Stück hinaus (@kap-snapshots-senden)],
    [`log_`], [persistent], [die Einträge nach dem Snapshot; Eintrag _i_ an `log_[i - s - 1]`, _s_ der Index des Snapshots; geschrieben über `append` und `truncate`],
    [`configuration_`, `configuration_index_`], [flüchtig], [die aktuelle Konfiguration und der Index, aus dem sie stammt; abgeleitet aus Log und Snapshot (@kap-mitglieder-kern)],
    [`commit_index_`], [flüchtig], [höchster bekannter committeter Index; wächst nur],
    [`handed_out_`], [flüchtig], [bis wohin `take_output` Einträge herausgegeben hat; im Papier `lastApplied`],
    [`incoming_`], [flüchtig], [die bisher gesammelten Stücke eines Snapshots vom Leader; übersteht einen Wechsel des Terms],
    [`role_`], [flüchtig], [Follower, Candidate oder Leader, jeweils mit eigenen Daten (@kap-wahl)],
    [`election_elapsed_`, `election_timeout_`], [flüchtig], [Ticks seit dem letzten Lebenszeichen und die gezogene Timeout],
    [`heartbeat_elapsed_`], [flüchtig], [Ticks seit dem letzten Heartbeat des Leaders],
    [`rng_`], [flüchtig], [`std::mt19937_64`, Seed aus den Einstellungen (`cfg_`)],
    [`out_`], [flüchtig], [gesammelte Ausgabe bis zum nächsten `take_output`],
  ),
  caption: [Was ein Knoten im Speicher hält. Persistent ist nur, was Raft verlangt (@kap-sicherheit); alles andere baut ein Neustart neu auf.],
) <tab-knoten-zustand>

Der Konstruktor lädt den persistenten Zustand und zieht die erste Election Timeout. Ist der Speicher völlig leer und hat der Knoten eine Bootstrap-Konfiguration, schreibt er sie zuerst als Snapshot bei Index 0 (@kap-mitglieder-start); dann sucht er seine aktuelle Konfiguration. Jeder Knoten beginnt als Follower, ohne bekannten Leader. Gibt es einen Snapshot, beginnen `commit_index_` und `handed_out_` bei seinem Index, und der Snapshot wartet in `out_` auf das erste `take_output` (@kap-snapshots-kern):

#auszug("src/raft/node.cpp", "node::node(config cfg, storage* store)")

== Ein Ereignis läuft immer gleich ab

Jede öffentliche Eingabe läuft vollständig durch, ohne zu warten: Sie liest und ändert den Zustand, schreibt Nötiges über `storage_` auf die Platte und sammelt Nachrichten in `out_`. Hinaus geht nichts, bis der Aufrufer `take_output()` ruft. @tab-funktionen ordnet den Funktionen in `node.cpp` ihre Aufgabe zu.

#figure(
  table(
    columns: (2.2fr, 0.8fr, 3fr, 0.8fr),
    table.header[Funktion][Zeile][Aufgabe][Kapitel],
    [`tick`], [#zeile(node-cpp, "void node::tick() {")], [Heartbeat fällig? Election Timeout abgelaufen?], [#knr(<kap-wahl>)],
    [`receive`], [#zeile(node-cpp, "void node::receive(const envelope& env) {")], [Term vergleichen, dann `reject_stale` oder `handle`], [#knr(<kap-wahl>)],
    [`reject_stale` (6×)], [#zeile(node-cpp, "void node::reject_stale(")], [Nachricht aus altem Term: „nein“ oder verwerfen], [#knr(<kap-wahl>)],
    [`handle(request_vote)`], [#zeile(node-cpp, "void node::handle(node_id from, const request_vote& m) {")], [Stimme vergeben oder nicht], [#knr(<kap-wahl>)],
    [`handle(request_vote_reply)`], [#zeile(node-cpp, "void node::handle(node_id from, const request_vote_reply& m) {")], [Stimme zählen], [#knr(<kap-wahl>)],
    [`handle(append_entries)`], [#zeile(node-cpp, "void node::handle(node_id from, const append_entries& m) {")], [Konsistenzprüfung, anhängen, Commit übernehmen], [#knr(<kap-log>)],
    [`handle(install_snapshot)`, `has_entry`, `install`], [#zeile(node-cpp, "void node::handle(node_id from, const install_snapshot& m) {")–#ende(node-cpp, "void node::install(snapshot s) {")], [Stücke sammeln und prüfen, Snapshot installieren], [#knr(<kap-snapshots>)],
    [`truncate_log_from`, `append_to_log`], [#zeile(node-cpp, "void node::truncate_log_from(")–#ende(node-cpp, "void node::append_to_log(")], [Log ändern: erst über `storage_` auf die Platte, dann im Speicher; die Konfiguration nachführen], [#knr(<kap-log>), #knr(<kap-mitglieder>)],
    [`configuration_at`, `set_configuration`, `sync_peers`, `set_snapshot`], [#zeile(node-cpp, "node::configuration_at(log_index index) const {")–#ende(node-cpp, "void node::set_snapshot(snapshot s) {")], [Konfiguration suchen und setzen, Tabellen des Leaders anpassen, Snapshot mit kodierter Konfiguration und CRC], [#knr(<kap-mitglieder>)],
    [`advance_commit_index`], [#zeile(node-cpp, "void node::advance_commit_index(")], [Commit-Index übernehmen; er sinkt nie], [#knr(<kap-log>)],
    [`handle(append_entries_reply)`], [#zeile(node-cpp, "void node::handle(node_id from, const append_entries_reply& m) {")], [`match_index`, `next_index`, Runden], [#knr(<kap-log>), #knr(<kap-clients>)],
    [`handle(install_snapshot_reply)`], [#zeile(node-cpp, "void node::handle(node_id from, const install_snapshot_reply& m) {")], [Versatz merken, nächstes Stück oder die Einträge danach], [#knr(<kap-snapshots>)],
    [`maybe_advance_commit`], [#zeile(node-cpp, "void node::maybe_advance_commit() {")], [Commit-Regel mit sortierten `match_index`], [#knr(<kap-log>)],
    [`request_read`, `start_reads`, `confirmed`, `fail_reads`], [#zeile(node-cpp, "node::request_read(read_id id) {")–#ende(node-cpp, "void node::fail_reads() {")], [ReadIndex], [#knr(<kap-clients>)],
    [`propose`], [#zeile(node-cpp, "node::propose(std::vector<std::byte> command) {")], [Befehl anhängen und verteilen], [#knr(<kap-log>)],
    [`propose_configuration`, `change_blocked`, `maybe_change_members`, `hears_from_leader`], [#zeile(node-cpp, "std::expected<log_index, change_error> node::propose_configuration(")–#ende(node-cpp, "bool node::hears_from_leader() const {")], [Konfiguration ändern, Regeln 2 bis 6], [#knr(<kap-mitglieder>)],
    [`send_append_entries`, `send_snapshot_piece`, `broadcast_append_entries`], [#zeile(node-cpp, "void node::send_append_entries(node_id peer) {")–#ende(node-cpp, "void node::broadcast_append_entries() {")], [Stapel oder Stück des Snapshots bauen und senden], [#knr(<kap-log>), #knr(<kap-snapshots>)],
    [`take_output`], [#zeile(node-cpp, "output node::take_output() {")], [Ausgabe herausgeben], [#knr(<kap-kern>)],
    [`compact`], [#zeile(node-cpp, "void node::compact(")], [Anfang des Logs durch einen Snapshot ersetzen], [#knr(<kap-snapshots>)],
    [`adopt_term`, `become_follower`, `become_candidate`, `become_leader_if_won`, `become_leader`], [#zeile(node-cpp, "void node::adopt_term(term_t term) {")–#ende(node-cpp, "void node::become_leader() {")], [Rollenwechsel], [#knr(<kap-wahl>), #knr(<kap-kern>)],
    [`reset_election_timer`], [#zeile(node-cpp, "void node::reset_election_timer() {")], [neue zufällige Timeout], [#knr(<kap-wahl>)],
    [`send`], [#zeile(node-cpp, "void node::send(node_id to, message msg) {")], [Nachricht in `out_` legen], [#knr(<kap-kern>)],
    [`term_at`], [#zeile(node-cpp, "term_t node::term_at(log_index index) const {")], [Term an einem Index; an der Grenze der des Snapshots], [#knr(<kap-log>), #knr(<kap-snapshots>)],
  ),
  caption: [Die Funktionen in `src/raft/node.cpp`, ohne die einfachen Abfragen (Zeilen #zeile(node-cpp, "role node::current_role() const {")–#ende(node-cpp, "std::span<const log_entry> node::log() const {")), `memory_storage` (Zeilen #zeile(node-cpp, "memory_storage::memory_storage(")–#ende(node-cpp, "void memory_storage::save_snapshot(")) und die Hilfsfunktionen `slice_of_two` (Zeilen #zeile(node-cpp, "std::vector<std::byte> slice_of_two(")–#ende(node-cpp, "std::vector<std::byte> slice_of_two(")), die Stücke aus Konfiguration und Zustand schneidet, und `one_voter_apart` (Zeilen #zeile(node-cpp, "bool one_voter_apart(")–#ende(node-cpp, "bool one_voter_apart(")).],
) <tab-funktionen>

Die Überladungen von `handle` und `reject_stale` gehören zum Muster von `receive` (@kap-wahl): `std::visit` packt die Nachricht aus, und der Compiler wählt die passende Überladung. Kommt eine weitere Nachrichtenart hinzu, übersetzt der Code erst, wenn es für sie ein `handle` und ein `reject_stale` gibt.

== Rollenwechsel

Ein Rollenwechsel ist eine Zuweisung an `role_`. Der alte Zustand wird zerstört, der neue gebaut. `become_follower` ist der häufigste Wechsel; er tritt bei jedem höheren Term ein und bei jedem AppendEntries im eigenen Term:

#auszug("src/raft/node.cpp", "void node::become_follower(std::optional<node_id> leader) {")

Die Reihenfolge ist Absicht: `fail_reads()` braucht den Leader-Zustand noch, also läuft es vor der Zuweisung. In hammurabi endet eine Amtszeit nur auf diesem Weg, ob der Leader einen höheren Term sieht oder sich selbst entfernt hat (@kap-mitglieder-selbst). Deshalb ist `become_follower` die eine Stelle, an der wartende Lesezugriffe scheitern müssen.

#figure(
  table(
    columns: (1.3fr, 1.3fr, 2.6fr),
    table.header[von][nach][ausgelöst durch],
    [Follower, Candidate], [Candidate], [`tick`: Election Timeout abgelaufen → `become_candidate`],
    [Candidate], [Leader], [`handle(request_vote_reply)` oder `become_candidate` → `become_leader_if_won` → `become_leader`],
    [Candidate], [Follower], [AppendEntries im eigenen Term → `become_follower(from)`],
    [jede Rolle], [Follower], [höherer Term in irgendeiner Nachricht → `adopt_term` → `become_follower(nullopt)`],
    [Leader], [Follower], [die committete Konfiguration zählt ihn nicht mehr → `maybe_change_members` → `become_follower(nullopt)`],
  ),
  caption: [Alle Rollenwechsel und wo sie im Code stehen. Ein Leader wird nur durch einen höheren Term Follower, oder wenn er sich selbst entfernt hat.],
) <tab-wechsel>

== Die Ausgabe

`take_output` gibt in einem Rutsch heraus, was sich seit dem letzten Aufruf angesammelt hat:

#auszug("src/raft/node.cpp", "output node::take_output() {")

- *Zeile #zeile(node-cpp, "assert(", nach: "output node::take_output() {")* prüft die Ordnung der vier Zähler: Der Snapshot enthält nur Herausgegebenes, herausgegeben wird nur Committetes, und committed ist nur, was im Log steht.
- *Zeilen #zeilen(node-cpp, "const auto fresh =", bis: "handed_out_ = commit_index_;")* geben die neu committeten Einträge mit ihrem Index heraus. `std::views::zip` läuft dabei im Gleichschritt über `iota(handed_out_ + 1)` und den Ausschnitt des Logs.
- *Zeilen #zeilen(node-cpp, "if (auto* leader = std::get_if<leader_state>(&role_)) {", nach: "output node::take_output() {")* geben bestätigte Lesezugriffe frei, deren Read-Index erreicht ist (@kap-clients-readindex).
- *Zeile #zeile(node-cpp, "return std::exchange(out_, {});")* gibt `out_` zurück und hinterlässt einen leeren Puffer. `std::exchange` erledigt beides in einem Ausdruck.

== Invarianten im Code

Der Kern prüft seine wichtigsten Annahmen mit `assert`. Alle Tests laufen im Debug-Build, also schlägt jede Verletzung in einem Test sofort an.

#figure(
  table(
    columns: (1.6fr, 2.3fr, 2.1fr),
    table.header[Stelle][Prüfung][Was sie bedeutet],
    [Konstruktor], [`election_timeout_ticks > 0`, `storage_ != nullptr`], [Konfiguration und Speicher sind brauchbar],
    [`handle(append_entries)`, `handle(install_snapshot)`], [der Knoten ist kein Leader], [Election Safety: kein zweiter Leader im selben Term; zugleich Leader Append-Only],
    [`install`], [`snapshot_.last_index < s.last_index`, `commit_index_ < s.last_index`], [der Follower hat den letzten Eintrag des Snapshots nicht, also ist dort bei ihm nichts committed],
    [`truncate_log_from`], [`index > snapshot_.last_index`], [der Snapshot hält committete Einträge, und die weichen nie ab],
    [`send_append_entries`], [`next_index <= last_log_index() + 1`], [der Leader schickt nichts hinter seinem Log-Ende],
    [`send_snapshot_piece`], [`offset <= snapshot_.data.size()`], [ein Versatz aus einer Antwort liegt im Snapshot],
    [`take_output`], [`snapshot_.last_index <= handed_out_ <= commit_index_ <= last_log_index()`], [die vier Zähler sind geordnet],
    [`compact`], [`snapshot_.last_index < up_to <= handed_out_`], [kompaktiert wird nur Herausgegebenes, und nur vorwärts],
    [`term_at`], [`snapshot_.last_index <= index <= last_log_index()`], [unter dem Snapshot gibt es keine Terms mehr],
    [`adopt_term`], [`term > hard_.term`], [Terms wachsen nur],
  ),
  caption: [Die `assert`s in `node.cpp`. Sie prüfen Programmierfehler, keine Eingaben. Der Codec prüft nur die Form einer Nachricht; dass ihr Inhalt stimmt, setzt Raft voraus, denn kein Server lügt (@tab-fehlermodell).],
) <tab-asserts>

== Wie Tests den Kern antreiben

Für Tests gibt es eine Speicherschnittstelle im Arbeitsspeicher. Sie ist so einfach, dass sie offensichtlich richtig ist:

#auszug("src/raft/node.cpp", "memory_storage::memory_storage(persistent_state initial)", bis: ("void memory_storage::save_snapshot(", "}"))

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
