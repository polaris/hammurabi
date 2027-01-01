#import "../vorlage.typ": *

= Grenzen und Ausblick <kap-grenzen>

hammurabi soll richtig und erklärbar sein, nicht vollständig und nicht schnell. Dieses Kapitel sagt ehrlich, was es nicht kann, und skizziert für die wichtigsten Lücken, wie man sie schließen würde und welche Stellen im Code das berührt.

== Was hammurabi nicht kann

#let gruppe(titel) = table.cell(colspan: 3, fill: hell(farbe.akzent), text(weight: "bold", titel))

#figure(
  table(
    columns: (2.4fr, 3fr, 1.6fr),
    table.header[Grenze][Folge][Abhilfe],
    gruppe[Betrieb],
    [Keine Kennung des Clusters.], [Ein Server eines anderen Clusters, dessen Id hier kein Mitglied ist, wird als Fremder gehört. Schickt er, falsch eingerichtet, hierher, kann er die Logs dieses Clusters durcheinanderbringen (@kap-mitglieder-fremde).], [Cluster-Id im Umschlag],
    [Höchstens 10~000 Sessions.], [Der Client mit der am längsten unbenutzten Session bekommt `session_expired`, also `outcome_unknown`.], [größere Grenze],
    [Höchstens 1 KiB pro Anfrage.], [Größere Werte werden abgewiesen, weil ein Eintrag in ein Datagramm passen muss.], [Raft über TCP],
    [Eine Konfiguration muss in einen Eintrag passen.], [Jedes Mitglied kostet 13 Byte und seine beiden Adressen. Mit Adressen wie `127.0.0.1:7001` passen gut 30 Mitglieder in 1300 Byte; eine Änderung darüber hinaus ergibt `invalid_change` (@kap-tests-chaos-mitglieder).], [Raft über TCP],
    [Nach `add-node` muss der Betreiber warten.], [„ok“ heißt nur: Learner. Wer danach Voter entfernt, bevor die neuen befördert sind, landet womöglich bei einem einzigen Voter, dessen Entfernung der Leader ablehnt, oder bei zweien, von denen keiner ausfallen darf (@kap-mitglieder-admin).], [`add-node` wartet auf die Beförderung, oder `remove-node` warnt],
    gruppe[Snapshots],
    [Ein Snapshot hält den Server an.], [Serialisieren, Schreiben und `fsync` laufen auf dem einzigen Thread. Bei großem Zustand antwortet der Server so lange nicht; ist er Leader, beginnen seine Follower vielleicht eine Wahl.], [Snapshot im Hintergrund, aus einer Kopie des Zustands],
    [Der Zustand liegt zweimal im Speicher.], [Der Knoten hält den letzten Snapshot als Bytes, um ihn verschicken zu können, und die Zustandsmaschine ihren Zustand.], [den Snapshot beim Verschicken aus der Datei lesen],
    [Ein Follower hinter dem Snapshot bekommt ihn ganz.], [Auch wenn ihm nur wenige Einträge fehlen, die der Leader gerade kompaktiert hat.], [einige Einträge vor dem Snapshot behalten],
    [Ein Stück pro Rundreise.], [Ein Snapshot von 1~MB braucht rund 800 Rundreisen.], [mehrere Stücke unterwegs],
    gruppe[Verfügbarkeit],
    [Ein zurückkehrender Server stört.], [Seine Bitte um Stimmen ignorieren die anderen (Regel 6), aber seine Antwort auf einen Heartbeat setzt den Leader ab; eine unnötige Wahl folgt (@abb-stoerer).], [PreVote],
    [Ein Leader, der sich entfernt, hinterlässt eine Lücke.], [Nach dem Commit tritt er zurück, und eine Election Timeout lang hat der Cluster keinen Leader (@kap-mitglieder-selbst).], [Leadership Transfer],
    [Ein früherer Voter wirbt, bis man ihn anhält.], [Erfährt er nicht, dass seine Entfernung committed ist, bittet er nach Regel 8 weiter um Stimmen, in immer höheren Terms. Regel 6 hält ihn von einem Cluster mit Leader fern; während einer Wahl treibt er die Terms hoch (@kap-mitglieder-regel8).], [entfernte Server gleich anhalten; PreVote],
    [Ein Learner, der nie aufholt, bleibt Learner.], [Er zählt nicht, bekommt aber weiter das Log, bis man ihn entfernt.], [Aufholen in Runden prüfen @ongaro2014diss[§4.2.1]],
    [Ein isolierter Leader merkt nichts.], [Er nimmt weiter Anfragen an, die nie committet werden; ein Client merkt es erst, wenn sein Versuch abläuft.], [CheckQuorum],
    gruppe[Leistung],
    [Ein `fsync` pro Vorschlag.], [Der Leader schreibt jeden Befehl einzeln fest; die Platte begrenzt den Durchsatz.], [Group Commit],
    [Kein Pipelining.], [Jede AppendEntries beginnt bei `next_index`. Bis eine Antwort kommt, tragen alle Nachrichten an einen Follower dieselben Einträge: höchstens etwa 1300 Byte Neues pro Hin und Zurück.], [Pipelining],
    [Lesen braucht eine Bestätigung der Mehrheit.], [Jedes `get` wartet auf eine Nachrichtenrunde zu einer Mehrheit.], [Leases],
    gruppe[Sicherheit gegen Angriffe],
    [Keine Authentifizierung, keine Verschlüsselung.], [Wer Datagramme mit gefälschter Absenderadresse schicken kann, kann sich als Server ausgeben. Jeder Client darf alles lesen und schreiben und die Mitglieder ändern.], [TLS, signierte Nachrichten],
    gruppe[Platte],
    [Bitfäule mitten im Log wird wie ein abgerissenes Ende behandelt.], [Bestätigte Einträge können auf einem Knoten verschwinden; das kann die Garantien verletzen (@kap-persistenz).], [beim Start anhalten],
    [Laufwerke, die bei `fsync` lügen.], [Dagegen hilft keine Software.], [verlässliche Hardware],
    gruppe[Tests],
    [Die Simulation verwendet `memory_storage`.], [Plattenfehler und abgerissene Enden prüfen nur Unit-Tests, nicht der Cluster unter Chaos.], [fehlerhafter Speicher in der Simulation],
    [Wenige Cluster mit gerader Knotenzahl.], [Feste Cluster prüft die Simulation mit 1, 3, 5 und 7 Knoten. Zwei und vier Mitglieder gibt es nur, während der Chaos-Test die Mitglieder ändert; der hält eins bis fünf, mehr als fünf prüft er nicht.], [feste Cluster mit 2, 4 und 6 Knoten, mehr Mitglieder im Chaos-Test],
    [Keine Messung der Testabdeckung.], [Welche Zweige die Simulation nie erreicht, ist unbekannt.], [`llvm-cov` in CI],
  ),
  caption: [Grenzen von hammurabi, nach Bereichen.],
) <tab-grenzen>

