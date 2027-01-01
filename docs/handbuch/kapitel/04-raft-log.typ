#import "../vorlage.typ": *
#let node-cpp = "src/raft/node.cpp"

= Raft II: Das Log und seine Replikation <kap-log>

Ein Leader ist gewählt. Jetzt nimmt er Befehle an und sorgt dafür, dass alle Server dasselbe Log bekommen, auch wenn Nachrichten verloren gehen, Server abstürzen und frühere Leader Spuren hinterlassen haben. Dieses Kapitel beschreibt, wie.

== Das Log

Das Log ist eine Folge von Einträgen. Jeder Eintrag hat einen *Index*, seine Position, und einen *Term*: den Term, in dem ein Leader ihn erzeugt hat. Dazu kommt der Befehl für die Zustandsmaschine. In hammurabi gibt es drei Arten von Einträgen: Befehle, leere Einträge (No-ops), die ein neuer Leader schreibt (@kap-log-commit), und Konfigurationen, die sagen, wer zum Cluster gehört (@kap-mitglieder).

#auszug("include/hammurabi/raft/types.h", "using node_id", zeilen: 3)

#auszug("include/hammurabi/raft/types.h", "enum class entry_kind", bis: ("struct log_entry {", "}"))

Der erste Eintrag hat den Index 1. Index 0 bedeutet „vor dem ersten Eintrag“; sein Term ist per Definition 0. Im Speicher liegt der Eintrag mit Index _i_ an der Stelle `log_[i - 1]`, solange es keinen Snapshot gibt. Ein Snapshot bis Index _s_ verschiebt ihn nach `log_[i - s - 1]` (@kap-snapshots-kern). Die meisten Funktionen rechnen deshalb nicht selbst um, sondern fragen `term_at` und `last_log_index`:

#auszug("src/raft/node.cpp", "term_t node::term_at(log_index index) const {")

Ohne Snapshot sind `snapshot_.last_index` und `snapshot_.last_term` beide 0. Dann liefert `term_at(0)` die 0 von oben, und jeder andere Index kommt aus `log_`.

#figure(
  logbild(
    (
      ([Leader], ((t: 1, c: [x←3]), (t: 1, c: [y←1]), (t: 1, c: [y←9]), (t: 2, c: [x←2]), (t: 3, c: [x←0]),
        (t: 3, c: [y←7]), (t: 3, c: [x←5]), (t: 3, c: [x←4]))),
      ([Follower 1], ((t: 1, c: [x←3]), (t: 1, c: [y←1]), (t: 1, c: [y←9]), (t: 2, c: [x←2]), (t: 3, c: [x←0]))),
      ([Follower 2], ((t: 1, c: [x←3]), (t: 1, c: [y←1]), (t: 1, c: [y←9]), (t: 2, c: [x←2]), (t: 3, c: [x←0]),
        (t: 3, c: [y←7]), (t: 3, c: [x←5]), (t: 3, c: [x←4]))),
      ([Follower 3], ((t: 1, c: [x←3]), (t: 1, c: [y←1]))),
      ([Follower 4], ((t: 1, c: [x←3]), (t: 1, c: [y←1]), (t: 1, c: [y←9]), (t: 2, c: [x←2]), (t: 3, c: [x←0]),
        (t: 3, c: [y←7]), (t: 3, c: [x←5]))),
    ),
    commit: 7,
    breite: 0.9,
    links: 1.9,
  ),
  caption: [Logs eines Leaders und seiner vier Follower @ongaro2014[Fig. 6]. Die Zahl oben ist der Term, darunter der Befehl. Die Einträge bis Index 7 liegen auf drei von fünf Servern, einer Mehrheit, und sind committed. Follower 3 ist weit zurück, das bremst niemanden.],
) <abb-logs>

== Der Normalbetrieb

Ein Befehl durchläuft fünf Stationen:

+ Ein Client schickt dem Leader einen Befehl.
+ Der Leader hängt ihn als neuen Eintrag an sein Log an, schreibt ihn auf die Platte und schickt AppendEntries an alle Follower.
+ Jeder Follower prüft, ob das AppendEntries zu seinem Log passt, hängt die neuen Einträge an, schreibt sie auf die Platte und antwortet.
+ Hat eine Mehrheit den Eintrag gespeichert, ist er *committed*. Der Leader wendet ihn auf seine Zustandsmaschine an und antwortet dem Client.
+ Mit dem nächsten AppendEntries erfahren die Follower den neuen Commit-Index und wenden den Eintrag ebenfalls an.

Ein langsamer oder abgestürzter Follower hält das nicht auf: Der Leader wartet nur auf eine Mehrheit. Unbestätigte Einträge schickt er mit jedem Heartbeat erneut, bis der Follower sie bestätigt. In hammurabi nimmt `propose` den Befehl als Bytes entgegen; Raft weiß nicht, was darin steht:

#auszug("src/raft/node.cpp", "node::propose(std::vector<std::byte> command) {")

`maybe_advance_commit()` gleich nach dem Anhängen ist wieder für den Cluster aus einem Server da: Er bekommt nie eine Antwort, die den Commit auslösen würde, und ist mit sich allein schon eine Mehrheit.

== Die Konsistenzprüfung

Jedes AppendEntries nennt die Position und den Term des Eintrags, der den neuen Einträgen unmittelbar vorausgeht: `prev_log_index` und `prev_log_term`. Ein Follower nimmt die Einträge nur an, wenn sein eigenes Log an `prev_log_index` einen Eintrag mit dem Term `prev_log_term` hat. Sonst antwortet er „nein“.

Diese kleine Prüfung sichert die wichtigste Eigenschaft der Logs, *Log Matching* @ongaro2014[§5.3]:

+ *Haben zwei Logs an einem Index Einträge mit demselben Term, ist es derselbe Befehl.* Denn ein Leader erzeugt in seinem Term höchstens einen Eintrag pro Index, und ein Eintrag wandert nie an eine andere Position.
+ *Haben zwei Logs an einem Index Einträge mit demselben Term, sind auch alle Einträge davor gleich.* Das folgt durch Induktion aus der Konsistenzprüfung: Ein Follower nimmt einen Eintrag nur an, wenn der Eintrag davor übereinstimmt. Dieser stimmt nur, weil sein Vorgänger übereinstimmte, und so weiter bis zum Anfang.

#merke[Ein Paar (Index, Term) bezeichnet nicht nur einen Eintrag, sondern das ganze Log bis zu diesem Eintrag. Nimmt ein Follower ein AppendEntries an, weiß der Leader: Bis `prev_log_index` plus die neuen Einträge ist das Log des Followers jetzt gleich seinem eigenen.]

== Wenn Logs auseinanderlaufen

Im ruhigen Betrieb besteht jede Konsistenzprüfung. Nach Abstürzen und Leaderwechseln aber können Follower Einträge fehlen oder Einträge haben, die der Leader nicht hat. @abb-figur7 zeigt die Fälle, die das Papier aufzählt.

#figure(
  logbild(
    (
      ([Leader (Term 8)], (1, 1, 1, 4, 4, 5, 5, 6, 6, 6)),
      ([a], (1, 1, 1, 4, 4, 5, 5, 6, 6)),
      ([b], (1, 1, 1, 4)),
      ([c], (1, 1, 1, 4, 4, 5, 5, 6, 6, 6, 6)),
      ([d], (1, 1, 1, 4, 4, 5, 5, 6, 6, 6, 7, 7)),
      ([e], (1, 1, 1, 4, 4, 4, 4)),
      ([f], (1, 1, 1, 2, 2, 2, 3, 3, 3, 3, 3)),
    ),
    hervor: ((3, 11), (4, 11), (4, 12), (5, 6), (5, 7), (6, 4), (6, 5), (6, 6), (6, 7), (6, 8), (6, 9), (6, 10), (6, 11)),
    links: 2.6,
  ),
  caption: [Mögliche Follower-Logs, wenn ein neuer Leader für Term 8 sein Amt antritt @ongaro2014[Fig. 7]. Den Followern a und b fehlen Einträge; c und d haben zusätzliche, nicht committete Einträge; e und f haben beides. Rot umrandet ist, was der Leader überschreiben wird.],
) <abb-figur7>

