#import "../vorlage.typ": *
#let node-cpp = "src/raft/node.cpp"
#let sm-cpp = "src/kv/state_machine.cpp"
#let replica-cpp = "src/replica/replica.cpp"

= Snapshots: Das Log begrenzen <kap-snapshots>

Bis hierher wächst das Log ohne Ende. Jeder Befehl bleibt gespeichert, jeder Neustart spielt alle Einträge seit Index 1 noch einmal ab, und ein Follower, der lange weg war, bekommt sie alle. Raft begrenzt das Log mit Snapshots @ongaro2014[§7]. Dieses Kapitel erklärt die Idee und verfolgt sie durch die Schichten von hammurabi: vom Zustand der Zustandsmaschine als Bytes bis zum Kern, der einen Snapshot vor seinem Log hält.

In diesem Stand nehmen die Replicas Snapshots, und die Simulation prüft sie unter Chaos. Nur `file_storage` kann noch keinen Snapshot speichern; bis dahin wirft es eine Exception, und der Server nimmt keine Snapshots.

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
- *Laufende Übertragungen.* Die letzten Zeilen gehören zum Verschicken (@kap-snapshots-senden). Ein Leader beginnt laufende Übertragungen mit dem neuen Snapshot von vorn, und ein Follower verwirft Stücke, die der neue Snapshot schon abdeckt.

Die Speicherschnittstelle bekommt dafür eine Funktion, `save_snapshot`. Ihr Vertrag steht im Kommentar (@kap-sicherheit zeigt die ganze Schnittstelle); `truncate` nimmt weiter absolute Indexe. Die Fassung im Arbeitsspeicher zeigt ihn am einfachsten:

#auszug(node-cpp, "void memory_storage::save_snapshot(const snapshot& s) {")

=== AppendEntries in den Snapshot hinein

Ein Follower kann ein AppendEntries bekommen, dessen `prev_log_index` in seinem Snapshot liegt, etwa eine verspätete Nachricht. Den Term an diesem Index kennt er nicht mehr. Er braucht ihn auch nicht: Die Einträge in seinem Snapshot sind committed, und der Leader hat alle committeten Einträge (Leader Completeness, @kap-sicherheit). Bis zum Ende des Snapshots stimmen die beiden Logs also überein. `handle(append_entries)` braucht dafür drei kleine Änderungen:

#auszug(node-cpp, "// 1. Consistency check", bis: "(index <= snapshot_.last_index || term_at(index) == first_new->term)) {")

