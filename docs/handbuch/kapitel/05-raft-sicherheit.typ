#import "../vorlage.typ": *

= Raft III: Warum Raft sicher ist <kap-sicherheit>

Die beiden letzten Kapitel haben die Regeln von Raft beschrieben: wie gewählt wird, wie Logs repliziert werden, wann ein Eintrag committed ist. Dieses Kapitel zeigt, warum diese Regeln zusammen genügen. Es beweist die fünf Garantien, auf denen alles ruht, erklärt, warum ein Server Term, Stimme und Log auf die Platte schreiben muss, und grenzt ab, was Raft nicht verspricht.

== Die fünf Garantien

Das Raft-Papier fasst die Sicherheit in fünf Eigenschaften zusammen @ongaro2014[Fig. 3]. Sie gelten zu jedem Zeitpunkt, unter allen Fehlern des Fehlermodells (@tab-fehlermodell).

#figure(
  table(
    columns: (1.1fr, 1.9fr, 1.6fr, 1.9fr),
    table.header[Eigenschaft][Aussage][Warum sie gilt][Geprüft in hammurabi],
    [*Election Safety*], [In jedem Term gibt es höchstens einen Leader.], [Eine Stimme pro Term, gespeichert; Mehrheiten überschneiden sich.], [`observe_leader`, nach jedem Simulationsschritt],
    [*Leader Append-Only*], [Ein Leader überschreibt und löscht nie Einträge in seinem Log, er hängt nur an.], [Nur `handle(append_entries)` kürzt das Log, und das läuft nie im Leader.], [durch Konstruktion; `assert` in Zeile #zeile("src/raft/node.cpp", "assert(!std::holds_alternative<leader_state>(role_));", nach: "void node::handle(node_id from, const append_entries& m) {")],
    [*Log Matching*], [Haben zwei Logs an einem Index Einträge mit demselben Term, sind sie bis zu diesem Index gleich.], [Die Konsistenzprüfung (@kap-log).], [`check_log_matching`, nach jedem Schritt für jedes Paar],
    [*Leader Completeness*], [Ist ein Eintrag in einem Term committed, steht er im Log jedes Leaders eines späteren Terms.], [Die Abstimmungsregel und die Commit-Regel zusammen.], [`check_leader_completeness`, bei jedem neuen Leader],
    [*State Machine Safety*], [Hat ein Server den Eintrag an Index _i_ angewendet, wendet kein Server an _i_ einen anderen an.], [Folgt aus Log Matching und Leader Completeness.], [`observe_committed`, für jeden herausgegebenen Eintrag],
  ),
  caption: [Die Sicherheitseigenschaften von Raft. Die letzte ist die, auf die es ankommt: Alle Zustandsmaschinen führen dieselben Befehle in derselben Reihenfolge aus. Die anderen sind Stufen auf dem Weg dorthin.],
) <tab-garantien>

Die Simulation prüft vier davon nach jedem Schritt (@kap-tests). Ein Verstoß bricht den Test sofort ab und nennt Knoten, Term und Index. Leader Append-Only folgt aus dem Aufbau des Codes: `truncate_log_from` wird nur in `handle(append_entries)` gerufen, und dessen erste Zeile stellt sicher, dass der Knoten kein Leader ist.

== Election Safety

*Behauptung:* In keinem Term gibt es zwei Leader.

*Beweis.* Ein Candidate wird nur Leader, wenn eine Mehrheit für ihn stimmt. Gäbe es in Term _T_ zwei Leader, hätten zwei Mehrheiten in Term _T_ gestimmt, für zwei verschiedene Candidates. Zwei Mehrheiten haben mindestens einen Server gemeinsam (@abb-mehrheiten). Dieser Server hätte in Term _T_ zweimal gestimmt. Das verbietet `voted_for`: Ein Server stimmt pro Term nur für einen Candidate (@kap-wahl). #h(1fr) $square$

Der Beweis stützt sich darauf, dass ein Server seine Stimme nie vergisst, auch nicht bei einem Absturz. Deshalb schreibt `handle(request_vote)` die Stimme auf die Platte, bevor die Antwort hinausgeht. Was ohne das passiert, zeigt @abb-vergessen1 weiter unten.

== Leader Completeness

Diese Eigenschaft ist das Herz von Raft. Sie sagt: Was einmal committed ist, geht nie verloren, denn jeder künftige Leader hat es, und das Log des Leaders gilt.

