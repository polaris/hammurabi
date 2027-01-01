#import "../vorlage.typ": *
#let state-machine-cpp = "src/kv/state_machine.cpp"

= Clients: Sessions und linearisierbares Lesen <kap-clients>

Raft sorgt dafür, dass alle Server dasselbe Log haben. Für die Clients ist das notwendig, aber nicht genug. Zwei Dinge können trotzdem schiefgehen: Ein Client, der nach einem Ausfall seine Anfrage wiederholt, kann einen Befehl zweimal ausführen lassen. Und ein Server, der sich noch für den Leader hält, kann einen veralteten Wert liefern. Dieses Kapitel klärt zuerst, was „richtig“ für einen Client bedeutet, und zeigt dann die beiden Mechanismen, mit denen hammurabi es erreicht: Sessions für Schreibzugriffe und ReadIndex für Lesezugriffe.

== Was „richtig“ heißt: Linearisierbarkeit

hammurabi verspricht *Linearisierbarkeit* @herlihy1990. Jede Operation dauert eine Weile: Sie beginnt, wenn der Client sie abschickt, und endet, wenn er die Antwort bekommt. Linearisierbar heißt:

+ Jede Operation wirkt so, als geschähe sie in einem einzigen Augenblick irgendwo zwischen ihrem Beginn und ihrem Ende, dem *Linearisierungspunkt*.
+ Die Ergebnisse aller Operationen passen zu einer Ausführung nacheinander, in der Reihenfolge dieser Punkte.

Daraus folgt die Regel, auf die es in der Praxis ankommt:

#merke[Hat ein Client die Antwort „ok“ bekommen, sieht jede Operation, die *danach* beginnt, diesen Schreibzugriff. Für das System sieht es aus, als gäbe es nur einen einzigen Server.]


#figure(
  zeitachse(16, 0.58, (
    (wer: [Client 1], von: 0, bis: 10, text: [`put x 1` → ok], punkte: (6,)),
    (wer: [Client 2], von: 2, bis: 5, text: [`get x` → alt oder 1]),
    (wer: [Client 3], von: 12, bis: 14, text: [`get x` → 1], punkte: (13,)),
  ), marken: (0, 2, 5, 10, 12, 14)),
  caption: [Operationen als Zeitintervalle. Das `get` von Client 2 überlappt das `put`; es darf den alten Wert oder 1 liefern, je nachdem, ob sein Punkt vor oder nach dem des `put` liegt. Das `get` von Client 3 beginnt erst, nachdem das `put` beendet ist; es muss 1 liefern. Die Punkte zeigen eine mögliche Wahl der Linearisierungspunkte.],
) <abb-linear>

Zwei Eigenschaften machen Linearisierbarkeit handlich. Sie ist *lokal*: Ein System ist genau dann linearisierbar, wenn es für jeden Schlüssel einzeln linearisierbar ist @herlihy1990. Der Prüfer in den Tests nutzt das und prüft jeden Schlüssel für sich (@kap-tests). Und eine Operation *ohne Antwort*, etwa weil der Client aufgegeben hat, darf gewirkt haben oder nicht. Der Prüfer darf sich das Passende aussuchen; dass er das darf, ist keine Schwäche, sondern die genaue Bedeutung von „unbekannt“.

== Doppelt ausgeführt

Ein Client weiß nicht immer, ob seine Anfrage ausgeführt wurde. Bleibt die Antwort aus, kann die Anfrage verloren gegangen sein, oder die Antwort. Wiederholt er sie, entsteht ein neues Problem. Das Beispiel mit `cas` (compare and swap: „setze `konto` auf 50, aber nur, wenn es gerade 100 ist“):

