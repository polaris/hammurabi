#import "../vorlage.typ": *
#let node-cpp = "src/raft/node.cpp"
#let sm-cpp = "src/kv/state_machine.cpp"

= Snapshots: Das Log begrenzen <kap-snapshots>

Bis hierher wächst das Log ohne Ende. Jeder Befehl bleibt gespeichert, jeder Neustart spielt alle Einträge seit Index 1 noch einmal ab, und ein Follower, der lange weg war, bekommt sie alle. Raft begrenzt das Log mit Snapshots @ongaro2014[§7]. Dieses Kapitel erklärt die Idee und verfolgt sie durch die Schichten von hammurabi: vom Zustand der Zustandsmaschine als Bytes bis zum Kern, der einen Snapshot vor seinem Log hält.

In diesem Stand kompaktiert erst der Kern. Die Replica ruft `compact` noch nicht auf, und `file_storage` kann noch keinen Snapshot speichern; bis dahin wirft es eine Exception.

== Die Idee

Ein *Snapshot* ist der Zustand der Zustandsmaschine nach einem bestimmten Index, zusammen mit diesem Index und dem Term des Eintrags dort. Er ersetzt alle Einträge bis zu diesem Index. Das nennt man *Kompaktieren*: Wer den Snapshot hat, braucht die Einträge davor nicht mehr, weder für einen Neustart noch für einen Follower, der zurückliegt.

