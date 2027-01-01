#import "../vorlage.typ": *

= Raft I: Terms, Rollen und die Wahl des Leaders <kap-wahl>

Raft hat drei Teile: Ein Leader wird gewählt, der Leader repliziert sein Log, und einige Regeln verbinden beides so, dass nichts Committetes verloren geht. Dieses Kapitel beschreibt den ersten Teil. Es führt die Begriffe ein, auf denen alles Weitere steht: Rollen, Terms und die beiden Nachrichtenpaare.

== Zwei Nachrichtenpaare

Raft kommt mit zwei Arten von Anfragen aus, jede mit ihrer Antwort:

#figure(
  table(
    columns: (auto, auto, 1fr, 1fr),
    table.header[Nachricht][Von → an][Felder][Antwort],
    [RequestVote], [Candidate → alle], [`term`, `last_log_index`, `last_log_term`], [`term`, `granted`],
    [AppendEntries], [Leader → Follower], [`term`, `prev_log_index`, `prev_log_term`, `entries`, `leader_commit`, `round`], [`term`, `success`, `match_index`, `last_log_index`, `round`],
  ),
  caption: [Die Nachrichten von Raft, wie sie in `include/hammurabi/raft/messages.h` stehen. `round`, `match_index` und `last_log_index` der Antwort gibt es im Papier nicht; @kap-log und @kap-clients erklären sie.],
) <tab-nachrichten>

Ein drittes Paar, InstallSnapshot, braucht Raft erst, wenn es sein Log kürzt (@kap-snapshots-senden).

Das Papier spricht von RPCs, also von Aufrufen mit Antwort. hammurabi schickt stattdessen Datagramme ohne jede Garantie. Eine Antwort ist einfach eine weitere Nachricht, die verloren gehen, doppelt ankommen oder sich mit anderen überholen kann. Daraus folgt eine Regel für das ganze Protokoll: Jede Nachricht muss für sich verständlich sein. Eine Antwort sagt deshalb nicht nur „ja“, sondern auch, *worauf* sie sich bezieht.

Jede Nachricht reist in einem Umschlag mit Absender und Empfänger. Das Papier trägt die Kennung des Absenders in einigen Nachrichten als eigenes Feld (`candidateId`, `leaderId`); in hammurabi steht sie für alle Nachrichten im Umschlag:

#auszug("include/hammurabi/raft/messages.h", "using message = std::variant", bis: "static_assert")

== Drei Rollen

Jeder Server hat zu jeder Zeit genau eine von drei Rollen:

- *Follower* sind passiv. Sie beantworten Nachrichten von Leadern und Candidates und schicken selbst nichts von sich aus.
- Ein *Candidate* wirbt um Stimmen, um Leader zu werden.
- Der *Leader* nimmt Befehle von Clients an, repliziert sie und sendet regelmäßig Heartbeats, damit die Follower wissen, dass er noch da ist.

@abb-rollen zeigt, wann ein Server die Rolle wechselt. Jeder Server beginnt als Follower.

#figure(
  diagram(
    spacing: (30mm, 16mm),
    node-stroke: 0.8pt,
    node-inset: 8pt,
    edge-stroke: 0.8pt,
    label-size: 8pt,
    node((-0.75, 0), klein[Start], stroke: none, name: <start>),
    node((0, 0), [*Follower*], name: <f>, shape: fletcher.shapes.pill, fill: hell(farbe.follower),
      stroke: 0.8pt + farbe.follower),
    node((1, 0), [*Candidate*], name: <c>, shape: fletcher.shapes.pill, fill: hell(farbe.candidate),
      stroke: 0.8pt + farbe.candidate),
    node((2, 0), [*Leader*], name: <l>, shape: fletcher.shapes.pill, fill: hell(farbe.leader),
      stroke: 0.8pt + farbe.leader),
    edge(<start>, <f>, "-|>"),
    edge(<f>, <c>, "-|>", [Timeout: \ Wahl beginnen], bend: 25deg),
    edge(<c>, <c>, "-|>", [Timeout: neue Wahl], bend: 130deg, loop-angle: 90deg),
    edge(<c>, <l>, "-|>", [Stimmen einer \ Mehrheit]),
    edge(<c>, <f>, "-|>", [Leader dieses Terms \ oder höherer Term], bend: 25deg, label-side: left, label-pos: 0.3),
    edge(<l>, <f>, "-|>", [höherer Term \ oder entfernt], bend: 45deg, label-side: left),
  ),
  caption: [Die Rollen und ihre Übergänge @ongaro2014[Fig. 4]. Ein Leader gibt seine Rolle nur ab, wenn er einen höheren Term sieht oder sich selbst aus dem Cluster entfernt hat (@kap-mitglieder-selbst).],
) <abb-rollen>

