#import "../vorlage.typ": *

= Replikation und Konsens <kap-grundlagen>

Dieses Kapitel beschreibt das Problem, das Raft löst, noch ohne Raft selbst. Wer versteht, warum mehrere Kopien so schwer gleich zu halten sind, versteht auch, warum Raft so gebaut ist.

== Warum ein Server nicht reicht

Ein Speicher auf einem einzigen Server ist einfach und schnell, aber er ist so zuverlässig wie dieser eine Server. Stürzt der Prozess ab, sind die Daten nicht erreichbar. Geht die Platte kaputt, sind sie weg. Die naheliegende Abhilfe sind mehrere Kopien auf mehreren Servern. Dann aber müssen die Kopien gleich bleiben, und das ist das eigentliche Problem.

Der naive Weg wäre: Jeder Server nimmt Schreibzugriffe an und leitet sie an die anderen weiter. @abb-auseinander zeigt, warum das scheitert. Zwei Clients schreiben gleichzeitig verschiedene Werte für denselben Schlüssel, an verschiedene Server. Jeder Server wendet zuerst den eigenen Schreibzugriff an und dann den weitergeleiteten. Am Ende hat Server A den Wert 2 und Server B den Wert 1, und beide halten sich für richtig.

#figure(
  sequenz(
    (([Client 1], farbe.client), ([Server A], farbe.follower), ([Server B], farbe.follower), ([Client 2], farbe.client)),
    (
      (von: 0, nach: 1, text: [`put x 1`], farbe: farbe.client),
      (von: 3, nach: 2, text: [`put x 2`], farbe: farbe.client),
      (bei: 1, text: [x = 1]),
      (bei: 2, text: [x = 2]),
      (von: 1, nach: 2, text: [weiter: `put x 1`]),
      (von: 2, nach: 1, text: [weiter: `put x 2`]),
      (bei: 1, text: [x = 2], farbe: farbe.fehler),
      (bei: 2, text: [x = 1], farbe: farbe.fehler),
    ),
    breite: 3.4,
  ),
  caption: [Ohne gemeinsame Reihenfolge laufen die Kopien auseinander: Beide Server haben dieselben zwei Befehle bekommen, aber in verschiedener Reihenfolge.],
) <abb-auseinander>

Das Beispiel zeigt den Kern des Problems: Es reicht nicht, dass jede Kopie alle Befehle bekommt. Sie muss sie in *derselben Reihenfolge* bekommen.

== Zustandsmaschinen-Replikation

Die klassische Antwort heißt Zustandsmaschinen-Replikation @schneider1990. Man betrachtet jeden Server als *deterministische Zustandsmaschine*: Sie hat einen Zustand, und ein Befehl überführt ihn in einen neuen Zustand und liefert ein Ergebnis. Deterministisch heißt: Derselbe Zustand und derselbe Befehl ergeben immer denselben neuen Zustand und dasselbe Ergebnis. Dann gilt:

#merke[Zwei deterministische Zustandsmaschinen, die vom selben Anfangszustand aus dieselben Befehle in derselben Reihenfolge ausführen, haben am Ende denselben Zustand.]

Damit schrumpft das Problem. Statt Datenbestände abzugleichen, müssen sich die Server nur noch über eine Folge von Befehlen einigen: das *replizierte Log*. Jeder Server führt sein Log in Reihenfolge aus, und alle Kopien bleiben gleich. @abb-zmr zeigt den Aufbau, den auch das Raft-Papier an den Anfang stellt @ongaro2014[Fig. 1].

