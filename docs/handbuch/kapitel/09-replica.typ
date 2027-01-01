#import "../vorlage.typ": *
#let replica-cpp = "src/replica/replica.cpp"

= Replica, Zustandsmaschine und Formate <kap-replica>

Zwischen dem Raft-Kern und dem Netz liegen drei Dinge: ein Format, das Zahlen und Texte in Bytes verwandelt, die Zustandsmaschine mit ihren Befehlen und die Replica, die Knoten und Zustandsmaschine verbindet. Dieses Kapitel geht von unten nach oben durch: erst die Bytes, dann die Formate von Raft und Clients, dann die Replica.

== Bytes: `hammurabi_wire`

Alle Formate in hammurabi bestehen aus vier Bausteinen:

#figure(
  table(
    columns: (1.3fr, 2.4fr, 2fr),
    table.header[Baustein][Auf dem Draht][Beispiel],
    [`u8`, `u32`, `u64`], [feste Breite, Big-Endian (höchstes Byte zuerst)], [`u32` 1300 → `00 00 05 14`],
    [`bool`], [ein Byte, 0 oder 1; jeder andere Wert ist ungültig], [`true` → `01`],
    [Bytes, Strings], [`u32`-Länge, dann die Bytes], [`"ab"` → `00 00 00 02 61 62`],
    [optionaler String], [`bool`, dann der String, falls vorhanden], [leer → `00`],
  ),
  caption: [Die Bausteine aller Formate. Big-Endian heißt auch Netzwerk-Byte-Reihenfolge.],
) <tab-bausteine>

Der `writer` hängt Werte an einen Puffer an. Ganzzahlen dreht er auf Little-Endian-Maschinen mit `std::byteswap` um und kopiert sie mit `std::bit_cast` als Byte-Array:

#auszug("include/hammurabi/wire/codec.h", "class writer {")

Der `reader` liest in derselben Reihenfolge. Sein wichtigstes Merkmal ist ein *klebriger Fehler*: Der erste Fehler bleibt stehen, und danach verbraucht der Leser keine Bytes mehr.

#auszug("src/wire/codec.cpp", "std::span<const std::byte> reader::take_bytes(std::size_t n) {")
#auszug("src/wire/codec.cpp", "[[nodiscard]] std::expected<void, decode_error> reader::finish() const {")

Das macht jeden Decoder einfach: Er liest alle Felder hintereinander, ohne nach jedem Feld zu prüfen, und fragt am Ende einmal `finish()`. Ist ein Datagramm zu kurz, liefern die restlichen Felder Nullen, und `finish()` meldet `truncated`. Sind Bytes übrig, meldet es `trailing_bytes`. Ein Decoder gibt also nie halb gelesene Werte heraus.

Zwei Feinheiten schützen vor Fehlern, die der Compiler sonst nicht findet:

- *Lebensdauer.* Ein `reader` speichert nur eine Sicht (`std::span`) auf die Bytes, keine Kopie. `wire::reader r{encode(x)};` würde auf einen Puffer zeigen, der am Ende der Zeile stirbt. Diesen Aufruf verbietet ein gelöschter Konstruktor für temporäre Container; das Attribut `HAMMURABI_LIFETIMEBOUND` lässt Clang zusätzlich warnen.
- *Auswertungsreihenfolge.* `read_append_entries` liest die Felder in einer geschweiften Initialisierung: `append_entries{.term = r.u64(), .prev_log_index = r.u64(), …}`. Das ist richtig, denn in einer geschweiften Initialisierungsliste wertet C++ die Ausdrücke garantiert von links nach rechts aus. Bei Funktionsargumenten gilt das nicht: `make(r.u64(), r.u64())` dürfte die beiden Felder in beliebiger Reihenfolge lesen. Wo das Ergebnis nicht direkt in eine Struktur geht, lesen die Decoder deshalb in getrennten Anweisungen.

#auszug("include/hammurabi/wire/codec.h", "class reader {", zeilen: 8)

=== Prüfsummen

Für die Dateien gibt es eine CRC-32 mit dem Polynom von Ethernet und zlib. Die Tabelle für alle 256 Byte-Werte berechnet der Compiler (`constexpr`); zwei `static_assert`s vergleichen sie mit bekannten Werten:

#auszug("src/wire/crc32.cpp", "// Bit-reversed form of the polynomial", zeilen: 30)