In hammurabi ist die Rolle ein `std::variant` aus drei Strukturen. Jede trägt nur die Daten, die zu ihrer Rolle gehören: Ein Follower kennt höchstens seinen Leader, ein Candidate sammelt Stimmen, ein Leader verwaltet den Stand jedes Followers und die wartenden Lesezugriffe.

#auszug("include/hammurabi/raft/node.h", "struct follower_state {", bis: ("struct leader_state {", "}"))

#entscheidung(
  [Rollen als Werte in einem `std::variant`],
  lage: [Jede Rolle hat eigene Daten. Der Code von 2019 bildete Rollen als Klassenhierarchie ab, in der ein Zustandsobjekt sich beim Rollenwechsel selbst zerstörte und danach noch auf ein eigenes Feld zugriff (ein Use-after-free).],
  optionen: [Zustandsmuster mit virtuellen Klassen; ein `enum` plus alle Felder aller Rollen in einer Klasse; ein `std::variant` der drei Rollenstrukturen.],
  wahl: [`std::variant<follower_state, candidate_state, leader_state> role_`.],
  grund: [Ein Rollenwechsel ist eine Zuweisung: Der alte Wert wird zerstört, der neue gebaut, und kein Objekt löscht sich selbst. Daten einer Rolle existieren nur in dieser Rolle; ein Follower kann nicht aus Versehen `next_index` lesen. Wer auf den Leader-Zustand zugreift, muss ihn erst aus der Variante holen: mit `std::get_if`, wenn der Knoten vielleicht nicht Leader ist, oder mit `std::get` an Stellen, die nur ein Leader erreicht. Irrt sich der Code dort, wirft `std::get` eine Exception, statt still fremde Daten zu lesen.],
  preis: [Zugriffe sind etwas länger (`std::get_if<leader_state>(&role_)`), und die Leader-Daten sind nach einem Rollenwechsel weg. Das ist gewollt: Ein neuer Leader beginnt mit frischem Stand.],
)

== Terms

Raft teilt die Zeit in *Terms*, auf Deutsch etwa Amtszeiten. Terms sind fortlaufend nummeriert. Jeder Term beginnt mit einer Wahl. Gewinnt ein Candidate, ist er für den Rest des Terms Leader. Gewinnt niemand, etwa weil sich die Stimmen verteilt haben, endet der Term ohne Leader, und bald beginnt der nächste (@abb-terms).