*Behauptung:* Ist ein Eintrag _e_ in Term _T_ committed, steht _e_ im Log jedes Leaders eines Terms größer als _T_.

„In Term _T_ committed“ heißt nach der Commit-Regel (@kap-log-commit): Der Leader $L_T$ von Term _T_ hat einen Eintrag *seines eigenen Terms* auf eine Mehrheit gebracht, _e_ selbst oder einen späteren, der _e_ nach Log Matching mitnimmt. Der Einfachheit halber sei _e_ selbst dieser Eintrag.

*Beweis durch Widerspruch* @ongaro2014[§5.4.3]. Angenommen, es gibt einen späteren Leader ohne _e_. Sei $L_U$ der erste davon, Leader in Term $U > T$. Jeder Leader eines Terms zwischen _T_ und _U_ hat _e_ also noch.

+ $L_T$ hat _e_ auf einer Mehrheit gespeichert, und für $L_U$ hat eine Mehrheit gestimmt. Die beiden Mehrheiten haben einen Server _S_ gemeinsam (@abb-beweis).
+ _S_ hat _e_ angenommen, *bevor* er für $L_U$ stimmte. Andersherum hätte _S_ beim Abstimmen den Term _U_ übernommen und danach das AppendEntries von $L_T$ aus dem älteren Term _T_ abgelehnt.
+ _S_ hatte _e_ noch, als er für $L_U$ stimmte. Denn alle Leader zwischen _T_ und _U_ hatten _e_, Leader löschen nichts aus ihrem Log, und ein Follower löscht nur Einträge, die dem Log seines Leaders widersprechen.
+ _S_ hat für $L_U$ gestimmt, also war das Log von $L_U$ mindestens so aktuell wie das von _S_ (@tab-aktuell). Es gibt zwei Fälle:
  - *Gleicher letzter Term.* Dann ist das Log von $L_U$ mindestens so lang wie das von _S_. Beide letzten Einträge stammen aus demselben Term, also vom selben Leader, und nach Log Matching stimmen beide Logs bis zum Ende des Logs von _S_ überein. $L_U$ hat also _e_. Widerspruch.
  - *Höherer letzter Term bei $L_U$.* Der letzte Term von _S_ ist mindestens _T_, denn _S_ hat _e_ aus Term _T_, und die Terms in einem Log fallen nie. Der letzte Eintrag von $L_U$ stammt also aus einem Term, der größer ist als _T_ und kleiner als _U_. Der Leader, der ihn erzeugt hat, hatte _e_, und nach Log Matching hat dann auch $L_U$ den Eintrag _e_. Widerspruch. #h(1fr) $square$