Wie kommt etwa f zustande? f war Leader in Term 2, hat einige Einträge angehängt und ist abgestürzt, bevor sie committed waren. Nach dem Neustart wurde er Leader in Term 3, hängte wieder einige an und stürzte wieder ab. Keiner dieser Einträge wurde je committed.

Raft löst das radikal: *Das Log des Leaders gilt.* Er sucht für jeden Follower den letzten Index, an dem beide Logs übereinstimmen, lässt den Follower alles danach löschen und schickt ihm seine eigenen Einträge. Dafür führt er für jeden Follower zwei Zahlen:

- `next_index`: der Index des nächsten Eintrags, den er diesem Follower schickt.
- `match_index`: der höchste Index, von dem er *weiß*, dass er beim Follower mit seinem eigenen Log übereinstimmt.

Ein neuer Leader ist optimistisch: Er setzt `next_index` hinter sein letztes Log-Ende und `match_index` auf 0, für jedes Mitglied seiner Konfiguration außer sich selbst. Das erledigt `sync_peers`, das auch später die Tabellen nachführt, wenn sich die Konfiguration ändert (@kap-mitglieder-kern). Dann hängt er den No-op an und schickt allen ein AppendEntries:

#auszug("src/raft/node.cpp", "void node::become_leader() {")

Antwortet ein Follower mit „nein“, setzt der Leader `next_index` zurück und versucht es erneut. Jedes „nein“ geht einen Schritt weiter zurück, bis die Konsistenzprüfung besteht. Ab dann passt das Log, und der Follower bekommt alle fehlenden Einträge.

=== Schneller zurück

Ein Follower, der 1000 Einträge verpasst hat, bräuchte so 1000 Runden. hammurabi kürzt das ab: Jede Antwort trägt `last_log_index`, das Ende des Follower-Logs. Bei einem „nein“ springt der Leader höchstens bis hinter dieses Ende zurück, aber nie unter das, was er schon als übereinstimmend kennt:

#auszug("src/raft/node.cpp", "void node::handle(node_id from, const append_entries_reply& m) {")

Für Follower b aus @abb-figur7 heißt das: Der Leader beginnt mit `next_index` = 11. Das erste „nein“ meldet `last_log_index` = 4, also setzt der Leader `next_index` = min(10, 5) = 5. Das nächste AppendEntries mit `prev_log_index` = 4 und Term 4 passt, und b bekommt alle Einträge ab Index 5. Zwei Runden statt sieben. Bei f hilft der Hinweis nicht, denn sein Log reicht über die Stelle des Konflikts hinaus; hier setzt der Leader `next_index` Schritt für Schritt von 11 auf 4 zurück, in acht Runden. Das Papier beschreibt eine weitere Abkürzung, bei der der Follower den Term des Konflikts mitschickt; hammurabi verzichtet darauf, weil solche Konflikte selten und kurz sind.

Die Zeilen #zeilen(node-cpp, "const auto it = leader->match_index.find(from);", nach: "void node::handle(node_id from, const append_entries_reply& m) {") verwerfen Antworten von Absendern, die nicht zum Cluster gehören. Ein „ja“ zählt nur, wenn es Fortschritt bringt (Zeile #zeile(node-cpp, "if (m.match_index > it->second) {")): Dann wächst `match_index`, und `std::max` in Zeile #zeile(node-cpp, "std::max(leader->next_index[from], m.match_index + 1)") verhindert, dass `next_index` sinkt. Ein altes oder doppeltes „ja“ kann den Leader also nicht zurückwerfen und löst keinen zweiten Stapel aus. Ein „nein“ dagegen setzt `next_index` jedes Mal zurück, nie unter `match_index` + 1, und löst einen Versand aus, auch ein doppeltes. Das kostet höchstens einen überflüssigen Stapel (@tab-netzfehler).