#figure(
  cetz.canvas(length: 1cm, {
    import cetz.draw: *
    let b = 0.85
    let terme = (1, 1, 2, 3, 3, 3, 4, 4, 4)
    let zeile(y, ab) = {
      for (k, t) in terme.enumerate() {
        if k + 1 >= ab {
          rect((k * b, y), (k * b + b - 0.08, y + 0.5), fill: term-farbe(t), stroke: 0.5pt + luma(120))
          content((k * b + (b - 0.08) / 2, y + 0.25), text(size: 8pt, str(t)))
          content((k * b + (b - 0.08) / 2, y + 0.55), anchor: "south", text(size: 6.5pt, fill: luma(110), str(k + 1)))
        }
      }
    }
    content((-0.25, 0.25), anchor: "east", text(size: 8pt)[vorher])
    zeile(0, 1)
    content((-0.25, -1.05), anchor: "east", text(size: 8pt)[nachher])
    rect((0, -1.3), (6 * b - 0.08, -0.8), fill: hell(farbe.disk), stroke: 0.6pt + farbe.disk)
    content((3 * b - 0.04, -1.05), text(size: 7.5pt)[#show raw: set text(size: 7pt); `snapshot_`: Zustand nach Index 6 (Term 3)])
    zeile(-1.3, 7)
    content((9 * b + 0.15, -1.62), anchor: "west", text(size: 6.5pt, fill: luma(90))[#show raw: set text(size: 6.5pt); Stelle in `log_`])
    for k in range(3) {
      content(((6 + k) * b + (b - 0.08) / 2, -1.62), text(size: 6.5pt, fill: luma(90), str(k)))
    }
  }),
  caption: [Ein Snapshot ersetzt die Einträge 1 bis 6. Er merkt sich Index 6 und Term 3, damit die Konsistenzprüfung für Index 7 weiter funktioniert. Im Speicher liegt Index 7 danach in `log_[0]`.],
) <abb-snapshot>

Drei Beobachtungen machen das einfacher, als es klingt:

- *Nur Committetes.* Ein Snapshot enthält nur committete Einträge, und die ändern sich auf keinem Server mehr (@kap-sicherheit). Deshalb entscheidet jeder Server selbst, wann er kompaktiert. Niemand muss sich mit anderen absprechen, und verschiedene Server dürfen verschieden weit kompaktiert haben.
- *Index und Term bleiben.* Der Snapshot merkt sich Index und Term seines letzten Eintrags. Die Konsistenzprüfung für den ersten Eintrag danach braucht genau diese beiden Werte, und eine Wahl vergleicht mit ihnen, wie aktuell ein Log ist, wenn hinter dem Snapshot nichts mehr steht.
- *Der Kern versteht den Inhalt nicht.* Einen Snapshot schreiben und lesen kann nur die Zustandsmaschine. Der Kern bekommt ihn als Bytes, speichert ihn und gibt ihn zurück, so wie er auch Befehle nur als Bytes kennt.

#entscheidung(
  [Bytes für den Kern],
  lage: [Den Zustand kennt nur `kv::state_machine`, das Log nur der Kern. Jemand muss entscheiden, wann ein Snapshot entsteht, und jemand muss ihn speichern.],
  optionen: [(a) Der Kern ruft die Zustandsmaschine über eine Schnittstelle, wann immer er kompaktieren will. (b) Die Schicht darüber nimmt den Snapshot und gibt ihn dem Kern als Bytes; der Kern speichert ihn und gibt ihn heraus, wenn die Zustandsmaschine neu aufsetzen muss.],
  wahl: [(b): `node::compact(up_to, state)` nimmt die Bytes, `output::restore` gibt sie heraus.],
  grund: [Der Kern bleibt ohne Abhängigkeit von `kv` und ohne Rückruf, also sans-I/O wie bisher (@kap-architektur). Tests des Kerns geben beliebige Bytes hinein. Die Schicht darüber sieht ohnehin, was angewendet ist, und kann deshalb den richtigen Index nennen.],
  preis: [Der Kern hält die Bytes im Speicher, und die Zustandsmaschine hält ihren Zustand: Er liegt zweimal vor. Für die Größen, um die es in hammurabi geht, ist das in Ordnung.],
)

== Der Zustand als Bytes <kap-snapshots-zustand>

`state_machine::snapshot()` schreibt die Daten und die Sessions in ein eigenes Format (@tab-fmt-zustand). `state_machine::restore()` baut daraus eine neue Zustandsmaschine.

Die Sessions gehören dazu, denn von ihnen hängt ab, was ein Befehl bewirkt: ob er ausgeführt wird, ob er als Wiederholung die gemerkte Antwort bekommt oder ob seine Session unbekannt ist (@kap-clients). Ein Server, der ohne Sessions aus einem Snapshot neu aufsetzte, lehnte die nächste Anfrage jedes angemeldeten Clients mit `session_expired` ab, während die Server, die alle Einträge selbst angewendet haben, sie ausführen. Dieselben Einträge hätten verschiedene Wirkungen, und die Zustände der Server liefen auseinander. Aus demselben Grund kommt der Zeitpunkt der letzten Nutzung mit: Nach ihm wählt die Zustandsmaschine aus, welche Session sie verdrängt, und eine geladene Zustandsmaschine muss dieselbe verdrängen wie das Original.

Das Format ist *kanonisch*: Schlüssel und Client-Ids stehen aufsteigend, in der Reihenfolge der `std::map`, in der sie liegen. Zwei Server mit gleichem Zustand schreiben deshalb dieselben Bytes. `restore` nimmt umgekehrt nur an, was `snapshot()` schreibt:

#auszug(sm-cpp, "for (std::uint32_t i = 0; i < keys; ++i) {")

Ein Schlüssel, der nicht größer ist als der vorige, wird abgelehnt, ebenso eine Client-Id 0 (sie bedeutet „keine Session“), ein unbekannter Status und mehr Sessions, als die Zustandsmaschine halten darf. Die Anzahlen am Anfang prüft `restore` gegen die Bytes, die noch übrig sind, bevor es eine Schleife beginnt (Zeile #zeile(sm-cpp, "if (keys > r.remaining() / min_encoded_key_size) {")), wie die Decoder der Nachrichten (@kap-replica). So gibt es zu jedem Zustand genau eine Schreibweise, und der Fuzzer kann streng prüfen: Was `restore` annimmt, muss `snapshot()` Byte für Byte gleich zurückschreiben (@kap-tests).

== Ein Snapshot vor dem Log <kap-snapshots-kern>

Im Kern ist ein Snapshot ein kleiner Datentyp:

#auszug("include/hammurabi/raft/types.h", "struct snapshot {")

`last_index` 0 heißt „kein Snapshot“. Dann ist auch `last_term` 0, und alles verhält sich wie zuvor. Der Knoten hält den Snapshot in `snapshot_` und dahinter in `log_` nur noch die Einträge danach. Dasselbe gilt für `persistent_state`, den die Speicherschnittstelle beim Start liefert: ein Snapshot und das Log dahinter.

=== Rechnen mit dem Versatz

Mit einem Snapshot bis Index $s$ liegt der Eintrag mit Index $i$ an der Stelle `log_[i - s - 1]`, und der letzte Eintrag hat den Index $s$ + `log_.size()`. Die Umrechnung steht an wenigen Stellen: in `term_at`, beim Kürzen des Logs, beim Herausschneiden eines Stapels für AppendEntries und bei der Ausgabe committeter Einträge. Alle anderen Funktionen fragen `term_at` und `last_log_index`:

#auszug(node-cpp, "term_t node::term_at(log_index index) const {")

An der Grenze antwortet der Snapshot selbst. Unter ihr gibt es keine Terms mehr. Eine Frage danach wäre ein Programmierfehler, und das `assert` fängt ihn. Aus demselben Grund gilt jetzt eine Kette von vier Zählern: `snapshot_.last_index` ≤ `handed_out_` ≤ `commit_index_` ≤ `last_log_index()`. Der Snapshot enthält nur, was schon herausgegeben und damit angewendet ist.

=== Kompaktieren

`compact` ersetzt den Anfang des Logs:

#auszug(node-cpp, "void node::compact(log_index up_to, std::vector<std::byte> state) {")

- *Nur Herausgegebenes.* `up_to` darf höchstens `handed_out_` sein. Die Bytes in `state` sind der Zustand, nachdem die Zustandsmaschine alle Einträge bis `up_to` angewendet hat, und angewendet hat sie nur, was der Knoten herausgegeben hat. Damit ist auch alles committed, was der Snapshot ersetzt.
- *Erst die Platte, dann der Speicher.* `save_snapshot` speichert den Snapshot sicher und verwirft erst danach die Einträge, die er ersetzt. Stürzt der Server dazwischen ab, findet er beim Start beides: den Snapshot und davor noch alte Einträge, die er überspringt. Verwürfe er die Einträge zuerst, fehlten nach einem Absturz committete Einträge, und kein Snapshot ersetzte sie.

Die Speicherschnittstelle bekommt dafür eine Funktion, `save_snapshot`. Ihr Vertrag steht im Kommentar (@kap-sicherheit zeigt die ganze Schnittstelle); `truncate` nimmt weiter absolute Indexe. Die Fassung im Arbeitsspeicher zeigt ihn am einfachsten:

#auszug(node-cpp, "void memory_storage::save_snapshot(const snapshot& s) {")

=== AppendEntries in den Snapshot hinein

Ein Follower kann ein AppendEntries bekommen, dessen `prev_log_index` in seinem Snapshot liegt, etwa eine verspätete Nachricht. Den Term an diesem Index kennt er nicht mehr. Er braucht ihn auch nicht: Die Einträge in seinem Snapshot sind committed, und der Leader hat alle committeten Einträge (Leader Completeness, @kap-sicherheit). Bis zum Ende des Snapshots stimmen die beiden Logs also überein. `handle(append_entries)` braucht dafür drei kleine Änderungen:

#auszug(node-cpp, "// 1. Consistency check", bis: "(index <= snapshot_.last_index || term_at(index) == first_new->term)) {")

- Liegt `prev_log_index` im Snapshot, besteht die Konsistenzprüfung (Zeile #zeile(node-cpp, "(m.prev_log_index >= snapshot_.last_index && term_at(m.prev_log_index) != m.prev_log_term)")).
- Die Schleife überspringt jeden Eintrag, dessen Index im Snapshot liegt, ohne nach seinem Term zu fragen (Zeile #zeile(node-cpp, "(index <= snapshot_.last_index || term_at(index) == first_new->term)) {")).
- Als bestätigt gilt mindestens der Snapshot (Zeile #zeile(node-cpp, "const log_index last_verified =")). Die Antwort meldet deshalb nie weniger als seinen Index als übereinstimmend.

Ein Beispiel: Der Follower hat einen Snapshot bis Index 5 und danach die Einträge 6 und 7. Es kommt ein AppendEntries mit `prev_log_index` = 3 und den Einträgen 4 bis 8. Die Einträge 4 und 5 liegen im Snapshot und werden übersprungen, 6 und 7 hat der Follower mit demselben Term, 8 ist neu. Er hängt 8 an und meldet „bis 8 übereinstimmend“.

Umgekehrt kann ein Leader keine Einträge mehr schicken, die in seinem eigenen Snapshot stecken. Liegt `next_index` eines Followers im Snapshot, schickt `send_append_entries` nichts: Diesem Follower kann nur noch der Snapshot selbst helfen.

=== Neustart

Beim Start lädt der Knoten den Snapshot mit dem Log. Alles bis zum Snapshot ist committed und war herausgegeben; `commit_index_` und `handed_out_` beginnen deshalb bei seinem Index:

#auszug(node-cpp, "node::node(config cfg, storage* store)")

Die Zustandsmaschine muss vom Snapshot aus neu aufsetzen. Dafür hat `output` ein neues Feld, `restore`. Es steht vor `committed`, und das ist Teil des Vertrags, wie die Reihenfolge von `committed` und `reads_ready` (@kap-clients-readindex): erst aus dem Snapshot neu aufsetzen, dann die Einträge anwenden, die alle hinter ihm liegen. Ein neu gestarteter Knoten gibt beim ersten `take_output` also den Snapshot heraus und danach nur die Einträge, die auf ihn folgen.

#fragen(
  [Warum darf jeder Server selbst entscheiden, wann er kompaktiert, ohne sich mit den anderen abzusprechen?],
  [Was ändert ein Snapshot an der Index-Rechnung des Logs? Warum muss er sich den Term seines letzten Eintrags merken?],
  [Warum gehören die Sessions in den Snapshot? Was ginge schief, wenn sie fehlten?],
  [Warum lehnt `restore` Schlüssel ab, die nicht aufsteigend kommen, obwohl die `std::map` sie beim Einfügen ohnehin sortieren würde?],
  [Ein Follower mit einem Snapshot bis Index 5 bekommt ein AppendEntries mit `prev_log_index` = 3. Warum darf er es annehmen, ohne den Term an Index 3 zu kennen?],
  [Warum speichert `compact` den Snapshot, bevor es Einträge verwirft, und nicht umgekehrt?],
)