#figure(
  cetz.canvas(length: 1cm, {
    import cetz.draw: *
    let segmente = (
      (1, 0.0, 0.5, 3.0),
      (2, 3.0, 3.5, 5.6),
      (3, 5.6, 6.5, 6.5),
      (4, 6.5, 7.0, 10.6),
    )
    for (t, a, w, e) in segmente {
      rect((a, 0), (w, 0.55), fill: farbe.candidate.lighten(60%), stroke: 0.6pt + farbe.candidate)
      if e > w {
        rect((w, 0), (e, 0.55), fill: farbe.leader.lighten(70%), stroke: 0.6pt + farbe.leader)
      }
      content(((a + e) / 2, 0.85), text(size: 8.5pt)[Term #t])
    }
    content((6.05, -0.35), text(size: 7.5pt, fill: farbe.fehler)[keine Mehrheit])
    line((0, -0.7), (11.0, -0.7), mark: (end: ">"), stroke: 0.7pt + luma(90))
    content((11.1, -0.7), anchor: "west", text(size: 8pt)[Zeit])
    rect((0.2, -1.45), (0.55, -1.2), fill: farbe.candidate.lighten(60%), stroke: 0.6pt + farbe.candidate)
    content((0.65, -1.32), anchor: "west", text(size: 8pt)[Wahl])
    rect((2.0, -1.45), (2.35, -1.2), fill: farbe.leader.lighten(70%), stroke: 0.6pt + farbe.leader)
    content((2.45, -1.32), anchor: "west", text(size: 8pt)[normaler Betrieb mit einem Leader])
  }),
  caption: [Terms @ongaro2014[Fig. 5]. In Term 3 hat kein Candidate eine Mehrheit bekommen; Term 4 beginnt mit einer neuen Wahl.],
) <abb-terms>

Terms sind eine *logische Uhr*. Sie messen keine Zeit, sondern ordnen Ereignisse: Was in einem höheren Term geschieht, ist neuer. Jeder Server merkt sich seinen aktuellen Term und schreibt ihn auf die Platte, und jede Nachricht trägt den Term ihres Absenders. Zwei Regeln halten alle Server auf demselben Stand:

+ Sieht ein Server in einer Nachricht einen *höheren* Term, übernimmt er ihn, vergisst seine Stimme und wird Follower, gleich welche Rolle er hatte.
+ Kommt eine Nachricht mit einem *niedrigeren* Term, stammt sie aus der Vergangenheit. Eine Anfrage beantwortet der Server mit „nein“ und seinem Term, eine Antwort verwirft er.

Ein Leader, der eine Weile abgeschnitten war, erfährt so beim ersten Kontakt, dass es einen neueren Term gibt, und tritt zurück. In hammurabi stehen beide Regeln an einer einzigen Stelle, dem Eingang aller Nachrichten:

#auszug("src/raft/node.cpp", "void node::receive(const envelope& env) {")

Die ersten Zeilen sind eine Ausnahme von der ersten Regel: Solange ein Server vom Leader hört, ignoriert er RequestVote ganz, auch mit höherem Term. Das schützt vor Servern, die aus dem Cluster entfernt wurden (@kap-mitglieder-regel6). `std::visit` ruft die Lambda mit dem Typ auf, der gerade im `std::variant` steckt. Weil jede Nachricht ein Feld `term` hat, funktioniert dieselbe generische Lambda für alle. Nach den beiden Prüfungen gilt `m.term == hard_.term`, und `handle` kann sich auf die eigentliche Arbeit konzentrieren. Für Nachrichten aus alten Terms gibt es je eine Überladung von `reject_stale`. Die für Anfragen antworten mit „nein“, die für Antworten tun nichts; hier die beiden für RequestVote und seine Antwort:

#auszug("src/raft/node.cpp", "void node::reject_stale(node_id from, const request_vote& /*m*/) {", zeilen: 5)

Den höheren Term übernimmt `adopt_term`. Sie schreibt Term und gelöschte Stimme auf die Platte, bevor irgendetwas anderes geschieht:

#auszug("src/raft/node.cpp", "void node::adopt_term(term_t term) {")

== Die Wahl

Ein Follower erwartet regelmäßig Nachrichten vom Leader. Hört er eine *Election Timeout* lang nichts, nimmt er an, dass es keinen Leader gibt, und beginnt eine Wahl. Er wird Candidate:

+ Er stellt seinen Timer neu, mit einer neuen zufälligen Dauer.
+ Er erhöht seinen Term um eins.
+ Er stimmt für sich selbst.
+ Er schreibt Term und Stimme auf die Platte.
+ Er schickt jedem anderen stimmberechtigten Server seiner Konfiguration ein RequestVote mit seinem neuen Term und der Position seines letzten Log-Eintrags (wer stimmberechtigt ist, zeigt @kap-mitglieder-zaehlen).

#auszug("src/raft/node.cpp", "void node::become_candidate() {")

Das Papier stellt den Timer erst nach der eigenen Stimme neu, der Code zuerst. Das ist gleichwertig, denn zwischen den Schritten geschieht nichts anderes. Wichtig ist nur, dass Term und Stimme auf der Platte stehen, bevor das erste RequestVote hinausgeht. `become_leader_if_won()` am Ende ist für den Cluster aus einem einzigen Server da: Dort ist die eigene Stimme schon die Mehrheit, und es kommt nie eine Antwort, die den Sieg auslösen könnte.

Eine Wahl endet auf eine von drei Arten:

- *Der Candidate gewinnt.* Er bekommt Stimmen von einer Mehrheit, seine eigene eingeschlossen, und wird Leader. Sofort schickt er allen ein AppendEntries, damit keine weiteren Wahlen beginnen.
- *Ein anderer gewinnt.* Ein AppendEntries kommt an, dessen Term mindestens so hoch ist wie der eigene. Der Candidate erkennt den Absender als Leader an und wird Follower.
- *Niemand gewinnt.* Der Timer läuft erneut ab, und der Candidate beginnt eine neue Wahl in einem neuen Term.

@abb-wahl zeigt eine erfolgreiche Wahl in einem Cluster aus drei Servern.

#figure(
  sequenz(
    (([S1], farbe.candidate), ([S2], farbe.follower), ([S3], farbe.follower)),
    (
      (bei: 0, text: [Timeout: Term 2, Stimme für sich, fsync], farbe: farbe.candidate),
      (von: 0, nach: 1, text: [RequestVote(term 2)], farbe: farbe.candidate),
      (von: 0, nach: 2, text: [RequestVote(term 2)], farbe: farbe.candidate),
      (bei: 1, text: [Term 2, Stimme S1, fsync], farbe: farbe.disk),
      (von: 1, nach: 0, text: [ja (term 2)]),
      (bei: 0, text: [2 von 3: Leader], farbe: farbe.leader),
      (von: 0, nach: 1, text: [AppendEntries(term 2, No-op)], farbe: farbe.leader),
      (von: 0, nach: 2, text: [AppendEntries(term 2, No-op)], farbe: farbe.leader),
      (bei: 2, text: [Term 2, Follower von S1], farbe: farbe.follower),
    ),
    breite: 3.6,
  ),
  caption: [Eine Wahl. S1 hat die Stimme von S2 und seine eigene, das ist eine Mehrheit. Die Stimme von S3 braucht er nicht mehr; S3 erfährt aus dem AppendEntries, wer gewonnen hat.],
) <abb-wahl>