#achtung[Die Zeilen #zeilen(node-cpp, "auto& acked = leader->acked_round[from];", bis: "acked = std::max(acked, m.round);", nach: "void node::handle(node_id from, const append_entries_reply& m) {") werten jede Antwort aus, auch ein „nein“: Sie beweist, dass der Follower den Absender als Leader dieses Terms anerkennt. Das braucht ReadIndex (@kap-clients-readindex).]

== Was der Follower tut

`handle(append_entries)` ist die wichtigste Funktion von Raft. Sie läuft in drei Schritten:

#auszug("src/raft/node.cpp", "void node::handle(node_id from, const append_entries& m) {")

*Zeilen #zeilen(node-cpp, "assert(!std::holds_alternative<leader_state>(role_));", bis: "become_follower(from);", nach: "void node::handle(node_id from, const append_entries& m) {").* Kommt ein AppendEntries im eigenen Term an, gibt es einen Leader, und der eigene Server ist es nicht. Das `assert` hält diese Annahme fest: Zwei Leader im selben Term wären eine Verletzung der Election Safety. `become_follower(from)` merkt sich den Leader, stellt den Election Timer zurück und beendet eine laufende Kandidatur.

*Schritt 1, die Konsistenzprüfung (Zeilen #zeilen(node-cpp, "if (m.prev_log_index > last_log_index()")).* Fehlt der Eintrag an `prev_log_index` oder hat er einen anderen Term, antwortet der Follower „nein“ und nennt sein Log-Ende. Liegt `prev_log_index` in seinem Snapshot, gibt es nichts zu prüfen (@kap-snapshots-kern).

*Schritt 2, überspringen, abschneiden, anhängen (Zeilen #zeile(node-cpp, "auto first_new = m.entries.begin();")–#ende(node-cpp, "if (first_new != m.entries.end()) {")).* Der Follower geht die mitgeschickten Einträge durch und überspringt alle, die er schon hat, auch alle in seinem Snapshot. Beim ersten neuen oder abweichenden hört er auf. Weicht dieser ab, schneidet er sein Log ab dieser Stelle ab. Dann hängt er den Rest an. Beides geht zuerst auf die Platte.

Warum nicht einfach alles nach `prev_log_index` löschen und die neuen Einträge anhängen? Weil Nachrichten sich überholen. Angenommen, der Leader schickt erst M1 mit den Einträgen 5 und 6, dann M2 mit 5 bis 7. M2 kommt zuerst an; der Follower hat jetzt Einträge bis 7 und antwortet „bis 7 übereinstimmend“. Dann kommt M1 verspätet an:

#figure(
  logbild(
    (
      ([nach M2], (2, 2, 2, 2, 3, 3, 3)),
      ([M1 naiv], (2, 2, 2, 2, 3, 3, none)),
      ([M1 richtig], (2, 2, 2, 2, 3, 3, 3)),
    ),
    hervor: ((1, 7),),
    links: 2.0,
  ),
  caption: [Ein verspätetes AppendEntries. Eine naive Umsetzung löscht Eintrag 7, den der Follower schon bestätigt hat und den der Leader vielleicht schon als committed zählt. hammurabi findet die Einträge 5 und 6 schon vor, findet nichts Neues und löscht nichts.],
) <abb-verspaetet>

Die Antwort auf M1 meldet dann „bis 6 übereinstimmend“. Der Leader kennt schon 7 und übergeht die kleinere Zahl (Zeile #zeile(node-cpp, "if (m.match_index > it->second) {")).

*Schritt 3, den Commit übernehmen (Zeilen #zeilen(node-cpp, "const log_index last_verified =", bis: "advance_commit_index(std::min(m.leader_commit, last_verified));")).* Der Follower übernimmt den Commit-Index des Leaders, aber nur bis zum Ende dessen, was diese Nachricht bestätigt hat: `min(leader_commit, last_verified)`. Ein Beispiel zeigt, warum. Der Follower hat noch die Einträge 5 und 6 aus einem alten Term, die der Leader nie hatte. Der Leader schickt, etwa weil die Einträge groß sind, nur einen: `prev_log_index` = 3, einen Eintrag für Index 4 und `leader_commit` = 6. Geprüft ist damit nur das Log bis Index 4. Die alten Einträge 5 und 6 des Followers können andere sein als die des Leaders; sie anzuwenden wäre falsch. min(6, 4) = 4 ist richtig. Ein Snapshot des Followers gilt dagegen immer als bestätigt, denn er enthält nur Committetes (@kap-snapshots-kern).

== Wann ein Eintrag committed ist <kap-log-commit>

Die naheliegende Regel wäre: Ein Eintrag ist committed, sobald eine Mehrheit ihn gespeichert hat. Sie ist *falsch*, jedenfalls für Einträge aus früheren Terms. @abb-figur8 zeigt das berühmte Gegenbeispiel aus dem Papier.

#let fig8(titel, zeilen) = block(width: 100%, align(center)[
  #text(size: 8.5pt, weight: "bold", titel)
  #logbild(zeilen, breite: 0.5, hoehe: 0.42, links: 1.0)
])

#figure(
  stack(
    spacing: 0.8em,
    grid(
      columns: (1fr, 1fr, 1fr),
      fig8([(a) Term 2], (([S1 L], (1, 2)), ([S2], (1, 2)), ([S3], (1,)), ([S4], (1,)), ([S5], (1,)))),
      fig8([(b) Term 3], (([S1 ✝], (1, 2)), ([S2], (1, 2)), ([S3], (1,)), ([S4], (1,)), ([S5 L], (1, 3)))),
      fig8([(c) Term 4], (([S1 L], (1, 2, 4)), ([S2], (1, 2)), ([S3], (1, 2)), ([S4], (1,)), ([S5 ✝], (1, 3)))),
    ),
    block(width: 66%, grid(
      columns: (1fr, 1fr),
      fig8([(d) Term 5: S5 überschreibt], (([S1], (1, 3)), ([S2], (1, 3)), ([S3], (1, 3)), ([S4], (1, 3)), ([S5 L], (1, 3)))),
      fig8([(e) statt (d): S1 repliziert Term 4], (([S1 L], (1, 2, 4)), ([S2], (1, 2, 4)), ([S3], (1, 2, 4)), ([S4], (1,)), ([S5], (1, 3)))),
    )),
  ),
  caption: [Warum ein Leader Einträge aus früheren Terms nicht durch Zählen committen darf @ongaro2014[Fig. 8]. L markiert den Leader, ✝ einen abgestürzten Server.],
) <abb-figur8>