#figure(
  sequenz(
    (([Client], farbe.client), ([A], farbe.leader), ([B], farbe.follower)),
    (
      (von: 0, nach: 1, text: [`cas konto 100 → 50`], farbe: farbe.client),
      (bei: 1, text: [committed, angewendet: `konto` = 50], farbe: farbe.disk),
      (von: 1, nach: 0, text: [ok], verloren: true),
      (bei: 1, text: [Absturz], farbe: farbe.fehler),
      (bei: 0, text: [Timeout: noch einmal], farbe: farbe.client),
      (von: 0, nach: 2, text: [`cas konto 100 → 50`], farbe: farbe.client),
      (bei: 2, text: [neuer Leader: angewendet, `konto` ist 50, nicht 100], farbe: farbe.fehler),
      (von: 2, nach: 0, text: [cas fehlgeschlagen]),
    ),
    breite: 3.6,
  ),
  caption: [Eine Wiederholung ohne Sessions. Die erste Ausführung hat gewirkt, die Antwort ging verloren. Die zweite schlägt fehl, und der Client erfährt das Gegenteil dessen, was geschehen ist.],
) <abb-cas-doppelt>

Bei `put` ist der Fehler leiser. Client 1 schreibt `x = 1`; der Eintrag wird committed, die Antwort geht verloren. Client 3 liest `x` und bekommt 1. Dann schreibt Client 2 `x = 2` und bekommt „ok“. Jetzt wiederholt Client 1 sein `put`, und es wird ein zweites Mal ausgeführt. Liest Client 3 noch einmal, bekommt er wieder 1 (@abb-put-doppelt).

#figure(
  zeitachse(36, 0.29, (
    (wer: [Client 1], von: 0, bis: 30, text: [`put x 1` (wiederholt) → ok], kreuze: (3, 24)),
    (wer: [Client 3], von: 5, bis: 7, text: [`get` → 1]),
    (wer: [Client 2], von: 10, bis: 15, text: [`put x 2` → ok]),
    (wer: [Client 3], von: 32, bis: 34, text: [`get` → 1]),
  ), marken: (0, 5, 10, 15, 24, 30, 34)),
  caption: [Ein `put`, das zweimal wirkt (×). Keine Wahl von Linearisierungspunkten erklärt das: Das erste `get` sah 1, also wirkte das `put` von Client 1 vor Tick 7. Das `put` von Client 2 wirkte danach. Das zweite `get` müsste also 2 sehen.],
) <abb-put-doppelt>

Ein `put` wirkt in einer linearisierbaren Welt genau einmal. Hier wirkt es zweimal, und der bestätigte Schreibzugriff von Client 2 ist still verschwunden.

== Sessions: Jeder Befehl wirkt höchstens einmal

Die Lösung beschreibt Ongaros Dissertation @ongaro2014diss[§6.3]: Die Zustandsmaschine merkt sich für jeden Client die Nummer seiner letzten Anfrage und die Antwort darauf. Kommt dieselbe Anfrage noch einmal, antwortet sie aus dem Gedächtnis, statt den Befehl erneut auszuführen.

+ *Anmelden.* Ein Client schickt zuerst `register`. Das geht wie jeder Schreibzugriff durch das Log. Die Antwort ist eine *Client-Id*: der Log-Index des `register`-Eintrags. Alle Server kennen ihn, und er ist eindeutig, ohne jeden Zufall.
+ *Nummerieren.* Der Client nummeriert seine Anfragen mit 1, 2, 3, … (die *Sequenznummer*). Er hat höchstens eine Anfrage unterwegs und wiederholt sie mit *derselben* Nummer, bis er eine Antwort bekommt.
+ *Doppelte erkennen.* Wendet die Zustandsmaschine `(client_id, seq, op)` an, gilt: Ist `seq` die nächste erwartete Nummer, führt sie `op` aus und merkt sich Nummer und Ergebnis. Ist `seq` die schon ausgeführte Nummer, gibt sie das gemerkte Ergebnis zurück. Ist die Client-Id unbekannt, antwortet sie `session_expired` und führt nichts aus.

Weil diese Logik in der deterministischen Zustandsmaschine läuft, treffen alle Server dieselbe Entscheidung, auch beim Replay nach einem Neustart. Der Code:

#auszug("src/kv/state_machine.cpp", "std::expected<reply, rejection> state_machine::apply(std::uint64_t index, const command& cmd) {")

- *Zeilen #zeilen(state-machine-cpp, "if (std::holds_alternative<register_client>(cmd.op)) {"):* Eine Anmeldung legt eine Session unter ihrem eigenen Log-Index an. Eine Anmeldung, die schon eine Client-Id trägt, ist ein Fehler des Clients.
- *Zeilen #zeilen(state-machine-cpp, "if (cmd.client_id == 0) {"):* Ohne Session (Client-Id 0) darf nur `get` laufen. Lesen ändert nichts, zweimal Lesen schadet also nicht.
- *Zeilen #zeilen(state-machine-cpp, "const auto itr = sessions_.find(cmd.client_id);"):* Eine unbekannte Client-Id wird nie ausgeführt. Die Session kann verdrängt worden sein, nachdem die Anfrage schon einmal lief.
- *Zeilen #zeilen(state-machine-cpp, "// sequence 0 is never a retry"):* Eine Wiederholung bekommt die gemerkte Antwort. Nummer 0 zählt nie als Wiederholung: Direkt nach der Anmeldung ist `last_sequence` 0, und es gibt noch kein Ergebnis zum Wiederholen.
- *Zeilen #zeilen(state-machine-cpp, "if (cmd.sequence != s.last_sequence + 1) {"):* Eine Lücke oder eine alte Nummer ist ein Fehler des Clients und wird abgelehnt.
- *Zeilen #zeilen(state-machine-cpp, "s.last_result = std::visit(", bis: "return s.last_result;"):* Sonst wird ausgeführt, und Nummer, Ergebnis und Zeitpunkt der letzten Nutzung werden gemerkt.

Mit Sessions geht das Beispiel aus @abb-cas-doppelt gut aus:

#figure(
  sequenz(
    (([Client], farbe.client), ([A], farbe.leader), ([B], farbe.follower)),
    (
      (von: 0, nach: 1, text: [`register`], farbe: farbe.client),
      (bei: 1, text: [Eintrag 17 committed: Session 17], farbe: farbe.disk),
      (von: 1, nach: 0, text: [Client-Id 17]),
      (von: 0, nach: 1, text: [(17, seq 1) `cas konto 100 → 50`], farbe: farbe.client),
      (bei: 1, text: [Eintrag 18: ausgeführt, Session 17 merkt (1, ok)], farbe: farbe.disk),
      (von: 1, nach: 0, text: [ok], verloren: true),
      (bei: 1, text: [Absturz], farbe: farbe.fehler),
      (von: 0, nach: 2, text: [(17, seq 1) `cas konto 100 → 50`], farbe: farbe.client),
      (bei: 2, text: [Eintrag 21: seq 1 schon ausgeführt, Antwort aus dem Gedächtnis], farbe: farbe.disk),
      (von: 2, nach: 0, text: [ok]),
    ),
    breite: 3.9,
  ),
  caption: [Dieselbe Wiederholung mit einer Session. Der Befehl steht zweimal im Log, wirkt aber nur einmal, und der Client bekommt die richtige Antwort. B kennt die Session, denn auch er hat die Einträge 17 und 18 angewendet.],
) <abb-session>

=== Sessions begrenzen

Die Kommandozeile meldet sich für jeden Schreibzugriff neu an; Sessions sammeln sich also an und müssen irgendwann verschwinden. Sind es mehr als 10~000, verdrängt die Zustandsmaschine die Session, deren letzte Nutzung am weitesten zurückliegt:

#auszug("src/kv/state_machine.cpp", "void state_machine::evict_if_full() {")