Keine dieser Grenzen ist ein Fehler im Sinne von @kap-sicherheit, bis auf eine: Bitfäule mitten im Log. Ein Knoten, der einen bestätigten Eintrag verliert, kann danach für einen Kandidaten stimmen, dem der Eintrag fehlt. Der Beweis für Leader Completeness setzt aber voraus, dass jeder Server der Commit-Mehrheit den Eintrag behält. hammurabi nimmt dieses Risiko bewusst in Kauf und dokumentiert es; die Abhilfe wäre einfach: beim Start anhalten, wenn mitten im Log ein Datensatz kaputt ist, wie etcd es tut.

== Ausblick

=== Mehr für die Mitglieder

*Joint Consensus* @ongaro2014[§6] erlaubte, mehrere Server in einer Änderung auszutauschen. Die Konfiguration bekäme eine zweite Liste von Votern, und solange beide gelten, bräuchte jede der drei Stellen, die zählen (Stimmen, Commits und Lesezugriffe, @kap-mitglieder-zaehlen), eine Mehrheit in jeder Liste. Der Leader hinge erst die gemeinsame Konfiguration an und, sobald sie committed ist, die neue.

*Leadership Transfer* @ongaro2014diss[§3.10] schlösse die Lücke, die ein Leader hinterlässt, wenn er sich entfernt (@kap-mitglieder-selbst) oder angehalten wird. Er nähme keine neuen Anfragen mehr an, brächte einen Follower auf den neuesten Stand und schickte ihm eine neue Nachricht, TimeoutNow. Der Follower begänne sofort eine Wahl. Sein RequestVote bräuchte ein Flag, das Regel 6 aufhebt, denn die anderen Follower haben eben noch vom Leader gehört @ongaro2014diss[§4.2.3].

Eine *Kennung des Clusters* machte Fremde ungefährlich (@kap-mitglieder-fremde). Beim Bootstrap zöge der Host eine Zufallszahl und schriebe sie mit der ersten Konfiguration in den Snapshot bei Index 0. Jeder Umschlag trüge sie, und der Host verwürfe Datagramme mit einer anderen. Ein neuer Server bekäme sie beim Start auf der Kommandozeile, etwa aus der Ausgabe von `hammurabi-cli members`.