#figure(
  cetz.canvas(length: 1cm, {
    import cetz.draw: *
    let x(i) = i * 1.5
    rect((x(0) - 0.55, -0.6), (x(2) + 0.55, 0.6), radius: 0.3, fill: farbe.disk.lighten(92%),
      stroke: (paint: farbe.disk, thickness: 0.9pt, dash: "dashed"))
    rect((x(2) - 0.68, -0.75), (x(4) + 0.55, 0.75), radius: 0.3,
      stroke: (paint: farbe.leader, thickness: 0.9pt, dash: "dashed"))
    content((x(1), 0.95), text(size: 8.5pt, fill: farbe.disk)[speichern _e_ in Term _T_])
    content((x(3) + 0.3, -1.1), text(size: 8.5pt, fill: farbe.leader)[stimmen in Term _U_ für $L_U$])
    for i in range(5) {
      let c = if i == 2 { farbe.candidate } else if i < 2 { farbe.disk } else { farbe.leader }
      circle((x(i), 0), radius: 0.36, fill: c.lighten(75%), stroke: 0.8pt + c)
      content((x(i), 0), text(size: 9pt, weight: "bold")[S#(i + 1)])
    }
    content((x(4) + 1.1, 0.2), anchor: "west", text(size: 8.5pt, fill: farbe.candidate)[_S_ = S3: hat _e_ und])
    content((x(4) + 1.1, -0.3), anchor: "west", text(size: 8.5pt, fill: farbe.candidate)[hat für $L_U$ gestimmt])
  }),
  caption: [Der Kern des Beweises. Die Mehrheit, die _e_ gespeichert hat, und die Mehrheit, die $L_U$ gewählt hat, teilen mindestens einen Server. Dessen Stimme bekommt nur, wessen Log mindestens so aktuell ist wie seins.],
) <abb-beweis>

#merke[Der zweite Fall zeigt, wozu die Commit-Regel aus @kap-log-commit da ist. Er braucht, dass _S_ einen Eintrag *aus Term _T_* hat, also dass $L_T$ einen Eintrag seines eigenen Terms committed hat. In @abb-figur8 (c) lag der Eintrag aus Term 2 zwar auf einer Mehrheit, aber der letzte Term von S3 war nur 2. S5 mit dem letzten Term 3 bekam die Stimme von S3, und der Leader von Term 3, S5 selbst, hatte den Eintrag nie. Genau hier bricht der Beweis, und genau das verhindert die Regel.]

== Log Matching und State Machine Safety

Log Matching wurde in @kap-log aus der Konsistenzprüfung hergeleitet. State Machine Safety folgt aus den beiden anderen:

*Behauptung:* Wendet ein Server den Eintrag an Index _i_ an, wendet kein Server an _i_ einen anderen an.

*Beweis.* Ein Server wendet einen Eintrag nur an, wenn er committed ist. Sein Log stimmt dann bis _i_ mit dem Log des Leaders überein, von dem er den Commit-Index erfahren hat. Für den Leader selbst ist das klar. Ein Follower übernimmt den Commit-Index nur so weit, wie das letzte AppendEntries sein Log geprüft hat (`min(leader_commit, last_verified)`, @kap-log), und bis dorthin ist sein Log nach Log Matching gleich dem des Leaders. Nach Leader Completeness haben alle späteren Leader denselben Eintrag an _i_. Also wenden alle Server an _i_ denselben Eintrag an, gleich unter welchem Leader sie es tun. #h(1fr) $square$

== Warum Raft auf die Platte schreiben muss

Alle Beweise oben setzen voraus, dass ein Server nicht vergisst, was er einmal gesagt hat: welche Stimme er gegeben hat und welche Einträge er bestätigt hat. Die Regeln in Figure 2 des Papiers teilen den Zustand eines Servers deshalb in zwei Teile:

- *Persistent:* der aktuelle Term, die Stimme (`votedFor`) und das Log. Sie stehen auf der Platte, *bevor* der Server auf irgendeine Nachricht antwortet.
- *Flüchtig:* der Commit-Index, `lastApplied` und beim Leader `nextIndex[]` und `matchIndex[]`. Sie dürfen verloren gehen und werden neu aufgebaut.

=== Zwei Beispiele

Was schiefgeht, wenn ein Server bei einem Neustart sein Gedächtnis verliert, zeigen zwei Beispiele aus dem Plan (Abschnitt 5.7). Im ersten vergisst A seine Stimme.

#figure(
  sequenz(
    (([A], farbe.follower), ([B], farbe.candidate), ([C], farbe.follower)),
    (
      (bei: 1, text: [Timeout: Term 5], farbe: farbe.candidate),
      (von: 1, nach: 0, text: [RequestVote(term 5)], farbe: farbe.candidate),
      (von: 1, nach: 2, text: [RequestVote(term 5)], farbe: farbe.candidate, verloren: true),
      (bei: 0, text: [Term 5, Stimme B, *nicht gespeichert*], farbe: farbe.fehler),
      (von: 0, nach: 1, text: [ja]),
      (bei: 1, text: [2 von 3: Leader in Term 5], farbe: farbe.leader),
      (bei: 0, text: [Absturz, Neustart: Term 0, keine Stimme], farbe: farbe.fehler),
      (bei: 2, text: [Timeout: Term 5], farbe: farbe.candidate),
      (von: 2, nach: 0, text: [RequestVote(term 5)], farbe: farbe.candidate),
      (von: 0, nach: 2, text: [ja]),
      (bei: 2, text: [2 von 3: Leader in Term 5], farbe: farbe.leader),
      (bei: 1, bis: 2, text: [zwei Leader in Term 5], farbe: farbe.fehler),
    ),
    breite: 3.6,
  ),
  caption: [Beispiel 1: Ein Server vergisst seine Stimme. Alle drei standen in Term 4. B gewinnt Term 5 mit der Stimme von A. A stürzt ab, kommt ohne Gedächtnis zurück und gibt C in demselben Term eine zweite Stimme. Election Safety ist verletzt; zwei Leader können sich gegenseitig Einträge überschreiben.],
) <abb-vergessen1>

