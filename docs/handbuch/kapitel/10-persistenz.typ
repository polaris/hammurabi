#import "../vorlage.typ": *
#let fs-cpp = "src/storage/file_storage.cpp"

= Persistenz auf der Platte <kap-persistenz>

@kap-sicherheit hat begründet, *warum* ein Server Term, Stimme und Log speichern muss, bevor er antwortet. Dieses Kapitel zeigt, *wie*. Das ist schwieriger, als es klingt: Eine Platte schreibt nicht sofort, nicht in der verlangten Reihenfolge und nicht in einem Stück, und wer das übersieht, verliert Daten, die er schon bestätigt hat @pillai2014.

== Was eine Platte verspricht

Ein `write` legt die Daten zunächst nur im Speicher des Betriebssystems ab, im *Page Cache*. Stürzt der Prozess ab, sind sie sicher, denn der Kernel schreibt sie später. Fällt der Strom aus, sind sie weg. Erst `fsync` wartet, bis die Daten auf dem Laufwerk sind. Unter macOS reicht nicht einmal das: `fsync` übergibt die Daten dem Laufwerk, das sie in seinem eigenen, flüchtigen Cache halten darf. Erst `fcntl(F_FULLFSYNC)` verlangt, dass es sie wirklich schreibt.

#figure(
  {
  show raw: set text(size: 7.4pt)
  diagram(
    spacing: (21mm, 3mm),
    node-stroke: 0.6pt,
    node-corner-radius: 3pt,
    node((0, 0), [Prozess:\ Puffer], fill: hell(farbe.candidate), stroke: farbe.candidate, width: 22mm, name: <p>),
    node((1, 0), [Kernel:\ Page Cache], fill: hell(farbe.follower), stroke: farbe.follower, width: 22mm, name: <k>),
    node((2, 0), [Laufwerk:\ Cache], fill: hell(farbe.client), stroke: farbe.client, width: 22mm, name: <c>),
    node((3, 0), [Medium], fill: hell(farbe.disk), stroke: farbe.disk, width: 22mm, name: <m>),
    edge(<p>, <k>, "-|>", [`write`]),
    edge(<k>, <c>, "-|>", [`fsync`]),
    edge(<c>, <m>, "-|>", [`F_FULLFSYNC`]),
    node((1, 1), text(size: 7pt)[übersteht einen\ Absturz des Prozesses], stroke: none),
    node((3, 1), text(size: 7pt)[übersteht einen\ Stromausfall], stroke: none),
  )
  },
  caption: [Der Weg der Daten auf die Platte. `file::sync` ruft unter macOS `F_FULLFSYNC`, sonst `fsync`.],
) <abb-schichten-platte>

Drei weitere Eigenheiten muss ein Speicher kennen:

- *Schreiben ist nicht atomar.* Stürzt der Rechner mitten in einem `write` ab, kann ein Teil der neuen Daten auf der Platte stehen, ein anderer nicht. Man nennt das einen *Torn Write*. Ein Datensatz kann sogar seine Länge enthalten, aber noch nicht seinen Inhalt.
- *Auch Verzeichnisse brauchen `fsync`.* Eine neue Datei oder ein `rename` ändert das Verzeichnis. Ohne `fsync` auf das Verzeichnis kann die neue Datei nach einem Stromausfall verschwunden sein, samt allem, was in ihr schon „sicher“ war.
- *Ein fehlgeschlagenes `fsync` lässt sich nicht wiederholen.* Linux verwarf nach einem Fehler die betroffenen Seiten im Page Cache und meldete den Fehler kein zweites Mal. PostgreSQL rief `fsync` einfach noch einmal auf, bekam „Erfolg“ und hatte doch Daten verloren. Das wurde 2018 als „fsyncgate“ bekannt @corbet2018.

== Das Datenverzeichnis

Jeder Server hat ein eigenes Verzeichnis mit vier Dateien:

#figure(
  table(
    columns: (1.1fr, 2.2fr, 2.2fr),
    table.header[Datei][Inhalt][Geschrieben wie],
    [`hard_state`], [Term und Stimme, mit Prüfsumme], [atomar ersetzt: `hard_state.tmp` schreiben, `fsync`, `rename`, `fsync` des Verzeichnisses],
    [`snapshot`], [Index und Term des letzten Eintrags, den er ersetzt, und der Zustand, mit Prüfsumme; fehlt ohne Snapshot], [atomar ersetzt wie `hard_state` (@kap-snapshots-platte)],
    [`log`], [ein Kopf mit dem ersten Index, dann Datensätze `[Länge][CRC-32][Eintrag]`], [angehängt, ein `fsync` pro Stapel; bei Konflikt an einer Datensatzgrenze abgeschnitten; nach einem Snapshot neu geschrieben und atomar ersetzt],
    [`lock`], [leer], [`flock`, damit zwei Server nie dasselbe Verzeichnis benutzen],
  ),
  caption: [Das Datenverzeichnis eines Servers.],
) <tab-datenverzeichnis>