#figure(
  diagram(
    spacing: (9mm, 8mm),
    node-stroke: 0.7pt,
    node-inset: 5pt,
    node-corner-radius: 2pt,
    edge-stroke: 0.8pt,
    node((1, 0), [Client], name: <c>, fill: hell(farbe.client), stroke: 0.7pt + farbe.client, width: 22mm),
    ..range(3).map(i => {
      let x = i * 1.0
      (
        node((x, 1), [Konsensmodul], name: label("k" + str(i)), width: 33mm, fill: hell(farbe.candidate),
          stroke: 0.7pt + farbe.candidate),
        node((x, 2), box(grid(columns: 4, gutter: 0pt, ..([x←3], [y←1], [y←9], [x←2]).map(t => box(width: 6.5mm,
          height: 5mm, stroke: 0.5pt + luma(120), align(center + horizon, klein(t)))))), name: label("l" + str(i)),
          stroke: none, inset: 0pt),
        node((x, 3), align(center)[Zustandsmaschine \ #klein[x = 2, y = 9]], name: label("z" + str(i)), width: 33mm,
          fill: hell(farbe.disk), stroke: 0.7pt + farbe.disk),
        edge(label("k" + str(i)), label("l" + str(i)), "-|>"),
        edge(label("l" + str(i)), label("z" + str(i)), "-|>"),
      )
    }).flatten(),
    edge(<c>, <k1>, "-|>", klein[Befehl], label-side: left),
    edge(<k0>, <k1>, "<|-|>", stroke: 0.8pt + farbe.netz),
    edge(<k1>, <k2>, "<|-|>", stroke: 0.8pt + farbe.netz),
  ),
  caption: [Zustandsmaschinen-Replikation. Die Konsensmodule einigen sich über das Log; jede Zustandsmaschine führt es in Reihenfolge aus. Im Bild haben alle drei Server dasselbe Log und deshalb denselben Zustand.],
) <abb-zmr>

In hammurabi ist das Konsensmodul `raft::node`, das Log ist das Log dieses Knotens, und die Zustandsmaschine ist `kv::state_machine` mit ihrer Tabelle aus Schlüsseln und Werten. Die Forderung nach Determinismus hat Folgen bis in Kleinigkeiten:

- Die Zustandsmaschine darf keine Zufallszahlen ziehen und keine Uhr lesen. Deshalb ist die Client-ID einer Session der Log-Index ihres Registrierungseintrags und keine Zufallszahl (@kap-clients).
- Sie darf nicht über Container iterieren, deren Reihenfolge von der Standardbibliothek abhängt. hammurabi nutzt deshalb `std::map` statt `std::unordered_map`, wo die Reihenfolge eine Rolle spielt, etwa beim Verdrängen alter Sessions.
- Sie muss *jeden* Befehl gleich behandeln, auch fehlerhafte. Ein `cas`, der fehlschlägt, ist kein Fehler des Systems, sondern ein Ergebnis, das auf allen Servern gleich herauskommt.

== Konsens

Sich über eine Folge von Befehlen zu einigen, heißt *Konsens*. Ein Konsensverfahren muss drei Dinge leisten:

- *Übereinstimmung:* Keine zwei Server legen sich an derselben Stelle des Logs auf verschiedene Befehle fest.
- *Gültigkeit:* Festgelegt wird nur, was ein Client wirklich vorgeschlagen hat.
- *Terminierung:* Ein Vorschlag wird irgendwann festgelegt, solange genug Server laufen.

Die ersten beiden sind *Sicherheitseigenschaften*: Sie sagen, was nie geschehen darf. Die dritte ist eine *Lebendigkeitseigenschaft*: Sie sagt, dass irgendwann etwas Gutes geschieht. Der Unterschied ist für Raft entscheidend, und der nächste Abschnitt erklärt, warum.

== Das Fehlermodell

Ein Verfahren ist nur so gut wie die Annahmen, unter denen es funktioniert. Raft und damit hammurabi gehen von diesem Modell aus:

#figure(
  table(
    columns: (1.1fr, 1.4fr),
    table.header[Was passieren kann][Was das für hammurabi heißt],
    [Server stürzen ab und starten neu. Was auf der Platte lag, ist danach noch da.], [Term, Stimme und Log werden vor jeder Antwort mit `fsync` gespeichert (@kap-persistenz). Alles andere darf verloren gehen.],
    [Nachrichten gehen verloren, kommen doppelt, verspätet oder in anderer Reihenfolge an.], [Die Server sprechen über UDP, ohne eigene Zuverlässigkeitsschicht. Raft kommt damit zurecht (@kap-log).],
    [Das Netz zerfällt in Teile, die sich nicht erreichen (Partition).], [Nur der Teil mit einer Mehrheit kann weiterarbeiten. Die anderen warten.],
    [Es gibt keine gemeinsame Uhr. Timer laufen aber ungefähr gleich schnell.], [Sicherheit hängt nie von Zeit ab. Timer entscheiden nur, wann eine Wahl beginnt.],
    [Kein Server lügt, keine Nachricht wird gefälscht (keine byzantinischen Fehler).], [Eine Absenderprüfung schützt gegen Fehlkonfiguration, nicht gegen Angreifer (@kap-netz).],
  ),
  caption: [Das Fehlermodell. Byzantinische Fehler, also Server, die falsche Nachrichten schicken, sind ausgeschlossen.],
) <tab-fehlermodell>