„Zuletzt genutzt“ ist ein Log-Index, keine Uhrzeit. Uhren gehen auf jedem Server anders, Log-Indexe sind überall gleich. So verdrängen alle Server dieselbe Session, und ihre Zustandsmaschinen bleiben gleich. Ein Client, dessen Session verdrängt wurde, bekommt `session_expired`, nie eine doppelte Ausführung. Der Client meldet dann „Ergebnis unbekannt“, denn er weiß nicht, ob ein früherer Versuch gewirkt hat:

#auszug("src/net/client.cpp", "case kv::rejection::session_expired:", zeilen: 4)

#entscheidung(
  [Anmelden über das Log statt zufälliger Client-Ids],
  lage: [Jeder Schreibzugriff braucht eine Session, sonst sind Wiederholungen nicht sicher.],
  optionen: [Keine Sessions (Wiederholungen können doppelt wirken); der Client würfelt sich eine Id und beginnt mit Nummer 1; der Client meldet sich über das Log an und bekommt den Log-Index als Id.],
  wahl: [Anmelden über das Log.],
  grund: [Mit einer gewürfelten Id wäre eine verdrängte Session nicht von einer neuen zu unterscheiden. Wiederholt ein Client eine Anfrage, nachdem seine Session verdrängt wurde, sähe sie aus wie die erste Anfrage eines neuen Clients und würde noch einmal ausgeführt. Mit der Anmeldung ist eine unbekannte Id immer ein Zeichen für eine verdrängte Session, und die Zustandsmaschine kann ablehnen. Die Id ist außerdem eindeutig ohne Zufall und auf allen Servern gleich.],
  preis: [Ein zusätzlicher Durchlauf durch das Log für jeden Aufruf der Kommandozeile, die nur eine Operation ausführt.],
)

== Lesen ohne veraltete Werte

Ein `get` ändert nichts, also könnte der Leader einfach aus seiner eigenen Zustandsmaschine antworten. Das ist falsch, und zwar auf eine Art, die nur unter Fehlern auffällt:

#figure(
  cetz.canvas(length: 1cm, {
    import cetz.draw: *
    let knoten(p, name, c, unter) = {
      circle(p, radius: 0.38, fill: c.lighten(75%), stroke: 0.8pt + c)
      content(p, text(size: 9pt, weight: "bold", name))
      content((p.at(0), p.at(1) - 0.55), anchor: "north", text(size: 7pt, unter))
    }
    knoten((0, 0), [A], farbe.leader, [Leader Term 2])
    knoten((1.6, 0), [B], farbe.follower, [Term 2])
    knoten((4.4, 0), [C], farbe.leader, [Leader Term 3])
    knoten((6.0, 0), [D], farbe.follower, [Term 3])
    knoten((7.6, 0), [E], farbe.follower, [Term 3])
    line((3.0, 1.9), (3.0, -1.2), stroke: (paint: farbe.fehler, thickness: 1.2pt, dash: "dashed"))
    content((3.0, -1.4), anchor: "north", text(size: 7.5pt, fill: farbe.fehler)[Netz geteilt])
    let kasten(t) = box(fill: hell(farbe.client), stroke: 0.6pt + farbe.client, inset: (x: 5pt, y: 3pt), radius: 3pt,
      text(size: 7.5pt, { show raw: set text(size: 6.8pt); t }))
    content((4.4, 1.35), anchor: "south", kasten[Client 1: `put x 2`])
    line((4.4, 1.35), (4.4, 0.42), stroke: 0.8pt + farbe.client, mark: (end: ">", fill: farbe.client, scale: 0.7))
    content((4.55, 0.9), anchor: "west", text(size: 7pt)[ok])
    content((0, 1.35), anchor: "south", kasten[Client 2: `get x`])
    line((0, 1.35), (0, 0.42), stroke: 0.8pt + farbe.client, mark: (end: ">", fill: farbe.client, scale: 0.7))
    content((0.15, 0.9), anchor: "west", text(size: 7pt, fill: farbe.fehler)[alter Wert])
  }),
  caption: [Ein veralteter Lesezugriff. A ist mit B vom Rest getrennt. C, D und E haben C zum Leader von Term 3 gewählt, und Client 1 hat über C `x = 2` geschrieben. A hält sich noch für den Leader und liefert Client 2 den alten Wert, obwohl der Schreibzugriff schon bestätigt war.],
) <abb-veraltet>