== Eine Datei, ein Besitzer

`std::fstream` kann kein `fsync`. hammurabi nutzt deshalb die POSIX-Aufrufe direkt, verpackt in eine kleine Klasse, die genau einen Dateideskriptor besitzt:

#auszug("include/hammurabi/storage/file.h", "class file {")

Die Klasse ist nur verschiebbar, nicht kopierbar: Genau ein Objekt schließt den Deskriptor, auf jedem Weg, auch wenn eine Exception fliegt. Sie ist die einzige Klasse außerhalb der Tests, die Destruktor und Verschiebe-Operationen selbst implementiert; sonst gilt die Regel der Null. Jeder Fehler wirft `std::system_error` mit `errno`.

Zwei Funktionen zeigen, was „einfach schreiben“ auf POSIX bedeutet:

#auszug("src/storage/file.cpp", "void file::write_all(std::span<const std::byte> data) {")

`write` darf weniger schreiben als verlangt (ein *Short Write*) und darf von einem Signal unterbrochen werden, bevor es etwas geschrieben hat (`EINTR`). `write_all` schreibt in beiden Fällen den Rest.

#auszug("src/storage/file.cpp", "void file::sync() {")

Unterstützt ein Dateisystem `F_FULLFSYNC` nicht, fällt `sync` auf `fsync` zurück; jeder andere Fehler wirft.

== Der Hard State: atomar ersetzen

Der Hard State ist klein, 22 Byte, und hat ein festes Format:

#figure(
  feldbild((([Magic „HMHS“], 4), ([Version], 1), ([Term], 8), ([Stimme?], 1), ([Stimme], 4), ([CRC-32], 4))),
  caption: [Die Datei `hard_state`. Die Prüfsumme deckt alle Bytes davor ab.],
) <abb-hardstate>

Überschriebe man die Datei an Ort und Stelle, könnte ein Absturz eine Mischung aus altem und neuem Inhalt hinterlassen. Deshalb schreibt `save_hard_state` eine neue Datei und benennt sie um. Das erledigt `replace_file`, das auch die Snapshot-Datei und jede neue Log-Datei schreibt (@kap-snapshots-platte):

#auszug(fs-cpp, "// Writes a file so that after a crash there is the old version or the new one", bis: ("void replace_file(", "}"))

#figure(
  table(
    columns: (0.4fr, 2.2fr, 2.4fr),
    table.header[][Schritt][Absturz danach: was gilt?],
    [1], [`hard_state.tmp` schreiben], [der alte Hard State; die halbe `.tmp` wird ignoriert],
    [2], [`fsync` der `.tmp`], [der alte Hard State],
    [3], [`rename` auf `hard_state`], [alt oder neu, je nachdem, ob das Verzeichnis schon geschrieben war; nie eine Mischung],
    [4], [`fsync` des Verzeichnisses], [der neue Hard State],
  ),
  caption: [Atomares Ersetzen. `rename` geschieht ganz oder gar nicht. Erst nach Schritt 4 kehrt `save_hard_state` zurück, und erst dann darf der Knoten antworten.],
) <tab-ersetzen>

Beim Laden ist eine kaputte `hard_state` deshalb kein Torn Write, sondern eine beschädigte Platte. `load` wirft dann, statt mit Term 0 und ohne Stimme zu starten. Letzteres könnte eine zweite Stimme im selben Term bedeuten, genau Beispiel 1 aus @kap-sicherheit.

== Das Log: anhängen, prüfen, abschneiden

Die Log-Datei beginnt mit einem Kopf von 17 Byte:

#figure(
  feldbild((([Magic „HMLG“], 4), ([Version], 1), ([erster Index], 8), ([CRC-32], 4))),
  caption: [Der Kopf der Log-Datei. Die Prüfsumme deckt die 13 Bytes davor ab.],
) <abb-logkopf>

Der erste Index sagt, zu welchem Index der erste Datensatz gehört. Ohne Snapshot ist er 1; wozu er sonst dient, zeigt @kap-snapshots-platte. Dahinter steht jeder Eintrag in einem Datensatz mit Länge und Prüfsumme:

#figure(
  feldbild((([Länge], 4), ([CRC-32], 4), ([Term], 8), ([Art], 1), ([Länge], 4), ([Daten], "n"))),
  caption: [Ein Datensatz der Log-Datei: 8 Byte Kopf, dann der Eintrag im selben Format wie in AppendEntries (@abb-eintrag). Die Prüfsumme deckt den Eintrag ab.],
) <abb-datensatz>

`append` kodiert alle Einträge eines Aufrufs in einen Puffer, schreibt ihn mit einem `write` ans Ende und ruft *einmal* `sync`. Die Platte ist die Grenze, nicht die CPU; ein `fsync` pro Stapel statt pro Eintrag macht viel aus. Für jeden Datensatz merkt sich `file_storage` die Position in der Datei:

#auszug("src/storage/file_storage.cpp", "void file_storage::append(std::span<const raft::log_entry> entries) {")

Mit diesen Positionen ist das Abschneiden ein einziges `ftruncate` plus `sync`:

#auszug("src/storage/file_storage.cpp", "void file_storage::truncate(raft::log_index first_removed) {")

=== Ein abgerissenes Ende

Beim Start liest `load` die Datensätze der Reihe nach, bis einer unvollständig ist oder seine Prüfsumme nicht stimmt, und schneidet die Datei dort ab:

#figure(
  cetz.canvas(length: 1cm, {
    import cetz.draw: *
    let feld(x0, x1, t, c, gestrichelt: false) = {
      rect((x0, 0), (x1, 0.7), fill: if gestrichelt { white } else { c.lighten(80%) },
        stroke: if gestrichelt { (paint: farbe.fehler, dash: "dashed", thickness: 0.8pt) } else { 0.6pt + c })
      content(((x0 + x1) / 2, 0.35), text(size: 7.5pt, t))
    }
    feld(0, 2.4, [Datensatz 1], farbe.disk)
    feld(2.4, 5.2, [Datensatz 2], farbe.disk)
    feld(5.2, 7.4, [Datensatz 3], farbe.disk)
    feld(7.4, 8.4, [Kopf 4], farbe.fehler)
    feld(8.4, 10.4, [fehlt], farbe.fehler, gestrichelt: true)
    line((7.4, -0.25), (7.4, 1.0), stroke: (paint: farbe.fehler, thickness: 1.2pt))
    content((7.4, 1.05), anchor: "south", text(size: 7.5pt, fill: farbe.fehler)[hier abschneiden])
    content((3.7, -0.3), anchor: "north", text(size: 7.5pt)[vollständig, Prüfsumme stimmt])
    content((8.9, -0.3), anchor: "north", text(size: 7.5pt, fill: farbe.fehler)[Länge da, Daten nicht])
  }),
  caption: [Ein Torn Write am Ende der Log-Datei. Der Absturz kam, während Datensatz 4 geschrieben wurde. `load` behält die Datensätze 1 bis 3 und kürzt die Datei auf ihr Ende.],
) <abb-torn>

#auszug(fs-cpp, "raft::persistent_state file_storage::load() {", bis: "end_ = offset;")

- *Zeilen #zeilen(fs-cpp, "if (std::filesystem::exists(hard_path)) {"):* der Hard State. Fehlt die Datei, beginnt der Server mit Term 0 und ohne Stimme; ist sie beschädigt, wirft `load` (oben).
- *Zeilen #zeilen(fs-cpp, "if (std::filesystem::exists(snapshot_path)) {"):* der Snapshot, ebenso. `covered` ist sein Index, 0 ohne Snapshot (@kap-snapshots-platte).
- *Zeilen #zeile(fs-cpp, "first_index_ = read_log_header(bytes,")–#ende(fs-cpp, "if (first_index_ > covered + 1) {"):* der Kopf des Logs. Ein Log ohne Kopf oder mit beschädigtem Kopf wirft, ebenso eines, das erst hinter dem Snapshot beginnt.
- *Zeilen #zeile(fs-cpp, "while (const auto r = read_record(")–#zeile(fs-cpp, "end_ = offset;"):* die Datensätze, bis zum ersten unvollständigen oder beschädigten, und dort abschneiden. Was der Snapshot abdeckt, wird übersprungen.

Was danach in `load` noch folgt, räumt nach einem Absturz beim Kompaktieren auf (@kap-snapshots-platte).

Warum darf `load` den Rest einfach wegwerfen? Ein Datensatz kann nur halb geschrieben sein, wenn der Absturz während `append` kam, bevor dessen `sync` zurückkehrte. Bis dahin hat niemand von dem Eintrag erfahren: Es ging keine Antwort hinaus, keine Stimme wurde gezählt, denn der Knoten spricht erst nach `append`. Ihn zu verwerfen ist dasselbe, als wäre der Absturz einen Moment früher gekommen. Der Host meldet beim Start, wie viele Bytes abgeschnitten wurden.