=== Sicherheit immer, Lebendigkeit unter Bedingungen

Fischer, Lynch und Paterson haben 1985 bewiesen, dass kein deterministisches Verfahren in einem rein asynchronen System Konsens mit Terminierung garantieren kann, sobald auch nur ein einziger Prozess ausfallen darf @fischer1985. Asynchron heißt: Nachrichten können beliebig lange brauchen, und ein langsamer Server ist von einem abgestürzten nicht zu unterscheiden.

Raft widerlegt diesen Satz nicht, es umgeht ihn mit einer klaren Arbeitsteilung:

- *Sicherheit* gilt immer, unter allen Verzögerungen, Verlusten und Abstürzen. Kein Timer, keine Uhr und kein Zufall entscheidet darüber, ob zwei Server sich widersprechen. Das leisten Terms, Mehrheiten und die Regeln für Stimmen und Logs.
- *Lebendigkeit* gilt nur, wenn eine Mehrheit läuft, sich erreicht und das Netz lange genug ruhig ist. Dafür sorgen Timeouts und Zufall: Sie beenden Wahlen, die sich festgefahren haben.

#merke[In hammurabi kann ein schlechtes Netz das System anhalten, aber nie zu einer falschen Antwort bringen. Die Simulation prüft genau das: Unter wildesten Fehlern dürfen die Sicherheitseigenschaften nie verletzt werden; erst nachdem sich das Netz beruhigt hat, muss wieder ein Leader da sein (@kap-tests).]

== Mehrheiten

Fast jede Regel in Raft beruht auf einer einzigen Tatsache über Mehrheiten. Eine Mehrheit von _n_ Servern sind mehr als die Hälfte, also $floor(n\/2) + 1$. Daraus folgt:

#merke[Zwei Mehrheiten derselben _n_ Server haben immer mindestens einen Server gemeinsam. Denn zusammen zählen sie mehr als _n_ Mitglieder, und es gibt nur _n_ verschiedene.]

#figure(
  cetz.canvas(length: 1cm, {
    import cetz.draw: *
    let x(i) = i * 1.35
    rect((x(0) - 0.55, -0.6), (x(2) + 0.55, 0.6), radius: 0.3, fill: farbe.follower.lighten(92%),
      stroke: (paint: farbe.follower, thickness: 0.9pt, dash: "dashed"))
    rect((x(2) - 0.68, -0.75), (x(4) + 0.55, 0.75), radius: 0.3,
      stroke: (paint: farbe.leader, thickness: 0.9pt, dash: "dashed"))
    content((x(1), 0.95), text(size: 8.5pt, fill: farbe.follower)[Mehrheit A: 1, 2, 3])
    content((x(3) + 0.3, -1.1), text(size: 8.5pt, fill: farbe.leader)[Mehrheit B: 3, 4, 5])
    for i in range(5) {
      let c = if i == 2 { farbe.candidate } else if i < 2 { farbe.follower } else { farbe.leader }
      circle((x(i), 0), radius: 0.34, fill: c.lighten(75%), stroke: 0.8pt + c)
      content((x(i), 0), text(size: 9pt, weight: "bold", str(i + 1)))
    }
    content((x(4) + 1.2, 0.25), anchor: "west", text(size: 8.5pt, fill: farbe.candidate)[gemeinsam: Server 3])
    content((x(4) + 1.2, -0.3), anchor: "west", text(size: 8pt, fill: luma(80))[3 + 3 = 6 > 5 Mitglieder])
  }),
  caption: [Fünf Server, zwei Mehrheiten. Gleich welche drei Server man wählt: Mit jeder anderen Dreiergruppe teilen sie mindestens einen Server.],
) <abb-mehrheiten>

Diese Überschneidung trägt drei Mechanismen, die in den nächsten Kapiteln kommen:

- *Wahl:* Ein Leader braucht die Stimmen einer Mehrheit, und jeder Server stimmt pro Term nur einmal. Zwei Leader im selben Term bräuchten zwei Mehrheiten, und der gemeinsame Server hätte zweimal gestimmt (@kap-wahl).
- *Commit:* Ein Eintrag ist committed, wenn eine Mehrheit ihn gespeichert hat. Jeder künftige Leader braucht Stimmen von einer Mehrheit, also von mindestens einem Server, der den Eintrag hat. Die Wahlregel sorgt dafür, dass er den Eintrag dann auch selbst hat (@kap-sicherheit).
- *Lesen:* Bestätigt eine Mehrheit dem Leader seine Heartbeat-Runde, kann es keinen neueren Leader geben, denn dessen Wähler hätten den alten Term abgelehnt (@kap-clients).