- Liegt `prev_log_index` im Snapshot, besteht die Konsistenzprüfung (Zeile #zeile(node-cpp, "(m.prev_log_index >= snapshot_.last_index && term_at(m.prev_log_index) != m.prev_log_term)")).
- Die Schleife überspringt jeden Eintrag, dessen Index im Snapshot liegt, ohne nach seinem Term zu fragen (Zeile #zeile(node-cpp, "(index <= snapshot_.last_index || term_at(index) == first_new->term)) {")).
- Als bestätigt gilt mindestens der Snapshot (Zeile #zeile(node-cpp, "const log_index last_verified =")). Die Antwort meldet deshalb nie weniger als seinen Index als übereinstimmend.

Ein Beispiel: Der Follower hat einen Snapshot bis Index 5 und danach die Einträge 6 und 7. Es kommt ein AppendEntries mit `prev_log_index` = 3 und den Einträgen 4 bis 8. Die Einträge 4 und 5 liegen im Snapshot und werden übersprungen, 6 und 7 hat der Follower mit demselben Term, 8 ist neu. Er hängt 8 an und meldet „bis 8 übereinstimmend“.

Umgekehrt kann ein Leader keine Einträge mehr schicken, die in seinem eigenen Snapshot stecken. Liegt `next_index` eines Followers im Snapshot, kann ihm nur noch der Snapshot selbst helfen. Wie er zum Follower kommt, zeigt @kap-snapshots-senden.

=== Neustart

Beim Start lädt der Knoten den Snapshot mit dem Log und berechnet die CRC-32 des Snapshots, die er zum Verschicken braucht. Alles bis zum Snapshot ist committed und war herausgegeben; `commit_index_` und `handed_out_` beginnen deshalb bei seinem Index:

#auszug(node-cpp, "node::node(config cfg, storage* store)")

Die Zustandsmaschine muss vom Snapshot aus neu aufsetzen. Dafür hat `output` ein neues Feld, `restore`. Es steht vor `committed`, und das ist Teil des Vertrags, wie die Reihenfolge von `committed` und `reads_ready` (@kap-clients-readindex): erst aus dem Snapshot neu aufsetzen, dann die Einträge anwenden, die alle hinter ihm liegen. Ein neu gestarteter Knoten gibt beim ersten `take_output` also den Snapshot heraus und danach nur die Einträge, die auf ihn folgen.

== Den Snapshot verschicken <kap-snapshots-senden>

Einem Follower, der weit zurückliegt, kann ein Leader nach dem Kompaktieren die fehlenden Einträge nicht mehr schicken. Er schickt ihm seinen Snapshot. Raft hat dafür eine dritte Anfrage, *InstallSnapshot* @ongaro2014[§7]: Der Follower ersetzt damit sein Log und setzt seine Zustandsmaschine neu auf.

Ein Snapshot ist meist größer als ein Datagramm. hammurabi schickt ihn deshalb in Stücken von höchstens `max_append_bytes` = 1300 Byte, über dieselben Datagramme wie alle anderen Nachrichten (@abb-install). Mit 59 Byte für Umschlag und feste Felder ist ein Stück höchstens 1359 Byte groß und passt wie jedes AppendEntries in ein Datagramm (@tab-fmt-raft).

#figure(
  sequenz(
    (([Leader, Snapshot bis 10], farbe.leader), ([Follower, Log bis 3], farbe.follower)),
    (
      (von: 0, nach: 1, text: [AppendEntries, `prev_log_index` 11], farbe: farbe.leader),
      (von: 1, nach: 0, text: [nein, mein Log endet bei 3], farbe: farbe.follower),
      (bei: 0, text: [`next_index` 4 liegt im Snapshot], farbe: farbe.leader),
      (von: 0, nach: 1, text: [InstallSnapshot, Versatz 0, 1300 Byte], farbe: farbe.leader),
      (von: 1, nach: 0, text: [habe 1300], farbe: farbe.follower),
      (von: 0, nach: 1, text: [InstallSnapshot, Versatz 1300, 1300 Byte], farbe: farbe.leader, verloren: true),
      (bei: 0, text: [Heartbeat: dasselbe Stück noch einmal], farbe: farbe.leader),
      (von: 0, nach: 1, text: [InstallSnapshot, Versatz 1300, 1300 Byte], farbe: farbe.leader),
      (von: 1, nach: 0, text: [habe 2600], farbe: farbe.follower),
      (von: 0, nach: 1, text: [InstallSnapshot, Versatz 2600, 400 Byte, letztes], farbe: farbe.leader),
      (bei: 1, text: [CRC stimmt: kürzen, speichern, `restore`], farbe: farbe.disk),
      (von: 1, nach: 0, text: [fertig], farbe: farbe.follower),
      (von: 0, nach: 1, text: [AppendEntries, `prev_log_index` 10], farbe: farbe.leader),
    ),
    breite: 6.2,
    zeile: 0.7,
  ),
  caption: [Ein Snapshot von 3000 Byte in drei Stücken. Das zweite geht verloren; der nächste Heartbeat schickt es noch einmal. Nach dem letzten Stück macht der Leader mit den Einträgen hinter dem Snapshot weiter.],
) <abb-install>

#entscheidung(
  [Stücke im Raft-Kern],
  lage: [Ein Snapshot kann viele Kilobyte groß sein, ein Datagramm trägt höchstens 1400 Byte. Die Stücke müssen vollständig und in der richtigen Reihenfolge ankommen, auch wenn UDP sie verliert, verdoppelt oder vertauscht.],
  optionen: [(a) Der Host überträgt den Snapshot über eine eigene TCP-Verbindung, und der Kern bekommt ihn am Ende als Ganzes. (b) Der Kern zerlegt ihn selbst und schickt die Stücke als gewöhnliche Nachrichten, wie es das Paper beschreibt.],
  wahl: [(b): `install_snapshot` trägt ein Stück, `install_snapshot_reply` sagt, wie viel der Follower hat.],
  grund: [Über eine zweite Verbindung trüge der Host einen Teil des Protokolls, und die Simulation sähe ihn nicht. Im Kern prüft die Simulation verlorene, doppelte und vertauschte Stücke wie jede andere Nachricht, und der Host bleibt Leitung (@kap-architektur).],
  preis: [Ein Stück pro Rundreise. Ein Snapshot von 1 MB braucht rund 800 Rundreisen, im lokalen Netz ein Bruchteil einer Sekunde; für die Größen von hammurabi reicht das.],
)

=== Der Leader: ein Stück nach dem anderen

`send_append_entries` prüft zuerst, ob der Follower Einträge braucht, die im Snapshot stecken. Dann schickt es ein Stück des Snapshots statt eines Stapels (Zeile #zeile(node-cpp, "send_snapshot_piece(peer); // the peer needs")). Wo das Stück beginnt, merkt sich der Leader pro Follower in `snapshot_offset`:

#auszug(node-cpp, "void node::send_snapshot_piece(node_id peer) {")

Jedes Stück trägt Index und Term des Snapshots, seinen Versatz, ein Flag `done` für das letzte Stück und die CRC-32 des ganzen Snapshots. Die CRC berechnet der Knoten nur einmal, wenn ein Snapshot entsteht, geladen oder installiert wird, und hält sie in `snapshot_crc_`.

Wie bei AppendEntries ist pro Follower immer nur ein Stück unterwegs. Die Antwort sagt, wie viele Bytes der Follower hat:

#auszug(node-cpp, "void node::handle(node_id from, const install_snapshot_reply& m) {")

- *Zu einem anderen Snapshot*, oder von einem Follower, der schon weiter ist: Die Antwort zählt nur für die Runde von ReadIndex (@kap-clients-readindex). Auch eine Antwort auf ein Stück beweist, dass der Follower den Leader dieses Terms anerkennt.
- *`done`* heißt: Der Follower hat den Snapshot installiert oder braucht ihn nicht. Sein Log stimmt bis zum Index des Snapshots mit dem des Leaders überein, wie nach einem erfolgreichen AppendEntries. Die Einträge danach gehen sofort hinaus.
- *Sonst* nennt die Antwort den Versatz, ab dem der Follower das nächste Stück erwartet. Nur ein neuer Versatz löst sofort ein Stück aus; eine doppelte Antwort tut nichts. Geht ein Stück oder seine Antwort verloren, schickt der nächste Heartbeat das Stück noch einmal, denn `broadcast_append_entries` landet für diesen Follower wieder in `send_snapshot_piece`.

Kompaktiert der Leader mitten in einer Übertragung noch einmal, beginnen alle Übertragungen von vorn: `compact` leert `snapshot_offset`. Den alten Snapshot gibt es nicht mehr, und Antworten zu ihm zählen nur noch für die Runde.

=== Der Follower: sammeln, prüfen, installieren

Ein Stück nimmt der Follower an wie ein AppendEntries: Es kommt vom Leader dieses Terms, also wird er Follower und setzt seinen Wahl-Timer zurück. Dann entscheidet er in drei Stufen:

#auszug(node-cpp, "void node::handle(node_id from, const install_snapshot& m) {")

+ *Schon da?* Hat der Follower den letzten Eintrag des Snapshots mit demselben Term, oder liegt dessen Index in seinem eigenen Snapshot, braucht er nichts (`has_entry`). Nach Log Matching stimmt sein Log bis dahin mit dem des Leaders überein. Er antwortet sofort „fertig“ und behält sein Log, auch die Einträge danach; ob die passen, klärt das nächste AppendEntries.
+ *Sammeln.* Ein Stück wird nur angehängt, wenn es genau dort beginnt, wo die gesammelten Bytes enden. Jedes andere beantwortet der Follower mit dem Stand, den er hat, und der Leader macht dort weiter. So heilen verlorene, doppelte und vertauschte Stücke, ohne dass der Follower einen eigenen Zeitgeber bräuchte.
+ *Prüfen.* Nach dem letzten Stück vergleicht er die CRC-32 der gesammelten Bytes mit der angekündigten. Passt sie nicht, wirft er alles weg und antwortet mit Versatz 0. Die Prüfsumme von UDP hat nur 16 Bit, und ein Snapshot besteht aus vielen Datagrammen; ein unbemerkt falsches Byte gäbe diesem Server still einen anderen Zustand.

Welcher Snapshot gerade gesammelt wird, erkennt der Follower an Index, Term und CRC; das erste Stück eines anderen Snapshots beginnt die Sammlung neu. Die Sammlung in `incoming_` ist flüchtig und übersteht einen Wechsel des Terms. Der Zustand ist kanonisch (@kap-snapshots-zustand), also schreiben alle Server für denselben Index dieselben Bytes, und ein neuer Leader kann dort weitermachen, wo sein Vorgänger aufgehört hat.

Dann installiert der Follower:

#auszug(node-cpp, "void node::install(snapshot s) {")

Die Reihenfolge ist wieder Absicht. Den letzten Eintrag des Snapshots hat der Follower nicht; alle Einträge nach diesem Index hängen also an einem anderen Vorgänger, sie gehören zu einer anderen Geschichte. Sie gehen zuerst, und erst dann wird der Snapshot gespeichert. Umgekehrt könnte ein Absturz dazwischen den Snapshot zurücklassen und dahinter Einträge, die an einen anderen Vorgänger angehängt wurden. Das verletzte Log Matching. So bleibt schlimmstenfalls ein kürzeres Log, und was fehlt, war nie committed. Schließlich springen `commit_index_` und `handed_out_` auf den Index des Snapshots, und `out_.restore` gibt ihn an die Zustandsmaschine.

== Snapshots in der Replica <kap-snapshots-replica>

Der Kern kann kompaktieren, aber er weiß nicht, wann. Den Zustand, den ein Snapshot festhält, kennt nur die Zustandsmaschine, und die gehört der Replica. Deshalb entscheidet die Replica, nach einer einfachen Regel: Sind seit dem letzten Snapshot `snapshot_every` Einträge angewendet, nimmt sie den nächsten. Der Wert kommt über den Konstruktor; 0 heißt „nie“ und ist die Voreinstellung.

#auszug(replica-cpp, "if (snapshot_every_ > 0 && !raft_out.committed.empty()) {")

Der Ort im Code ist nicht beliebig. Die Bytes von `machine_.snapshot()` müssen zu genau einem Index passen. Direkt nach der Schleife über die committeten Einträge tun sie das: Die Zustandsmaschine hat alles bis zum letzten herausgegebenen Eintrag angewendet und nichts darüber hinaus, und genau diesen Index bekommt `compact`. Bringt eine Ausgabe viele Einträge auf einmal, deckt der Snapshot sie alle ab. Zwei Snapshots liegen also mindestens `snapshot_every` Einträge auseinander, manchmal mehr. No-ops zählen mit: Sie ändern den Zustand nicht, belegen aber einen Index.

In die andere Richtung bringt die Ausgabe des Knotens manchmal einen Snapshot mit, in `restore`: nach einem Neustart und nach einer Installation. Die Replica baut ihre Zustandsmaschine dann neu, bevor sie die committeten Einträge derselben Ausgabe anwendet. Die liegen alle hinter dem Snapshot; so verspricht es der Knoten.

#auszug(replica-cpp, "if (raft_out.restore) {")

- *Korruption.* Lassen sich die Bytes nicht lesen, wirft die Replica. Nur `snapshot()` schreibt sie, und die CRC hat die Übertragung geprüft. Ein Fehler hier ist also ein Schaden, wie ein Log-Eintrag, der kein Befehl ist.
- *Wartende Clients.* Wartet ein Client auf einen Index, den der Snapshot abdeckt, erfährt die Replica nie, welcher Eintrag dort stand: Einträge im Snapshot gibt der Knoten nicht einzeln heraus. Der Client bekommt eine Umleitung zum Leader, und seine Wiederholung ist dank Session sicher. Stand sein Befehl im Snapshot, antwortet der Leader mit dem gespeicherten Ergebnis; sonst führt er ihn aus.

In der Praxis ist ein Knoten, der einen Snapshot installiert, schon Follower, und die Prüfung am Ende von `take_output` schickte den Client ohnehin weiter (@kap-replica). Die Schleife macht die Replica davon unabhängig, in welchen Abständen der Host `take_output` ruft.

Der Host baut die Replica noch ohne `snapshot_every` und nimmt damit nie einen Snapshot, denn `file_storage` kann ihn noch nicht speichern.

== Snapshots in der Simulation <kap-snapshots-sim>

In der Simulation (@kap-tests) bekommt jede Replica ihre Einstellungen aus `cluster_options`: `snapshot_every` und `max_append_bytes`. Drei Stellen mussten kompaktierte Logs verstehen lernen. Der Invariantenprüfer sieht jedes Log dafür als `log_view`: Index und Term des Snapshots, dann die Einträge danach.

- *Log Matching* vergleicht nur die Indizes, die beide Logs noch haben. Darunter war alles committed, und das deckt State Machine Safety ab.
- *Leader Completeness* überspringt, was ein neuer Leader kompaktiert hat. Am Index seines Snapshots vergleicht der Prüfer wenigstens den Term, den der Snapshot sich merkt.
- *`caught_up`*, die Bedingung „alle haben alles“, vergleicht `last_log_index()` statt der Länge von `log()`.

Die Chaos-Tests ziehen beide Einstellungen aus dem Seed:

#auszug("tests/sim/sim_tests.cpp", "// The options of a chaos run, from its seed:", bis: ("hammurabi::sim::cluster_options chaos_options(std::uint64_t seed) {", "}"))

Die kleinen Stücke sind nötig, weil die Zustände dieser Tests klein sind, ein paar hundert Byte. Mit Stücken von 1300 Byte ginge jeder Snapshot in einem Stück, und das Sammeln über mehrere Stücke käme unter Chaos nie vor. Nachgezählt für die Standard-Seeds: Von 90 Chaos-Läufen nehmen 57 Snapshots. In 34 davon schickt ein Leader mindestens einen an einen Follower, und in 5 Läufen des Linearisierbarkeits-Tests geht ein Snapshot in mehreren Stücken.

Dazu kommen zwei gezielte Tests mit einem Snapshot alle 5 Einträge:

- *Ein Follower holt über InstallSnapshot auf.* Er stürzt ab, die anderen beiden schreiben weiter, und der Leader kompaktiert über das Log-Ende des Followers hinaus; das prüft der Test, bevor er weitermacht. Nach dem Neustart kann nur der Snapshot den Follower einholen. Am Ende sind alle Zustandsmaschinen gleich.
- *Alle starten aus ihren Snapshots neu.* Nach dem Neustart aller drei Knoten sind Daten und Sessions dieselben wie vorher.

Ob diese Tests Fehler in der Replica finden, ist ausprobiert (@kap-tests): Ignoriert die Replica `restore`, oder bekommt ein Snapshot den Zustand von vor den eben angewendeten Einträgen, schlagen beide gezielten Tests bei jedem Seed fehl und der Linearisierbarkeits-Test bei 5 beziehungsweise 6 von 20 Seeds.

#fragen(
  [Warum darf jeder Server selbst entscheiden, wann er kompaktiert, ohne sich mit den anderen abzusprechen?],
  [Was ändert ein Snapshot an der Index-Rechnung des Logs? Warum muss er sich den Term seines letzten Eintrags merken?],
  [Warum gehören die Sessions in den Snapshot? Was ginge schief, wenn sie fehlten?],
  [Warum lehnt `restore` Schlüssel ab, die nicht aufsteigend kommen, obwohl die `std::map` sie beim Einfügen ohnehin sortieren würde?],
  [Ein Follower mit einem Snapshot bis Index 5 bekommt ein AppendEntries mit `prev_log_index` = 3. Warum darf er es annehmen, ohne den Term an Index 3 zu kennen?],
  [Warum speichert `compact` den Snapshot, bevor es Einträge verwirft, und nicht umgekehrt?],
  [Warum schickt der Leader das nächste Stück nur, wenn eine Antwort einen neuen Versatz meldet, und nicht auf jede Antwort hin?],
  [Ein Follower hat 1300 Byte eines Snapshots gesammelt, dann wird ein anderer Server Leader und schickt Stücke desselben Snapshots. Warum darf der Follower seine 1300 Byte behalten?],
  [Warum löscht `install` die Einträge hinter dem Snapshot, bevor es ihn speichert, während `compact` es umgekehrt macht?],
  [Ein Follower hat den letzten Eintrag des Snapshots in seinem Log. Warum antwortet er „fertig“, ohne den Snapshot zu installieren, und was wird aus seinen Einträgen danach?],
  [Warum entscheidet die Replica, wann ein Snapshot entsteht, und nicht der Raft-Knoten? Warum steht der Aufruf direkt nach der Schleife über die committeten Einträge?],
  [Ein Client wartet auf Index 7. Die nächste Ausgabe des Knotens bringt einen Snapshot bis Index 9. Was bekommt der Client, und warum ist das sicher?],
  [Warum setzen die Chaos-Tests `max_append_bytes` für die Hälfte der Seeds auf 100?],
)