+ *(a)* S1 ist Leader in Term 2 und repliziert den Eintrag an Index 2 nur an S2. Dann stürzt er ab.
+ *(b)* S5 wird Leader in Term 3, mit den Stimmen von S3, S4 und sich selbst. Er schreibt einen anderen Eintrag an Index 2, erreicht niemanden und stürzt ab.
+ *(c)* S1 wird wieder Leader, in Term 4, hängt einen neuen Eintrag an und kopiert seinen alten Eintrag aus Term 2 an S3. Jetzt liegt er auf S1, S2 und S3, einer Mehrheit. Hielte S1 ihn für committed, würde er ihn anwenden und dem Client „ok“ sagen.
+ *(d)* Dann stürzt S1 ab. S5 kann Term 5 gewinnen: Sein letzter Eintrag hat Term 3, der von S2, S3 und S4 nur Term 2 oder 1, also bekommt er ihre Stimmen. Als Leader überschreibt er Index 2 überall mit seinem Eintrag aus Term 3. Der angeblich committete Eintrag ist weg.
+ *(e)* Hat S1 dagegen in Term 4 einen Eintrag *seines eigenen Terms* auf eine Mehrheit gebracht, kann S5 nicht mehr gewinnen: Sein letzter Term 3 ist älter als der Term 4 bei S1, S2 und S3, und ohne eine dieser Stimmen fehlt ihm die Mehrheit.