=== PreVote und CheckQuorum

*PreVote* verhindert die Störung aus @abb-stoerer. Bevor ein Server seinen Term erhöht, fragt er unverbindlich, ob er gewinnen *könnte*. Ein Server sagt nur zu, wenn das Log des Fragenden aktuell genug ist @ongaro2014diss[§9.6] und er selbst seit einem Wahl-Timeout nichts vom Leader gehört hat. Die zweite Bedingung stammt aus @ongaro2014diss[§4.2.3]; erst beide zusammen halten auch einen Server fern, dessen Log noch aktuell ist. etcd etwa macht es so @etcdraft.

#figure(
  sequenz(
    (([S1, Leader in Term 3], farbe.leader), ([S2], farbe.follower), ([S5, war getrennt], farbe.candidate)),
    (
      (bei: 2, text: [Timeout abgelaufen; Term bleibt 3], farbe: farbe.candidate),
      (von: 2, nach: 0, text: [PreVote für Term 4], farbe: farbe.candidate),
      (von: 2, nach: 1, text: [PreVote für Term 4], farbe: farbe.candidate),
      (von: 0, nach: 2, text: [nein: ich bin Leader], farbe: farbe.leader),
      (von: 1, nach: 2, text: [nein: Leader gerade gehört], farbe: farbe.follower),
      (von: 0, nach: 2, text: [AppendEntries, Term 3], farbe: farbe.leader),
      (bei: 2, text: [folgt S1; niemand hat seinen Term erhöht], farbe: farbe.follower),
    ),
    breite: 3.6,
  ),
  caption: [PreVote: Der zurückgekehrte Server S5 erfährt, dass er nicht gewinnen kann, bevor er einen höheren Term verbreitet. Der Leader bleibt im Amt.],
) <abb-prevote>

An der Sicherheit ändert das nichts: Eine echte Wahl läuft danach genau wie heute. In hammurabi bräuchte es zwei neue Nachrichten und einen Zustand „Vorkandidat“ im `std::variant` der Rollen.

*CheckQuorum* ist das Gegenstück auf der Seite des Leaders. Hat er innerhalb eines Wahl-Timeouts von keiner Mehrheit gehört, tritt er von selbst zurück. Clients fänden den neuen Leader dann schneller, statt bei einem isolierten Leader auf eine Antwort zu warten, die nie kommt. Der Leader müsste sich dafür pro Follower merken, wann er zuletzt eine Antwort bekam.

=== Schneller werden

- *Group Commit.* Der Host könnte alle Anfragen eines Ticks sammeln und mit einem einzigen `append` und einem einzigen `fsync` anhängen. `node::propose` bekäme eine Variante für mehrere Befehle. Die Latenz stiege um höchstens einen Tick, der Durchsatz wüchse mit der Zahl gleichzeitiger Anfragen.
- *Pipelining.* Der Leader könnte `next_index` schon beim Senden vorrücken, statt auf die Antwort zu warten, und so mehrere Stapel unterwegs haben. Bei einer Ablehnung fiele er auf den Hinweis aus der Antwort zurück (@kap-log). Das verlangt Sorgfalt, weil Antworten vertauscht ankommen können.
- *Leases.* Ein Leader, dessen Mehrheit ihm zugesichert hat, eine Zeit lang keinen anderen zu wählen, könnte ohne Nachrichtenrunde lesen. Das ist nur richtig, wenn die Uhren der Server nicht zu weit auseinanderlaufen @ongaro2014diss[§6.4.1], eine Annahme, die ReadIndex nicht braucht.

=== Messen

Zwei Werkzeuge fehlen noch: ein Bericht über die Testabdeckung, der zeigt, welche Zweige die Simulation nie erreicht, und ein kleiner Lastgenerator, der Durchsatz und Latenz misst. Beide würden aus Vermutungen über die Leistung Zahlen machen, und jede der Verbesserungen oben ließe sich dann an ihnen messen.

#fragen(
  [Warum gefährdet Bitfäule mitten im Log die Sicherheit, obwohl die anderen Knoten den verlorenen Eintrag noch haben?],
  [Wie verhindert PreVote die Störung aus @abb-stoerer, und warum ändert es nichts an der Sicherheit?],
  [Warum schickt ein Leader ohne Pipelining einem Follower pro Hin und Zurück höchstens etwa 1300 Byte neue Einträge?],
  [Bei Leadership Transfer beginnt der Nachfolger sofort eine Wahl. Warum bräuchte sein RequestVote eine Ausnahme von Regel 6?],
)