#figure(
  table(
    columns: (auto, auto, auto, 1fr),
    align: (center, center, center, left),
    table.header[Server _n_][Mehrheit][Ausfälle][Bemerkung],
    [1], [1], [0], [kein Schutz, aber hammurabi läuft auch so],
    [2], [2], [0], [schlechter als einer: Jeder Ausfall hält alles an],
    [3], [2], [1], [die kleinste sinnvolle Größe],
    [4], [3], [1], [nicht besser als 3, braucht aber mehr Stimmen],
    [5], [3], [2], [übliche Größe für Produktion],
    [7], [4], [3], [selten: jeder Schreibzugriff wartet auf vier Platten],
  ),
  caption: [Wie viele Ausfälle ein Cluster verkraftet. Gerade Größen bringen nichts.],
) <tab-mehrheiten>

Im Code ist die Mehrheit eine einzige Funktion. Der Code von 2019 hatte sie aus der Zahl der Peers berechnet und lag für gerade Größen falsch; heute ist sie eine Zeile:

#auszug("include/hammurabi/raft/node.h", "std::size_t majority() const", zeilen: 1)

Gezählt werden die Server der aktuellen Konfiguration, die stimmberechtigt sind. Woher die Konfiguration kommt und wer nicht mitzählt, erklärt @kap-mitglieder.

== Warum ein Leader

Das bekannteste Konsensverfahren ist Paxos. Es gilt als schwer zu verstehen und noch schwerer vollständig umzusetzen, weil die Literatur vor allem die Einigung auf einen einzigen Wert beschreibt und vieles für ein ganzes Log offenlässt. Raft wurde 2014 ausdrücklich mit dem Ziel entworfen, verständlich zu sein @ongaro2014. Zwei Ideen tragen das:

- *Ein starker Leader.* Zu jeder Zeit nimmt höchstens ein Server pro Term Befehle an und legt ihre Reihenfolge fest. Einträge fließen nur vom Leader zu den Followern, nie umgekehrt. Damit entfällt die Frage, wessen Reihenfolge gilt.
- *Zerlegung.* Raft trennt das Problem in Teile, die man einzeln verstehen kann: Leader-Wahl (@kap-wahl), Log-Replikation (@kap-log) und die Sicherheitsregeln, die beide verbinden (@kap-sicherheit).

#entscheidung(
  [Raft als Konsensverfahren],
  lage: [hammurabi braucht Zustandsmaschinen-Replikation mit Persistenz. Das Projekt soll außerdem zeigen, dass man einen Konsensalgorithmus vollständig verstehen und erklären kann.],
  optionen: [Multi-Paxos; Viewstamped Replication; Raft; Primary-Backup ohne Konsens (ein fester Hauptserver, der seine Kopie weitergibt).],
  wahl: [Raft nach dem Papier @ongaro2014 und der Dissertation @ongaro2014diss, ohne fremde Bibliothek.],
  grund: [Raft ist vollständig spezifiziert: Figure 2 des Papiers listet jede Regel, und jede Regel hat in hammurabi eine Funktion und einen Test (`docs/PLAN.md`, Anhang A). Es gibt reife Vorbilder wie etcd/raft @etcdraft. Primary-Backup braucht für den Wechsel des Hauptservers selbst wieder Konsens.],
  preis: [Alle Schreibzugriffe laufen über einen Server. Fällt der Leader aus, steht das System für eine Wahl still, in hammurabi einige hundert Millisekunden.],
)

#fragen(
  [Warum genügt es nicht, dass jede Kopie alle Schreibzugriffe bekommt?],
  [Nenne zwei Stellen in hammurabi, an denen die Forderung nach einer deterministischen Zustandsmaschine das Design bestimmt hat.],
  [Was ist der Unterschied zwischen einer Sicherheits- und einer Lebendigkeitseigenschaft? Gib für beide ein Beispiel aus Raft.],
  [Warum widerspricht Raft nicht dem Satz von Fischer, Lynch und Paterson?],
  [Ein Cluster hat vier Server. Wie viele dürfen ausfallen? Warum ist ein Cluster aus drei Servern genauso ausfallsicher?],
  [Begründe in einem Satz, warum zwei Mehrheiten derselben Server sich immer überschneiden.],
)