Dieses Beispiel ist als Test ausführbar: `persistence: a node that forgets its vote lets two leaders win the same term` in `tests/sim/sim_tests.cpp` spielt es Nachricht für Nachricht nach. Startet A von seiner eigenen Platte, lehnt er C ab. Startet A mit einer leeren Platte, gewinnt C, und der Invariantenprüfer meldet zwei Leader in Term 5. Der Test erwartet diese Meldung; er beweist damit auch, dass der Prüfer anschlägt (@kap-tests).

Im zweiten Beispiel vergisst B einen Eintrag, den er schon bestätigt hat.

#figure(
  sequenz(
    (([A], farbe.leader), ([B], farbe.follower), ([C], farbe.follower)),
    (
      (bei: 0, text: [Leader: hängt `x` an], farbe: farbe.leader),
      (von: 0, nach: 1, text: [AppendEntries(`x`)], farbe: farbe.leader),
      (von: 0, nach: 2, text: [AppendEntries(`x`)], farbe: farbe.leader, verloren: true),
      (bei: 1, text: [`x` im Log, *nicht gespeichert*], farbe: farbe.fehler),
      (von: 1, nach: 0, text: [ok, bis `x`]),
      (bei: 0, text: [A und B: Mehrheit, `x` committed, Client: „ok“], farbe: farbe.disk),
      (bei: 1, text: [Absturz, Neustart: Log ohne `x`], farbe: farbe.fehler),
      (bei: 0, text: [Absturz], farbe: farbe.fehler),
      (bei: 2, text: [Timeout: neue Wahl], farbe: farbe.candidate),
      (von: 2, nach: 1, text: [RequestVote], farbe: farbe.candidate),
      (von: 1, nach: 2, text: [ja]),
      (bei: 2, text: [Leader ohne `x`], farbe: farbe.leader),
      (bei: 1, bis: 2, text: [`x` ist für immer verloren], farbe: farbe.fehler),
    ),
    breite: 3.6,
  ),
  caption: [Beispiel 2: Ein Server vergisst einen bestätigten Eintrag. Der Client hat „ok“ bekommen für einen Schreibzugriff, den es nicht mehr gibt. Leader Completeness ist verletzt.],
) <abb-vergessen2>

#merke[Ein Server, der ohne seinen persistenten Zustand neu startet, ist ein neuer Server, der sich als alter ausgibt. Neue Server kann Raft nur über eine Änderung der Mitgliedschaft sicher aufnehmen, und die gibt es in hammurabi nicht. Wer das Datenverzeichnis eines Servers löscht, bricht deshalb die Garantien.]

Auch der Term allein muss erhalten bleiben. Fällt ein Server nach einem Neustart in einen alten Term zurück, nimmt er wieder AppendEntries eines abgesetzten Leaders an und hilft ihm, Einträge zu committen, die der neue Leader nicht hat. Die Stimme ergibt ohnehin nur zusammen mit ihrem Term einen Sinn. hammurabi speichert beide deshalb gemeinsam als *Hard State*.

=== Was wann gespeichert wird

#figure(
  table(
    columns: (1.1fr, 1.6fr, 1.6fr, 1.6fr),
    table.header[Was][Wann es sich ändert][Muss gespeichert sein, bevor …][Funktion],
    [Term und Stimme (Hard State)], [ein höherer Term auftaucht, eine Stimme vergeben wird, eine Wahl beginnt], [irgendeine Nachricht hinausgeht], [`adopt_term`, `handle(request_vote)`, `become_candidate`],
    [neue Log-Einträge], [der Leader einen Befehl annimmt; ein Follower AppendEntries annimmt], [der Leader sich zur Mehrheit zählt; der Follower „ok“ sagt], [`append_to_log`],
    [Kürzen des Logs], [ein Follower einen widersprüchlichen Eintrag findet], [der Follower antwortet], [`truncate_log_from`],
    [Snapshot], [die Schicht darüber kompaktiert; ein Follower installiert den Snapshot des Leaders (@kap-snapshots)], [die Einträge, die er ersetzt, verworfen werden; der Follower „fertig“ sagt], [`compact`, `install`],
  ),
  caption: [„Erst speichern, dann reden.“ Was gespeichert werden muss, und bis wann.],
) <tab-persistenz>

Im Kern von hammurabi ergibt sich diese Reihenfolge von selbst. Der Knoten ruft die Speicherschnittstelle synchron auf, während er ein Ereignis bearbeitet; die Datei-Implementierung kehrt erst nach `fsync` zurück. Nachrichten dagegen sammelt der Knoten nur in `out_`. Hinaus gehen sie erst, wenn der Host sie mit `take_output()` abholt, und dann sind die Daten schon auf der Platte (@abb-reihenfolge). Die Schnittstelle ist klein:

#auszug("include/hammurabi/raft/node.h", "class storage {")

#figure(
  diagram(
    spacing: (9mm, 6mm),
    node-stroke: 0.6pt,
    node-corner-radius: 3pt,
    node((0, 0), [Ereignis\ `receive(m)`], fill: hell(farbe.netz), stroke: farbe.netz, width: 26mm),
    node((1, 0), [Platte: `append`,\ zurück nach `fsync`], fill: hell(farbe.disk), stroke: farbe.disk, width: 36mm),
    node((2, 0), [Antwort nach\ `out_.messages`], fill: hell(farbe.follower), stroke: farbe.follower, width: 28mm),
    node((3, 0), [Host: `take_output()`,\ dann senden], fill: hell(farbe.netz), stroke: farbe.netz, width: 32mm),
    edge((0, 0), (1, 0), "-|>"),
    edge((1, 0), (2, 0), "-|>"),
    edge((2, 0), (3, 0), "-|>"),
  ),
  caption: [Erst speichern, dann reden: Innerhalb eines Ereignisses schreibt der Knoten zuerst auf die Platte. Nachrichten verlassen ihn erst danach, über `take_output()`.],
) <abb-reihenfolge>

=== Was nicht gespeichert wird

- *Der Commit-Index.* Nach einem Neustart beginnt er bei 0. Ein Follower erfährt ihn mit dem nächsten AppendEntries vom Leader. Wird der Server selbst Leader, findet er ihn, sobald sein No-op committed ist (@kap-log-commit). Ein zu kleiner Commit-Index ist nie falsch, nur langsam.
- *`handed_out_` und die Zustandsmaschine.* Die Key-Value-Daten und die Client-Sessions speichert hammurabi nicht laufend, nur von Zeit zu Zeit als Snapshot (@kap-snapshots). Nach einem Neustart setzt die Zustandsmaschine aus dem Snapshot neu auf; ohne Snapshot beginnt sie leer. Sobald der Commit-Index wieder wächst, gibt der Knoten die committeten Einträge dahinter noch einmal heraus, und die Replica wendet sie erneut an. Das Anwenden ist deterministisch, dieselben Einträge in derselben Reihenfolge ergeben denselben Zustand. Man nennt das *Replay*.
- *Rolle, Timer und Leader-Zustand.* Jeder Server startet als Follower. `next_index`, `match_index` und die Lese-Runden baut ein neuer Leader ohnehin frisch auf.

Der Preis des Replays: Ohne Snapshots wüchse das Log und mit ihm die Zeit für den Neustart, ohne Grenze. Mit Snapshots wendet ein Neustart nur die Einträge seit dem letzten Snapshot an (@kap-snapshots).

== Was Raft nicht verspricht: Lebendigkeit

Sicherheit gilt immer. Fortschritt gibt es nur, wenn eine Mehrheit läuft, sich gegenseitig erreicht und Nachrichten schneller ankommen, als die Election Timeout abläuft (@kap-wahl). Fehlt das, steht der Cluster, aber er widerspricht sich nicht. Drei Fälle verdienen einen genaueren Blick.

*Geteilte Stimmen.* Beginnen zwei Server gleichzeitig eine Wahl, gewinnt vielleicht keiner. Die zufälligen Timeouts machen es unwahrscheinlich, dass das lange so bleibt (@abb-timeouts).

*Ein abgeschnittener Leader.* Ein Leader, der nur noch eine Minderheit erreicht, merkt das nicht. Er bleibt Leader seines alten Terms, kann aber nichts mehr committen; die Mehrheit wählt derweil einen neuen Leader. Clients, die den alten fragen, bekommen keine Antwort und versuchen nach einer Wartezeit einen anderen Server (@kap-netz). Lesen kann der alte Leader auch nicht mehr: ReadIndex verlangt die Bestätigung einer Mehrheit (@kap-clients-readindex).

*Ein Störenfried.* Ein Server, der eine Weile vom Netz getrennt war, beginnt eine Wahl nach der anderen und zählt dabei seinen Term hoch. Kommt er zurück, ignorieren Leader und Follower zwar seine Bitte um Stimmen, solange sie vom Leader hören (Regel 6, @kap-mitglieder-regel6). Aber der Leader schickt ihm Heartbeats, und seine Antwort trägt den höheren Term: Der Leader tritt zurück (@abb-stoerer). Haben die anderen in der Zwischenzeit weiter committet, ist sein Log veraltet, und er kann nicht gewinnen; eine Wahl kostet er den Cluster trotzdem.