#entscheidung(
  [Ein eigenes Binärformat statt Protobuf],
  lage: [Nachrichten zwischen Servern und mit Clients müssen in Bytes übersetzt werden. Der Code von 2019 nutzte Protobuf.],
  optionen: [Protobuf; ein anderes Schema-Werkzeug; ein kleines eigenes Format.],
  wahl: [Ein eigenes Format aus vier Bausteinen, etwa 200 Zeilen.],
  grund: [Protobuf bringt abseil mit, verlangsamt den Build und versteckt, was auf dem Draht steht. Das eigene Format ist vollständig verstanden, zeigt `std::span`, `std::byteswap` und `std::expected` an einer Stelle und ist ein ideales Ziel für den Fuzzer (@kap-tests). Ein Versionsbyte am Anfang jeder Nachricht erlaubt spätere Änderungen.],
  preis: [Kein Schema, keine automatische Abwärtskompatibilität. Jede Änderung am Format muss von Hand in Encoder, Decoder, Tests und Fuzzer nachgezogen werden.],
)

== Raft-Nachrichten als Bytes

Jedes Datagramm zwischen Servern beginnt mit demselben Umschlag:

#figure(
  feldbild((([Version], 1), ([Typ], 1), ([von], 4), ([an], 4), ([Inhalt], "n"))),
  caption: [Der Umschlag jeder Raft-Nachricht: 10 Byte, Version 4. Die Typen sind 1 RequestVote, 2 dessen Antwort, 3 AppendEntries, 4 dessen Antwort, 5 InstallSnapshot, 6 dessen Antwort.],
) <abb-umschlag>

Der Inhalt folgt den Feldern der Strukturen aus @kap-kern in ihrer Reihenfolge; Anhang A zeigt jedes Byte. Ein Log-Eintrag sieht in AppendEntries und in der Log-Datei gleich aus:

#figure(
  feldbild((([Term], 8), ([Art], 1), ([Länge], 4), ([Daten], "n"))),
  caption: [Ein Log-Eintrag: 13 Byte plus die Daten. Art 1 ist ein No-op, Art 2 ein Befehl, Art 3 eine Konfiguration (@kap-mitglieder).],
) <abb-eintrag>

Eine Stelle verdient Aufmerksamkeit. Die Anzahl der Einträge in einem AppendEntries kommt vom Absender. Ein kaputtes oder bösartiges Datagramm könnte vier Milliarden ankündigen, und `entries.reserve(count)` würde versuchen, dafür Speicher zu holen. Der Decoder prüft deshalb zuerst, ob so viele Einträge überhaupt in die restlichen Bytes passen; jeder braucht mindestens 13:

#auszug("src/raft/codec.cpp", "// The smallest encoded entry", bis: ("std::vector<log_entry> read_entries(wire::reader& r) {", "}"))

Dieselbe Vorsicht gilt für die Zahl der Mitglieder einer Konfiguration (`read_configuration`, je Mitglied mindestens 13 Byte). Und ein Konfigurationseintrag muss eine gültige Konfiguration enthalten, sonst lehnt `read_log_entry` ihn ab: Ein Server benutzt ihn, sobald er ihn hat (@kap-mitglieder-kern).

Der Decoder für den Umschlag nutzt den klebrigen Fehler auch für die Meldung: Ein leeres Datagramm heißt `truncated`, nicht „unbekannte Version“, und das einzelne Byte `02` heißt `truncated`, nicht „unbekannter Typ“, denn der erste Fehler bleibt stehen.

#auszug("src/raft/codec.cpp", "std::expected<envelope, wire::decode_error> decode_envelope(std::span<const std::byte> datagram) {")

== Befehle und Antworten: `hammurabi_kv`

Die Zustandsmaschine kennt fünf Operationen. Ein `command` ist das, was im Log steht: die Operation plus die Felder der Session.

#auszug("include/hammurabi/kv/command.h", "struct get {", bis: ("enum class rejection : std::uint8_t {", "}"))

Die letzten beiden Gründe einer Ablehnung gehören zu den Admin-Anfragen, die die Mitglieder ändern (@kap-mitglieder-admin).

`cas` vergleicht mit einem *optionalen* Wert: Fehlt `expected`, gelingt `cas` nur, wenn der Schlüssel noch nicht existiert. So lässt sich „anlegen, falls neu“ ausdrücken. Schlägt `cas` fehl, liefert es den aktuellen Wert mit, damit der Client nicht noch einmal lesen muss:

#auszug("src/kv/state_machine.cpp", "result state_machine::execute(const cas& op) {")

=== Zwei Formate für dieselben Felder

Ein Befehl kommt in zwei Formaten vor: als Anfrage eines Clients über TCP und als Daten eines Log-Eintrags. Die Felder sind dieselben, die Formate nicht:

#figure(
  grid(
    row-gutter: 0.9em,
    align(left)[#text(size: 8.5pt)[*Log-Format* (`kv::encode(command)`)]],
    feldbild((([client_id], 8), ([seq], 8), ([Typ], 1), ([Felder der Operation], "n"))),
    align(left)[#text(size: 8.5pt)[*Client-Format* (`kv::encode(client_request)` mit einem `request`)]],
    feldbild((([Version], 1), ([Art 1], 1), ([client_id], 8), ([seq], 8), ([Typ], 1), ([Felder der Operation], "n"))),
    align(left)[#text(size: 8.5pt)[*Admin-Anfrage* (`kv::encode(client_request)` mit einer `admin_request`)]],
    feldbild((([Version], 1), ([Art 2], 1), ([Typ], 1), ([Felder], "n"))),
    align(left)[#text(size: 8.5pt)[*Antwort* (`kv::encode(response)`)]],
    feldbild((([Version], 1), ([Typ], 1), ([Inhalt], "n"))),
  ),
  kind: image,
  caption: [Die Formate der Key-Value-Schicht; die Version ist 2. Typen der Operation: 1 `get`, 2 `put`, 3 `remove`, 4 `cas`, 5 `register`. Typen einer Admin-Anfrage: 1 `add_member`, 2 `remove_member`, 3 `get_members`. Typen der Antwort: 1 Ergebnis, 2 nicht Leader, 3 abgelehnt, 4 angemeldet, 5 Mitglieder. Alle Bytes in @anh-formate.],
) <abb-kv-formate>

Das Client-Format hat eine eigene Version, weil Clients und Server unabhängig voneinander aktualisiert werden. Version 2 brachte die Admin-Anfragen und mit ihnen das Byte für die Art (@kap-mitglieder-protokoll). Das Log-Format bleibt im Server; es ändert sich nur zusammen mit ihm. Getrennte Typen (`request` und `command`) machen die Grenze im Code sichtbar: Die Replica übersetzt ausdrücklich das eine in das andere.

Ein drittes Format schreibt die Zustandsmaschine selbst: ihren ganzen Zustand, als Inhalt eines Snapshots (@kap-snapshots-zustand). Das Ergebnis einer Operation steht darin genauso wie in der Antwort an den Client; beide schreibt dieselbe Funktion, `write_result`.

=== Form und Regeln

Der Decoder prüft nur die *Form*: Stimmen Version, Typen und Längen? Ob eine Anfrage nach den Session-Regeln erlaubt ist, prüft die Replica, bevor irgendetwas ins Log gelangt:

#auszug("src/replica/replica.cpp", "bool follows_session_rules(const kv::request& req) {")

Ohne Session (Client-Id 0) sind nur `get` und `register` erlaubt, beide mit Nummer 0. Mit Session ist `register` verboten, und die Nummer beginnt bei 1. Was davon abweicht, schickt kein korrekter Client; die Replica lehnt es als `malformed` ab, bevor es einen Log-Eintrag kostet. Eine Nummer 0 in einer Session lehnte auch die Zustandsmaschine ab (@kap-clients).

== Die Replica

Die Replica besitzt einen Knoten und eine Zustandsmaschine und merkt sich, wer worauf wartet:

#auszug("include/hammurabi/replica/replica.h", "class replica {")

=== Eine Anfrage annehmen

#auszug("src/replica/replica.cpp", "void replica::submit(request_id id, const kv::request& req) {")

+ *Zeilen #zeile(replica-cpp, "if (!follows_session_rules(req)) {")–#ende(replica-cpp, "if (payload_bytes(req.op) > max_payload_bytes) {"):* Regeln und Größe prüfen. Schlüssel und Werte einer Anfrage dürfen zusammen höchstens 1 KiB groß sein, damit jeder Befehl in ein Datagramm passt.
+ *Zeilen #zeilen(replica-cpp, "if (const auto* get = std::get_if<kv::get>(&req.op);"):* Ein `get` ohne Session geht als Lesezugriff an den Knoten (@kap-clients-readindex). `read_then_answer` vergibt eine eigene `read_id` und merkt sich, wem die Antwort gehört und was sie beantwortet: hier einen Wert aus der Zustandsmaschine, bei den Admin-Anfragen die Liste der Mitglieder (@kap-mitglieder-replica).
+ *Zeilen #zeilen(replica-cpp, "const auto index =", bis: "assert(inserted);", nach: "void replica::submit("):* Alles andere wird im Log-Format kodiert und vorgeschlagen. Die Replica merkt sich unter dem Log-Index den Term des Vorschlags und die `request_id`.

=== Die Ausgabe verarbeiten

#auszug("src/replica/replica.cpp", "replica_output replica::take_output() {")

Hier steckt die meiste Sorgfalt der Replica:

- *Erst der Snapshot (Zeilen #zeilen(replica-cpp, "if (raft_out.restore) {")).* Bringt die Ausgabe einen Snapshot mit, nach einem Neustart oder von einem Leader, baut die Replica ihre Zustandsmaschine daraus neu, bevor sie irgendetwas anwendet. Clients, deren Einträge er abdeckt, bekommen eine Umleitung (@kap-snapshots-replica). `restored` meldet den Index des Snapshots nach außen, für die Meldungen des Hosts und die Geschichte der Simulation.
- *Erst anwenden, dann antworten (Zeilen #zeilen(replica-cpp, "for (const auto& [index, entry] : raft_out.committed) {")).* Jeder committete Befehl wird angewendet, auf jedem Server, ob Leader oder Follower. Wartet ein Client auf diesen Index, bekommt er das Ergebnis.
- *Der Term entscheidet (Zeile #zeile(replica-cpp, "if (waiting->second.term == entry.term) {")).* Ein Index allein sagt nicht, *welcher* Eintrag dort steht. Hat ein neuer Leader den Eintrag überschrieben, steht an diesem Index etwas anderes, vielleicht sein No-op. Weil in jedem Term nur ein Leader jeden Index höchstens einmal beschreibt, beweist derselbe Term: Das ist der Eintrag, den `submit` vorgeschlagen hat. Sonst bekommt der Client eine Umleitung und versucht es beim neuen Leader, was dank Session sicher ist. Deshalb sucht die Schleife auch bei No-ops nach Wartenden.
- *Dann vielleicht kompaktieren (Zeilen #zeilen(replica-cpp, "if (snapshot_every_ > 0 && !raft_out.committed.empty()) {")).* Sind seit dem letzten Snapshot `snapshot_every` Einträge angewendet, übergibt die Replica dem Knoten ihren Zustand als neuen Snapshot (@kap-snapshots-replica) und meldet den Index in `compacted`.
- *Lesezugriffe nach den Einträgen (Zeilen #zeile(replica-cpp, "for (const auto read : raft_out.reads_ready) {")–#ende(replica-cpp, "for (const auto read : raft_out.reads_failed) {")).* Der Knoten meldet einen Lesezugriff als fertig, sobald die Einträge bis zu seinem Read-Index herausgegeben sind, und die wurden eben angewendet.
- *Wer nicht mehr Leader ist, gibt ab (Zeilen #zeilen(replica-cpp, "if (node_.current_role() != raft::role::leader) {")).* Ob ein offener Vorschlag noch committed wird, entscheidet jetzt ein anderer Leader, und vielleicht wird sein Index nie erreicht. Die Replica schickt die Clients sofort weiter. Diese Prüfung steht bewusst nach der Schleife: Ein Eintrag kann in derselben Runde committed werden, in der der Knoten zurücktritt, und sein Client verdient dann das echte Ergebnis.

#figure(
  table(
    columns: (1.1fr, 1.4fr, 2.6fr),
    table.header[Fall][Antwort][Warum],
    [committed, gleicher Term], [das Ergebnis der Zustandsmaschine], [es ist der vorgeschlagene Eintrag],
    [committed, anderer Term], [`not_leader` mit Hinweis], [ein anderer Leader hat den Index überschrieben],
    [Knoten ist nicht mehr Leader], [`not_leader` mit Hinweis], [ob der Eintrag noch committed wird, ist offen; eine Wiederholung ist sicher],
    [vom Snapshot abgedeckt], [`not_leader` mit Hinweis], [welcher Eintrag am Index stand, erfährt die Replica nicht; eine Wiederholung ist sicher],
    [Lesezugriff bestätigt], [Wert aus der Zustandsmaschine], [ReadIndex hat die Aktualität bewiesen],
    [Lesezugriff gescheitert], [`not_leader` mit Hinweis], [der Knoten trat zurück, bevor er bestätigen konnte],
    [nicht Leader beim Eingang], [`not_leader` mit Hinweis], [`propose` und `request_read` lehnen sofort ab],
    [Regel verletzt, zu groß], [`malformed`, `too_large`], [nie ins Log gelangt],
    [Admin-Anfrage], [siehe @tab-admin-antworten], [eine Änderung ist ein Eintrag wie ein Befehl, `get_members` ein Lesezugriff],
  ),
  caption: [Alle Antworten der Replica. Jede Anfrage bekommt genau eine.],
) <tab-replica-antworten>

#fragen(
  [Was ist ein „klebriger Fehler“ im `reader`, und warum macht er die Decoder kürzer?],
  [Warum ist `append_entries{.term = r.u64(), .prev_log_index = r.u64(), …}` richtig, ein Aufruf `make(r.u64(), r.u64())` aber nicht?],
  [Warum prüft `read_entries` die angekündigte Anzahl der Einträge, bevor es `reserve` ruft?],
  [Warum gibt es ein Log-Format und ein Client-Format mit denselben Feldern?],
  [Die Replica wartet auf Index 42 aus Term 3. Committed wird an Index 42 ein Eintrag aus Term 4. Was bekommt der Client, und warum ist das sicher?],
  [Warum prüft `take_output` erst nach der Schleife über die committeten Einträge, ob der Knoten noch Leader ist?],
)