== Wer eine Stimme bekommt

Ein Server gibt eine Stimme nach zwei Regeln:

+ *Eine Stimme pro Term.* Wer zuerst fragt, bekommt sie. Die Stimme steht in `voted_for` und wird auf die Platte geschrieben, *bevor* die Antwort hinausgeht. Fragt derselbe Candidate noch einmal, etwa weil seine erste Anfrage doppelt ankam, bekommt er wieder „ja“.
+ *Nur für ein aktuelles Log* @ongaro2014[§5.4.1]. Der Candidate bekommt die Stimme nur, wenn sein Log mindestens so aktuell ist wie das des Wählers. Verglichen wird zuerst der Term des letzten Eintrags, bei Gleichstand die Länge.

#figure(
  table(
    columns: (auto, auto, auto, 1fr),
    table.header[Letzter Eintrag Wähler][Letzter Eintrag Candidate][Stimme?][Warum],
    [Term 3, Index 7], [Term 4, Index 5], [ja], [höherer letzter Term: neuer, auch wenn kürzer],
    [Term 3, Index 7], [Term 3, Index 9], [ja], [gleicher Term, längeres Log],
    [Term 3, Index 7], [Term 3, Index 7], [ja], [gleich aktuell],
    [Term 3, Index 7], [Term 3, Index 6], [nein], [gleicher Term, kürzeres Log],
    [Term 3, Index 7], [Term 2, Index 12], [nein], [niedrigerer letzter Term, auch wenn länger],
  ),
  caption: [Die Regel „mindestens so aktuell“. Sie vergleicht Paare (letzter Term, letzter Index) lexikografisch.],
) <tab-aktuell>

Die zweite Regel ist der Schlüssel zur Sicherheit von Raft: Sie verhindert, dass ein Server Leader wird, dem committete Einträge fehlen. @kap-sicherheit beweist das. Im Code ist sie ein Vergleich von zwei `std::pair`, der genau diese lexikografische Ordnung hat:

#auszug("src/raft/node.cpp", "void node::handle(node_id from, const request_vote& m) {")