A kann nichts mehr committen, denn mit B allein hat er keine Mehrheit. Aber zum Lesen aus der eigenen Zustandsmaschine braucht er keine Mehrheit, und genau das ist der Fehler. Es gibt drei bekannte Auswege:

#figure(
  table(
    columns: (1.1fr, 1.9fr, 1.5fr, 1.2fr),
    table.header[Verfahren][Wie][Kosten][Annahme],
    [Lesen über das Log], [Das `get` wird wie ein Schreibzugriff angehängt und beantwortet, wenn es angewendet wird. Ein abgeschnittener Leader kann es nie committen.], [ein Log-Eintrag und ein `fsync` auf einer Mehrheit pro Lesezugriff], [keine],
    [*ReadIndex*], [Der Leader beweist mit einer Heartbeat-Runde, dass er noch Leader ist, und antwortet dann aus seiner Zustandsmaschine.], [eine Runde Nachrichten, kein Schreiben], [keine],
    [Leases], [Der Leader antwortet ohne Rückfrage, solange seine Leader-Zeit sicher nicht abgelaufen ist.], [nichts], [begrenzte Abweichung der Uhren],
  ),
  caption: [Drei Wege zu linearisierbarem Lesen @ongaro2014diss[§6.4]. hammurabi las bis Schritt 8.2 über das Log und nutzt seitdem ReadIndex.],
) <tab-lesen>

== ReadIndex <kap-clients-readindex>

ReadIndex lässt den Leader beweisen, dass er *jetzt gerade* noch Leader ist, ohne etwas zu schreiben @ongaro2014diss[§6.4]:

+ Hat der Leader in seinem Term noch keinen Eintrag committed, wartet der Lesezugriff, bis das geschieht. Dank des No-ops dauert das nur einen Moment.
+ Der Leader merkt sich seinen aktuellen Commit-Index als *Read-Index* und schickt sofort eine Heartbeat-Runde an alle.
+ Sobald eine Mehrheit, er selbst eingeschlossen, auf diese Runde in seinem Term geantwortet hat, ist der Lesezugriff *bestätigt*.
+ Sobald seine Zustandsmaschine bis zum Read-Index angewendet hat, antwortet der Leader aus ihr.

#figure(
  sequenz(
    (([Client], farbe.client), ([A], farbe.leader), ([B], farbe.follower), ([C], farbe.follower)),
    (
      (von: 0, nach: 1, text: [`get x`], farbe: farbe.client),
      (bei: 1, text: [Read-Index 20, Runde 7], farbe: farbe.leader),
      (von: 1, nach: 2, text: [AppendEntries(round 7)], farbe: farbe.leader),
      (von: 1, nach: 3, text: [AppendEntries(round 7)], farbe: farbe.leader),
      (von: 2, nach: 1, text: [Antwort (round 7)]),
      (von: 3, nach: 1, text: [Antwort (round 7)]),
      (bei: 1, text: [A, B, C: 3 von 5, bestätigt; angewendet bis 20], farbe: farbe.disk),
      (von: 1, nach: 0, text: [Wert von `x`]),
    ),
    breite: 3.0,
  ),
  caption: [ReadIndex in einem Cluster aus fünf Servern; D und E antworten später oder gar nicht. A ist Leader in Term 4 mit Commit-Index 20. Drei Antworten auf Runde 7 genügen.],
) <abb-readindex>

=== Warum das richtig ist

Ein Lesezugriff muss jeden Schreibzugriff sehen, der vor seinem Beginn bestätigt wurde. Wer kann einen solchen Schreibzugriff committed haben?