#figure(
  sequenz(
    (([S1], farbe.leader), ([S2], farbe.follower), ([S3], farbe.candidate)),
    (
      (bei: 2, text: [vom Netz getrennt: Term 3, 4, 5, 6 …], farbe: farbe.candidate),
      (bei: 0, bis: 1, text: [S1 und S2 committen weiter in Term 2], farbe: farbe.leader),
      (bei: 2, text: [wieder verbunden], farbe: farbe.netz),
      (von: 2, nach: 0, text: [RequestVote(term 7) an S1 und S2], farbe: farbe.candidate),
      (bei: 0, bis: 1, text: [ignoriert: S1 und S2 hören den Leader], farbe: farbe.leader),
      (von: 0, nach: 2, text: [AppendEntries(term 2)], farbe: farbe.leader),
      (von: 2, nach: 0, text: [nein, Term 7]),
      (bei: 0, text: [Term 7: Follower], farbe: farbe.follower),
      (bei: 0, text: [Timeout: Term 8, Leader], farbe: farbe.leader),
    ),
    breite: 3.6,
  ),
  caption: [Ein Störenfried. S3 kommt mit Term 7 zurück. Seine Bitte um Stimmen bleibt unbeantwortet, aber seine Antwort auf den nächsten Heartbeat zwingt S1 zum Rücktritt, obwohl er gesund war; der Cluster hat eine Election Timeout lang keinen Leader. PreVote würde das verhindern; hammurabi hat es nicht.],
) <abb-stoerer>

Die Dissertation von Ongaro beschreibt dagegen *PreVote*: Ein Server fragt erst unverbindlich, ob er eine Wahl gewinnen könnte, und erhöht seinen Term nur bei einer Mehrheit von Zusagen @ongaro2014diss[§9.6]. Das ändert nur die Lebendigkeit, an der Sicherheit ändert es nichts.

== Was hammurabi weglässt

Raft ist mehr als das, was hammurabi umsetzt. Die Teile, die fehlen, sind bewusst weggelassen; keiner ist für die Sicherheit nötig.

#figure(
  table(
    columns: (1.2fr, 2.6fr, 1.6fr),
    table.header[Teil][Was er bringt][Quelle],
    [Joint Consensus], [Mehrere Server in einer Änderung austauschen. hammurabi ändert einen Voter auf einmal (@kap-mitglieder-aendern).], [@ongaro2014[§6]],
    [Leadership Transfer], [Ein Leader übergibt sein Amt gezielt, etwa bevor er sich entfernt oder angehalten wird.], [@ongaro2014diss[§3.10]],
    [PreVote], [Ein zurückkehrender Server stört den Leader nicht mehr (@abb-stoerer).], [@ongaro2014diss[§9.6]],
    [CheckQuorum], [Ein Leader, der keine Mehrheit mehr erreicht, tritt von selbst zurück.], [@ongaro2014diss[§6.2]],
    [Leases], [Lesen ganz ohne Nachrichten, erkauft mit Annahmen über Uhren.], [@ongaro2014diss[§6.4.1]],
  ),
  caption: [Was hammurabi von Raft nicht umsetzt. Mehr dazu in @kap-grenzen.],
) <tab-weggelassen>

#fragen(
  [Election Safety stützt sich auf zwei Dinge. Welche? Was passiert, wenn eines davon fehlt?],
  [Im Beweis für Leader Completeness: Warum muss der Server _S_ den Eintrag _e_ angenommen haben, *bevor* er für $L_U$ stimmte?],
  [An welcher Stelle braucht der Beweis die Commit-Regel „nur Einträge des eigenen Terms durch Zählen“?],
  [Ein Server verliert bei einem Neustart nur seinen Term, behält aber Stimme und Log. Was kann passieren?],
  [Warum muss der Commit-Index nicht gespeichert werden? Woher kennt ein neu gestarteter Server ihn wieder?],
  [hammurabi speichert die Key-Value-Daten nicht auf der Platte. Warum sind sie nach einem Neustart trotzdem wieder da?],
  [Ein Server war zehn Sekunden lang vom Netz getrennt. Was passiert, wenn er zurückkommt? Kann er Leader werden?],
)