Wer eine Stimme gibt, stellt seinen Election Timer zurück (Zeile #zeile("src/raft/node.cpp", "reset_election_timer();", nach: "void node::handle(node_id from, const request_vote& m) {")). Sonst könnte er kurz nach der Stimmabgabe selbst eine Wahl beginnen und dem Candidate, den er gerade gewählt hat, in die Quere kommen.

Der Candidate sammelt die Stimmen in einem `std::set`. Eine doppelt zugestellte Antwort fügt denselben Absender noch einmal ein und zählt deshalb nicht doppelt; der Code von 2019 hatte hier einen Zähler und zählte Duplikate mit. Antworten aus alten Terms kommen gar nicht erst an, das hat `receive` erledigt. Für den Sieg zählen nur die Stimmen von Votern der Konfiguration; eine Stimme von einem Learner oder von einem Fremden bleibt in der Menge, bringt aber nichts:

#auszug("src/raft/node.cpp", "void node::handle(node_id from, const request_vote_reply& m) {")

#auszug("src/raft/node.cpp", "void node::become_leader_if_won() {")

== Zufällige Timeouts

Beginnen mehrere Follower gleichzeitig eine Wahl, teilen sich die Stimmen: Jeder stimmt für sich, und keiner bekommt eine Mehrheit. Ohne Gegenmittel würde sich das in jedem neuen Term wiederholen. Raft wählt die Election Timeout deshalb *zufällig*, in hammurabi gleichverteilt aus $[T, 2T)$. Meist läuft ein Timer deutlich vor den anderen ab. Dieser Server wird Candidate und hat seine Stimmen beisammen, bevor ein zweiter anfängt (@abb-timeouts).

#figure(
  cetz.canvas(length: 1cm, {
    import cetz.draw: *
    let ms = 0.042 // cm per ms
    let zeilen = (("S1", 160, none), ("S2", 230, 166), ("S3", 270, 167))
    line((0, 0.5), (0, -2.6), stroke: (paint: farbe.leader, thickness: 1pt))
    content((0, 0.75), text(size: 7.5pt, fill: farbe.leader)[letzter Heartbeat])
    for (k, (name, timeout, reset)) in zeilen.enumerate() {
      let y = -k * 0.9
      content((-0.25, y), anchor: "east", text(size: 8.5pt, name))
      line((0, y), (300 * ms, y), stroke: 0.4pt + luma(200))
      let ende = if reset == none { timeout } else { reset }
      rect((0, y - 0.13), (ende * ms, y + 0.13), fill: farbe.follower.lighten(70%), stroke: 0.5pt + farbe.follower)
      if reset != none {
        rect((reset * ms, y - 0.13), (timeout * ms, y + 0.13),
          stroke: (paint: luma(150), dash: "dashed", thickness: 0.5pt))
        content((timeout * ms + 0.1, y), anchor: "west", text(size: 7pt, fill: luma(110))[#timeout ms, nie erreicht])
      }
    }
    circle((160 * ms, 0), radius: 0.09, fill: farbe.candidate, stroke: none)
    content((160 * ms, 0.3), text(size: 7.5pt, fill: farbe.candidate)[160 ms: Candidate])
    for k in (1, 2) {
      line((160 * ms, 0), ((165 + k) * ms, -k * 0.9 + 0.15), stroke: 0.7pt + farbe.candidate,
        mark: (end: ">", fill: farbe.candidate, scale: 0.6))
    }
    content((170 * ms, -2.25), anchor: "west", text(size: 7.5pt, fill: farbe.candidate)[RequestVote kommt an: Stimme, Timer neu])
    line((0, -2.6), (310 * ms, -2.6), mark: (end: ">"), stroke: 0.6pt + luma(90))
    for t in (0, 100, 200, 300) {
      content((t * ms, -2.85), text(size: 7pt)[#t ms])
    }
  }),
  caption: [Zufällige Timeouts nach dem Ausfall eines Leaders. Der Timer von S1 läuft zuerst ab. Seine RequestVotes erreichen S2 und S3, lange bevor deren Timer ablaufen; beide geben ihm ihre Stimme und stellen ihre Timer neu.],
) <abb-timeouts>

In hammurabi zählt der Knoten keine Millisekunden, sondern *Ticks*. Der Server ruft `tick()` alle 10 ms auf, die Simulation, wann immer sie will. Die Standardwerte stehen in `raft::config`, den Einstellungen des Knotens (`bootstrap` gehört zu @kap-mitglieder-start):

#auszug("include/hammurabi/raft/node.h", "struct config {")

Bei 10 ms pro Tick liegt die Election Timeout also zwischen 150 und 290 ms, dem Bereich, den das Papier vorschlägt, und ein Leader sendet alle 50 ms einen Heartbeat. Gezogen wird die Dauer bei jedem Zurückstellen des Timers:

#auszug("src/raft/node.cpp", "void node::reset_election_timer() {")

Der Zufallsgenerator ist ein `std::mt19937_64` mit dem Startwert aus der Konfiguration. Der Server holt ihn aus `std::random_device`, die Simulation aus dem Seed des Tests; so wird jeder Simulationslauf reproduzierbar. `std::uniform_int_distribution` wäre bequemer, liefert aber in libstdc++ und libc++ für denselben Startwert verschiedene Zahlen. `rng_() % span` ist überall gleich, und seine winzige Schieflage spielt bei 15 möglichen Werten keine Rolle.

#entscheidung(
  [Ticks statt Uhrzeit],
  lage: [Raft braucht Zeit an zwei Stellen: für die Election Timeout und für den Abstand der Heartbeats.],
  optionen: [Der Knoten liest eine Uhr (`std::chrono::steady_clock`); man reicht ihm ein Uhr-Objekt herein, das Tests ersetzen; der Knoten zählt Ticks, die ihm jemand von außen gibt.],
  wahl: [Ticks. `tick()` ist eine der vier Eingaben des Knotens.],
  grund: [Ein Tick ist die kleinste denkbare Schnittstelle zur Zeit. Tests und Simulation bestimmen selbst, wann Zeit vergeht; echte Zeit kann nicht in einen Test sickern, und kein Test muss schlafen.],
  preis: [Die Auflösung ist ein Tick, also 10 ms im Server. Für Timeouts von 150 ms ist das genau genug.],
)

== Heartbeats und die Zeitbedingung

Ein Leader schickt alle `heartbeat_interval_ticks` jedem Follower ein AppendEntries, auch wenn es nichts Neues gibt. Jedes gültige AppendEntries stellt beim Follower den Election Timer zurück, solange der Leader also lebt und erreichbar ist, beginnt niemand eine Wahl. Ein Leader selbst hat keinen Election Timer. Und wer nicht stimmberechtigt ist, ein Learner oder ein Server ohne Konfiguration, stellt seinen Timer nur zurück und wartet:

#auszug("src/raft/node.cpp", "void node::tick() {")

Damit das funktioniert, nennt das Papier eine Zeitbedingung @ongaro2014[§5.6]:

$ "Broadcast-Zeit" << "Election Timeout" << "mittlere Zeit zwischen Ausfällen" $

Die Broadcast-Zeit, also die Zeit, um allen eine Nachricht zu schicken und die Antworten zu bekommen, muss viel kleiner sein als die Election Timeout. Sonst laufen Timer ab, obwohl der Leader lebt. Und die Election Timeout muss viel kleiner sein als die Zeit zwischen zwei Ausfällen, sonst ist das System die meiste Zeit mit Wahlen beschäftigt. Auf localhost liegt die Broadcast-Zeit unter einer Millisekunde, die Election Timeout bei 150 bis 290 ms, und Server fallen eher nach Tagen aus. Fällt der Leader aus, hat der Cluster nach einer Election Timeout und einer kurzen Wahl einen neuen; in den Integrationstests dauert das selten länger als eine halbe Sekunde.

#achtung[Die Zeitbedingung betrifft nur die Lebendigkeit. Hält ein Netz sie nicht ein, gibt es viele Wahlen und wenig Fortschritt, aber nie zwei Leader in einem Term.]

#fragen(
  [Wozu braucht Raft Terms? Was ginge ohne sie schief, wenn ein abgeschnittener Leader zurückkommt?],
  [Ein Leader in Term 4 bekommt eine Antwort mit Term 6. Was tut er, und welche Funktion in hammurabi erledigt das?],
  [Wähler A hat als letzten Eintrag (Index 9, Term 3). Bekommt Candidate B mit (Index 7, Term 4) die Stimme? Und Candidate C mit (Index 12, Term 2)?],
  [Warum zählt ein Candidate die Stimmen in einem `std::set` und nicht mit einem Zähler?],
  [Warum ist die Election Timeout zufällig, und warum aus $[T, 2T)$ und nicht aus $[0, 2T)$?],
  [Warum stellt ein Server seinen Election Timer zurück, wenn er eine Stimme abgibt?],
  [Was passiert in einem Cluster aus einem einzigen Server beim ersten Ablauf des Timers?],
)