Ein Detail beim Anlegen: `open_log` schreibt eine neue Log-Datei mit `replace_file`, mit dem Kopf für Index 1 und dem `fsync` des Verzeichnisses. So gibt es nie ein Log ohne Kopf, und eine neue Log-Datei kann nach einem Stromausfall nicht samt den Einträgen verschwinden, die schon mit `fsync` in sie geschrieben waren.

== Die Sperre

Zwei Server auf demselben Verzeichnis würden sich gegenseitig das Log zerstören, etwa wenn ein Skript einen Server versehentlich zweimal startet. `file_storage` nimmt deshalb beim Öffnen eine exklusive `flock`-Sperre auf `lock`; hält sie schon jemand, wirft der Konstruktor:

#auszug("src/storage/file_storage.cpp", "file open_locked(const std::filesystem::path& directory) {")

Die Sperre hängt am offenen Deskriptor und verschwindet mit dem Prozess, auch nach `kill -9`. Ein abgestürzter Server blockiert seinen Nachfolger also nicht.

== Anhalten statt raten

Schlägt ein `write` oder `fsync` fehl, wirft `file` eine Exception, die den Server beendet (@kap-architektur). Nach fsyncgate ist klar, warum: Nach einem fehlgeschlagenen `fsync` weiß niemand, was auf der Platte steht. Ein Server, der weitermacht, könnte eine Stimme oder einen Eintrag bestätigen, den er beim nächsten Start nicht mehr hat. Ein Server, der anhält, ist für Raft nur ein abgestürzter Server, und damit kommt Raft zurecht.

#entscheidung(
  [Bei jedem Plattenfehler anhalten],
  lage: [Schreiben und `fsync` können fehlschlagen: Platte voll, Hardwarefehler, entferntes Laufwerk.],
  optionen: [Den Fehler melden und weitermachen; den Aufruf wiederholen; den Server beenden.],
  wahl: [Jeder Fehler wirft, die Exception verlässt `io_context::run()`, und `main` beendet den Server.],
  grund: [Weitermachen oder Wiederholen kann Versprechen brechen, die der Knoten schon gegeben hat. Ein beendeter Server dagegen ist ein Absturz, für den Raft gebaut ist. Die anderen Server machen weiter, solange eine Mehrheit läuft.],
  preis: [Ein vorübergehendes Problem, etwa eine volle Platte, beendet den Server, und ein Mensch muss ihn neu starten.],
)

== Was die Dateien nicht schützen

- *Bitfäule.* Ein beschädigter Datensatz mitten im Log ist von einem abgerissenen Ende nicht zu unterscheiden. `load` schneidet deshalb auch dort ab und verwirft alles dahinter, auch Einträge, die der Knoten schon bestätigt hatte. Das kann die Garantien aus @kap-sicherheit verletzen. Ein Torn Write kann nur am Ende stehen; Produktionssysteme wie etcd weigern sich deshalb zu starten, wenn mitten im Log etwas kaputt ist. hammurabi vertraut der Platte bis auf Torn Writes, und das README sagt das.
- *Laufwerke, die bei `fsync` lügen.* Manche Laufwerke bestätigen das Schreiben, bevor die Daten sicher sind. Dagegen hilft keine Software.
- *Ein gelöschtes Verzeichnis.* Ein Server ohne seine Daten ist ein neuer Server, der sich als alter ausgibt (@kap-sicherheit).
- *Ein beschädigter Snapshot.* Die Prüfsumme erkennt ihn, und `load` hält an. Reparieren kann der Server ihn nicht: Die Einträge, die er ersetzt hat, gibt es nur noch auf den anderen Servern.

#fragen(
  [Was übersteht ein Datum nach `write`, aber vor `fsync`: einen Absturz des Prozesses, einen Stromausfall, beides oder nichts?],
  [Warum schreibt `save_hard_state` eine temporäre Datei und benennt sie um, statt `hard_state` direkt zu überschreiben? Wozu dient das `fsync` des Verzeichnisses?],
  [Warum wirft `load` bei einer kaputten `hard_state`, schneidet aber bei einem kaputten Datensatz am Ende des Logs einfach ab?],
  [Warum ist es sicher, ein abgerissenes Ende des Logs zu verwerfen?],
  [Warum ruft `append` `sync` nur einmal für alle Einträge eines Aufrufs?],
  [Was lehrt fsyncgate, und wie setzt hammurabi die Lehre um?],
  [Ein Bit kippt in Datensatz 5 von 100. Was passiert beim nächsten Start, und warum ist das gefährlich?],
)