Daraus folgt die Regel @ongaro2014[§5.4.2]:

#merke[Ein Leader committet durch Zählen nur Einträge *seines eigenen Terms*. Ältere Einträge werden dabei mit committed, denn nach Log Matching ist alles vor einem committeten Eintrag auf denselben Servern gleich.]

Im Code berechnet `maybe_advance_commit` den höchsten Index, den eine Mehrheit hat: Sie sortiert die `match_index`-Werte aller stimmberechtigten Server absteigend, den Leader mit seinem Log-Ende eingeschlossen, wenn er selbst stimmberechtigt ist, und nimmt den Wert an der Stelle `majority() - 1`. Learner zählen nicht mit (@kap-mitglieder-zaehlen). Bei fünf Servern mit den Werten 7, 7, 5, 5, 2 ist das 5: Mindestens drei Server haben Index 5. Committed wird er nur, wenn sein Term der aktuelle ist:

#auszug("src/raft/node.cpp", "void node::maybe_advance_commit() {")

Die Zeilen #zeilen(node-cpp, "auto& leader_now = std::get<leader_state>(role_);") starten Lesezugriffe, die auf den ersten Commit des Terms gewartet haben; sie gehören zu ReadIndex (@kap-clients-readindex).

=== Der No-op zu Beginn jeder Amtszeit