- *Der Leader selbst oder ein früherer Leader.* Dann steht der Eintrag im Log des Leaders (Leader Completeness, @kap-sicherheit), und sobald ein Eintrag des eigenen Terms committed ist, liegt auch der Commit-Index dahinter. Daher Schritt 1: Ein frischer Leader kennt den Commit-Index seines Vorgängers vielleicht noch nicht. Hat der Vorgänger Eintrag 10 committed und dem Client bestätigt, die Follower aber nur bis 9 informiert, beginnt der neue Leader mit Commit-Index 9. Mit Read-Index 9 würde er Eintrag 10 übersehen.
- *Ein neuerer Leader, in einem höheren Term.* Den darf es nicht geben. Er hätte vor dem Beginn des Lesezugriffs gewählt worden sein müssen, mit den Stimmen einer Mehrheit. Diese Mehrheit überschneidet sich mit der Mehrheit, die auf Runde 7 geantwortet hat. Der gemeinsame Server hätte also vor seiner Antwort schon im höheren Term gestimmt, und dann hätte er nicht mehr im alten Term geantwortet, sondern mit seinem höheren Term, und der Leader wäre zurückgetreten.

=== Wozu die Runde?

Eine Antwort beweist nur, dass der Follower den Leader *in dem Moment* anerkannte, in dem er sie abschickte. Eine Antwort auf einen Heartbeat, der vor dem Lesezugriff hinausging, beweist nichts über die Zeit danach: Vielleicht wurde das Netz dazwischen geteilt und anderswo ein neuer Leader gewählt. Deshalb trägt jedes AppendEntries die aktuelle Runde, jede Antwort gibt sie zurück, und ein Lesezugriff zählt nur Antworten mit einer Runde, die mindestens so hoch ist wie seine eigene. Die Antwort zählt auch, wenn sie „nein“ sagt: Auch ein „nein“ im aktuellen Term ist eine Anerkennung (@kap-log).

=== Der Code

Ein Lesezugriff kommt über `request_read` herein. Vor dem ersten Commit des Terms parkt er in `reads_before_commit`:

#auszug("src/raft/node.cpp", "std::expected<void, not_leader> node::request_read(read_id id) {")

`start_reads` gibt allen übergebenen Lesezugriffen eine neue Runde und schickt sie sofort hinaus, nicht erst mit dem nächsten Heartbeat. `confirmed` zählt die stimmberechtigten Server, die mindestens diese Runde bestätigt haben, und den Leader selbst, wenn er stimmberechtigt ist; Learner zählen nicht (@kap-mitglieder-zaehlen):

#auszug("src/raft/node.cpp", "void node::start_reads(std::span<const read_id> ids) {")
#auszug("src/raft/node.cpp", "bool node::confirmed(const leader_state& leader, std::uint64_t round) const {")

Fertige Lesezugriffe gibt `take_output` heraus, *nach* den committeten Einträgen. Die Lesezugriffe liegen in Ankunftsreihenfolge in einer `std::deque`; Runden und Read-Indexe wachsen entlang dieser Folge. Der erste, der noch nicht fertig ist, hält deshalb alle späteren auf:

#auszug("src/raft/node.cpp", "if (auto* leader = std::get_if<leader_state>(&role_)) {", nach: "output node::take_output() {")

Die Reihenfolge in der Ausgabe ist Teil des Vertrags zwischen Knoten und Replica: Die Replica wendet erst die Einträge an und beantwortet dann die Lesezugriffe (@kap-replica). Tritt der Leader zurück, landen alle wartenden Lesezugriffe in `reads_failed` (`fail_reads`, aufgerufen in `become_follower`), und die Replica schickt die Clients zum neuen Leader.

Nur ein `get` ohne Session nimmt diesen Weg. Ein `get` innerhalb einer Session geht weiter durch das Log, damit es seine Sequenznummer verbraucht; sonst sähe die nächste Anfrage der Session wie eine Lücke aus. Die Clients von hammurabi schicken `get` ohnehin ohne Session.