Die Regel hat eine unangenehme Folge: Ein neuer Leader kann Einträge aus früheren Terms erst committen, wenn ein Eintrag seines eigenen Terms committed ist. Schreibt kein Client, bleiben sie liegen, und wartende Clients warten ewig. Deshalb hängt jeder neue Leader sofort einen leeren Eintrag an, den No-op (`become_leader`, Zeilen #zeilen(node-cpp, "const log_entry e{.term = current_term(), .kind = entry_kind::noop};", bis: "append_to_log(std::span{&e, 1});")). Sobald er auf einer Mehrheit liegt, ist er committed und mit ihm alles davor. ReadIndex braucht den No-op aus demselben Grund (@kap-clients-readindex).

=== Anwenden

Committete Einträge gibt der Knoten über `take_output` heraus, in Reihenfolge und jeden genau einmal. `handed_out_` merkt sich, wie weit er schon herausgegeben hat; im Papier heißt das `lastApplied`:

#auszug("src/raft/node.cpp", "output node::take_output() {", bis: "handed_out_ = commit_index_;")

`std::views::zip` läuft dabei über zwei Folgen im Gleichschritt: die Indexe ab `handed_out_ + 1` und die neu committeten Einträge. Der Abzug von `snapshot_.last_index` rechnet einen Index in eine Stelle von `log_` um.

== Bündeln und die Größe eines Datagramms

Ein Datagramm, das größer ist als die Paketgröße des Netzes (bei Ethernet rund 1500 Byte), wird in Fragmente zerlegt, und geht eines verloren, ist das ganze Datagramm verloren. hammurabi hält deshalb jedes AppendEntries unter 1400 Byte: Die Einträge darin dürfen zusammen höchstens `max_append_bytes` = 1300 Byte groß sein, dazu kommen 54 Byte Kopf und feste Felder: 10 Byte Umschlag (Version, Typ, Absender, Empfänger) und 44 Byte für Term, `prev_log_index`, `prev_log_term`, die Anzahl der Einträge, `leader_commit` und die Runde. Das größte AppendEntries hat also 1354 Byte; ein Stück eines Snapshots ist mit 1359 Byte kaum größer (@kap-snapshots-senden).

#auszug("src/raft/node.cpp", "void node::send_append_entries(node_id peer) {")

Der Knoten erzeugt hier keine Bytes; er fragt `encoded_size`, wie groß ein Eintrag kodiert wäre, und überlässt das Kodieren dem Host. Hat der Leader etwas zu schicken, geht mindestens ein Eintrag mit, auch wenn er allein größer ist als das Budget; sonst bliebe ein Follower vor einem übergroßen Eintrag für immer stehen. Neue übergroße Einträge kann es nicht geben: `propose` lehnt sie mit `command_too_large` ab, und die Replica begrenzt Schlüssel und Werte einer Anfrage zusammen auf 1 KiB (@kap-replica). Nach jeder Antwort mit Fortschritt schickt der Leader sofort den nächsten Stapel; ohne das ginge nur ein Stapel pro Heartbeat hinaus, 1300 Byte alle 50 ms. Liegt `next_index` im Snapshot des Leaders, gibt es die Einträge nicht mehr, und er schickt stattdessen ein Stück seines Snapshots (@kap-snapshots-senden).

== Was ein unzuverlässiges Netz anrichten kann

#figure(
  table(
    columns: (1fr, 1.6fr),
    table.header[Was passiert][Warum es harmlos ist],
    [Ein AppendEntries geht verloren.], [Der nächste Heartbeat schickt alles ab `next_index` noch einmal.],
    [Eine Antwort geht verloren.], [Das nächste AppendEntries bringt eine neue Antwort.],
    [Ein AppendEntries kommt doppelt an.], [Die Einträge sind schon da und werden übersprungen. Die Antwort ist dieselbe.],
    [Eine Antwort kommt doppelt an.], [Ein „ja“ ändert nur bei Fortschritt etwas, es geht kein zweiter Stapel hinaus. Ein doppeltes „nein“ setzt `next_index` einen Schritt zu weit zurück; der Follower überspringt dann, was er schon hat.],
    [Ein altes AppendEntries kommt nach einem neueren an.], [Überspringen statt Abschneiden (@abb-verspaetet); die Antwort mit dem kleineren `match_index` ändert nichts.],
    [Eine Nachricht aus einem alten Term kommt an.], [`receive` gibt sie an `reject_stale`, sie ändert keinen Zustand.],
  ),
  caption: [Raft braucht kein zuverlässiges Netz. Jede Antwort sagt, worauf sie sich bezieht, und jede Änderung am Zustand des Leaders ist monoton.],
) <tab-netzfehler>

#fragen(
  [Ein Follower nimmt ein AppendEntries mit `prev_log_index` = 7 und `prev_log_term` = 3 und zwei Einträgen an. Was weiß der Leader danach über das Log des Followers?],
  [Warum darf ein Leader einen Eintrag aus einem früheren Term nicht committen, sobald eine Mehrheit ihn hat? Erkläre es am Szenario aus @abb-figur8.],
  [Wozu schreibt ein neuer Leader einen No-op?],
  [Ein Follower hat ein Log mit den Terms 1, 1, 2, 2, 2, der neue Leader (Term 4) eines mit 1, 1, 3, 3. Welche AppendEntries schickt der Leader, und wie sieht das Log des Followers am Ende aus?],
  [Warum nimmt der Follower `min(leader_commit, last_verified)` als neuen Commit-Index und nicht einfach `leader_commit`?],
  [Warum löscht `handle(append_entries)` nicht einfach alles nach `prev_log_index`, bevor es die neuen Einträge anhängt?],
  [Warum dürfen die Einträge eines AppendEntries zusammen höchstens 1300 Byte groß sein?],
)