=== Der abgeschnittene Leader, noch einmal

In @abb-veraltet erreicht die Runde von A nur B. Zwei von fünf sind keine Mehrheit, der Lesezugriff wird nie bestätigt, und der Client fragt nach seiner Wartezeit einen anderen Server. Erfährt A später vom höheren Term, tritt er zurück, und `fail_reads` beantwortet die wartenden Lesezugriffe mit „nicht Leader“. Das ist richtig, aber für diesen Client langsam. Ein Leader mit CheckQuorum würde schneller merken, dass er abgeschnitten ist; hammurabi hat das nicht (@kap-grenzen).

#entscheidung(
  [ReadIndex statt Lesen über das Log],
  lage: [Lesen über das Log (Schritt 5.1) ist einfach und offensichtlich richtig, kostet aber für jeden Lesezugriff einen Log-Eintrag und einen `fsync` auf einer Mehrheit.],
  optionen: [Lesen über das Log; ReadIndex; Leases.],
  wahl: [ReadIndex für jedes `get` ohne Session.],
  grund: [ReadIndex braucht keine Annahme über Uhren und schreibt nichts. Die Sicherheit ruht auf denselben Mehrheiten wie der Rest von Raft. Leases wären schneller, setzen aber voraus, dass Uhren nur begrenzt voneinander abweichen; ein Fehler dort führt zu veralteten Werten, die kein Test zuverlässig findet.],
  preis: [Eine Runde Nachrichten pro Lesezugriff, zusätzlicher Zustand im Leader (Runden, wartende Lesezugriffe) und ein neues Feld in AppendEntries und seiner Antwort. Das Format bekam deshalb die Version 2.],
)

=== Ein Experiment mit Biss

Dass der Test für Linearisierbarkeit (@kap-tests) diesen Fehler wirklich findet, wurde ausprobiert. Für das Experiment antwortete der Leader vorübergehend sofort aus seiner Zustandsmaschine, ohne ReadIndex. Ergebnis: 2 von 40 Seeds schlugen fehl. Bei Seed 1 gibt ein `cas "c3.10" → "c3.11"` in Tick 976 „ok“ zurück; ein `get`, das in Tick 992 beginnt, liefert noch `"c3.10"`. Der Server, der es beantwortete, war ein abgeschnittener alter Leader, der davon noch nichts wusste. Mit ReadIndex bestehen alle 40 Seeds. Schon in Schritt 5.5, als `get` noch über das Log lief, hatte dasselbe Experiment 3 von 20 Seeds scheitern lassen.

#fragen(
  [Ein `put x 1` dauert von Tick 0 bis Tick 10, ein `get x` von Tick 2 bis Tick 5, ein zweites `get x` von Tick 12 bis Tick 14. Vorher war `x` = 0. Welche Werte dürfen die beiden `get` liefern?],
  [Warum ist die Client-Id der Log-Index des `register`-Eintrags? Was wäre an einer gewürfelten Id schlecht?],
  [Ein Client schickt `(17, seq 3)` zweimal, und beide landen im Log. Was passiert, wenn der zweite Eintrag angewendet wird?],
  [Warum meldet der Client bei `session_expired` „Ergebnis unbekannt“ und nicht „fehlgeschlagen“?],
  [Warum ist „zuletzt genutzt“ ein Log-Index und keine Uhrzeit?],
  [Warum genügt es für ReadIndex nicht, dass eine Mehrheit auf *irgendeinen* Heartbeat geantwortet hat?],
  [Warum wartet ein neuer Leader mit Lesezugriffen, bis ein Eintrag seines Terms committed ist? Gib ein Beispiel für einen veralteten Wert ohne diese Regel.],
  [Ein Leader ist zusammen mit einem Follower vom Rest eines Clusters aus fünf Servern getrennt. Was passiert mit einem `get`, das bei ihm ankommt?],
)
