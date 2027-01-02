#import "../vorlage.typ": *
#let node-cpp = "src/raft/node.cpp"
#let node-h = "include/hammurabi/raft/node.h"
#let types-h = "include/hammurabi/raft/types.h"
#let host-cpp = "src/net/host.cpp"
#let replica-cpp = "src/replica/replica.cpp"
#let protocol-h = "include/hammurabi/kv/protocol.h"
#let client-cpp = "src/net/client.cpp"

= Mitglieder: Wer zum Cluster gehört <kap-mitglieder>

Bis hierher kannte jeder Server die Mitglieder des Clusters von der Kommandozeile, und sie änderten sich nie. Einen Server zu ersetzen hieß, den ganzen Cluster anzuhalten. Raft kann die Mitglieder im laufenden Betrieb ändern @ongaro2014[§6] @ongaro2014diss[§4]. Dieses Kapitel baut das in drei Teilen. Zuerst das Fundament: Die Mitglieder kommen aus dem Log und aus dem Speicher, nicht mehr von der Kommandozeile, und gezählt wird nur, wer stimmberechtigt ist. Dann die Änderungen selbst, ein Server auf einmal, mit den Regeln, die sie sicher machen. Zuletzt der Weg von außen: Ein Betreiber nimmt mit `hammurabi-cli` Server auf und entfernt sie. Die Simulation prüft am Ende alles zusammen, unter Chaos (@kap-tests-chaos-mitglieder).

== Die Idee <kap-mitglieder-idee>

Die Liste der Mitglieder heißt *Konfiguration*. Sie bestimmt, was eine Mehrheit ist, und auf Mehrheiten beruht jede Sicherheitsregel von Raft (@kap-grundlagen). Genau deshalb kann man sie nicht einfach austauschen: Die Server stellen nie im selben Augenblick um. Eine Weile zählen manche noch mit der alten Konfiguration und andere schon mit der neuen.

#figure(
  cetz.canvas(length: 1cm, {
    import cetz.draw: *
    let x(i) = i * 1.35
    rect((x(0) - 0.55, -0.6), (x(1) + 0.55, 0.6), radius: 0.3, fill: farbe.follower.lighten(92%),
      stroke: (paint: farbe.follower, thickness: 0.9pt, dash: "dashed"))
    rect((x(2) - 0.55, -0.6), (x(4) + 0.55, 0.6), radius: 0.3, fill: farbe.leader.lighten(92%),
      stroke: (paint: farbe.leader, thickness: 0.9pt, dash: "dashed"))
    content((x(0.5), 0.95), text(size: 8.5pt, fill: farbe.follower)[zählen mit {1, 2, 3}])
    content((x(3), 0.95), text(size: 8.5pt, fill: farbe.leader)[zählen mit {1, 2, 3, 4, 5}])
    for i in range(5) {
      let c = if i < 2 { farbe.follower } else { farbe.leader }
      circle((x(i), 0), radius: 0.34, fill: c.lighten(75%), stroke: 0.8pt + c)
      content((x(i), 0), text(size: 9pt, weight: "bold", str(i + 1)))
    }
    content((x(0.5), -1.0), text(size: 8pt, fill: farbe.follower)[1 und 2: zwei von drei])
    content((x(3), -1.0), text(size: 8pt, fill: farbe.leader)[3, 4 und 5: drei von fünf])
  }),
  caption: [Drei Server werden auf einen Schlag zu fünf. Für einen Moment zählen 1 und 2 noch mit der alten Konfiguration, 3, 4 und 5 schon mit der neuen. Beide Gruppen sind eine Mehrheit ihrer Konfiguration und haben keinen Server gemeinsam: Zwei Leader im selben Term wären möglich.],
) <abb-zwei-mehrheiten>

Das Paper bietet zwei Auswege. *Joint Consensus* geht über eine Zwischenkonfiguration, in der jede Entscheidung eine Mehrheit der alten _und_ eine der neuen Konfiguration braucht @ongaro2014[§6]. Einfacher ist es, *nur einen Server auf einmal* zu ändern @ongaro2014diss[§4.1]. Unterscheiden sich zwei Konfigurationen nur in einem Server, überschneidet sich jede Mehrheit der einen mit jeder Mehrheit der anderen. Dann kann es den Moment aus @abb-zwei-mehrheiten nicht geben:

#figure(
  table(
    columns: (1.6fr, 1fr, 1fr, 1fr, 1.4fr),
    align: (left, center, center, center, left),
    table.header[Von → nach][Mehrheit alt][Mehrheit neu][zusammen][Server insgesamt],
    [3 → 4], [2], [3], [5], [4: Überschneidung],
    [4 → 5], [3], [3], [6], [5: Überschneidung],
    [5 → 4], [3], [3], [6], [5: Überschneidung],
    table.cell(fill: hell(farbe.fehler))[3 → 5], table.cell(fill: hell(farbe.fehler))[2],
    table.cell(fill: hell(farbe.fehler))[3], table.cell(fill: hell(farbe.fehler))[5],
    table.cell(fill: hell(farbe.fehler))[5: keine],
  ),
  caption: [Zwei Mehrheiten überschneiden sich, wenn sie zusammen mehr Server zählen, als es gibt. Mit einem Server Unterschied ist das immer so, mit zweien nicht mehr.],
) <tab-ein-server>

Allgemein: Kommt zu $n$ Servern einer dazu, hat eine alte Mehrheit mindestens $floor(n\/2) + 1$ Server und eine neue mindestens $floor((n+1)\/2) + 1$. Zusammen sind das mindestens $n + 2$, es gibt aber nur $n + 1$ Server. Für das Entfernen gilt dasselbe in umgekehrter Richtung. Größere Änderungen werden zu einer Folge solcher Schritte. hammurabi baut keinen Joint Consensus; ein Server nach dem anderen ist einfacher und reicht.

Die Konfiguration ist selbst ein *Eintrag im Log*, mit eigener Art. So steht jede Änderung an einer festen Stelle zwischen den Befehlen, und jeder Server sieht dieselben Änderungen in derselben Reihenfolge. Acht Regeln aus dem Entwurf (PLAN.md, Abschnitt 5.14) machen das sicher und halten den Cluster in Gang; @tab-regeln zeigt, wo dieses Kapitel sie erklärt. Zwei davon gelten schon im Fundament:

- *Gültig ab dem Anhängen.* Ein Server benutzt die neueste Konfiguration in seinem Log, ob committed oder nicht. Schneidet er den Eintrag wieder ab, gilt die vorige.
- *Nachrichten sind unabhängig von der Konfiguration.* Ein Server nimmt Einträge von Servern an, die er nicht als Mitglieder kennt, und stimmt auch für sie. Ein Server, der zurückliegt, kennt den neuen Leader vielleicht noch nicht. Nur das Zählen richtet sich nach der Konfiguration: Stimmen, Commits und Bestätigungen für Lesezugriffe.

#figure(
  table(
    columns: (0.3fr, 2.2fr, 3fr, 0.9fr),
    table.header[][Regel][Weil][Mehr in],
    [1], [Eine Konfiguration gilt ab dem Anhängen.], [Der Commit ist kein Zeitpunkt, den alle Server kennen.], [@kap-mitglieder-idee],
    [2], [Eine Änderung auf einmal.], [Zwei offene Schritte könnten sich zu zwei Votern addieren.], [@kap-mitglieder-aendern],
    [3], [Erst ein Eintrag des eigenen Terms.], [Sonst verbinden sich Änderungen aus zwei Zweigen des Logs (der Fehler von 2015).], [@kap-mitglieder-2015],
    [4], [Neue Server beginnen als Learner.], [Ein leerer Voter hielte Commits auf, bis er aufgeholt hat.], [@kap-mitglieder-befoerdern],
    [5], [Ein Leader, der sich entfernt, führt bis zum Commit weiter.], [Jemand muss den Eintrag verteilen und zählen.], [@kap-mitglieder-selbst],
    [6], [RequestVote wird ignoriert, solange ein Leader lebt.], [Ein entfernter Server erfährt nichts von seiner Entfernung und wirbt um Stimmen.], [@kap-mitglieder-regel6],
    [7], [Nachrichten gelten unabhängig von der Konfiguration.], [Ein Server, der zurückliegt, kennt den neuen Leader vielleicht noch nicht.], [@kap-mitglieder-idee],
    [8], [Ein früherer Voter wirbt um Stimmen, bis seine Entfernung committed ist.], [Vielleicht kann nur er gewählt werden, denn die anderen brauchen noch seine Stimme.], [@kap-mitglieder-regel8],
  ),
  caption: [Die Regeln für Änderungen der Mitglieder, nach PLAN.md, Abschnitt 5.14.],
) <tab-regeln>

#entscheidung(
  [Gültig ab dem Anhängen],
  lage: [Ein Server hat einen Konfigurationseintrag im Log, der noch nicht committed ist. Er muss entscheiden, mit welcher Konfiguration er zählt.],
  optionen: [(a) Die neue Konfiguration gilt erst, wenn ihr Eintrag committed ist. (b) Sie gilt, sobald der Eintrag im Log steht; wird er abgeschnitten, gilt wieder die vorige.],
  wahl: [(b), wie in der Dissertation @ongaro2014diss[§4.1].],
  grund: [Mit (a) stellt ein Server um, wenn er vom Commit erfährt. Das geschieht auf jedem Server zu einer anderen Zeit, und nach einem Neustart weiß er es nicht mehr, denn der Commit-Index steht nicht auf der Platte (@tab-knoten-zustand). Der Leader wüsste nie, wann eine Mehrheit umgestellt hat. Begänne er die nächste Änderung zu früh, zählten manche Server noch mit einer Konfiguration, die sich von der neuesten um zwei Server unterscheidet, und zwei Mehrheiten ohne gemeinsamen Server wären wieder möglich. Mit (b) hängt die Konfiguration nur am Log, und das steht auf der Platte. Ist ihr Eintrag committed, hat ihn eine Mehrheit und zählt schon nach ihm; wer ihn nicht hat, gewinnt keine Wahl mehr, denn sein Log ist veraltet. Von da an ist die nächste Änderung sicher.],
  preis: [Ein Server kann mit einer Konfiguration zählen, die nie committed wird. Der Kern muss sie beim Kürzen des Logs zurücknehmen können.],
)

Wer in der Konfiguration steht, ist ein *Voter* oder ein *Learner*. Ein Learner bekommt das Log wie jeder Follower, stimmt aber nicht und zählt für keine Mehrheit. Ein neuer Server wird zuerst Learner, bis er aufgeholt hat (@kap-mitglieder-befoerdern). Für das Fundament zählt nur: Learner gibt es, und sie zählen nicht.

== Konfigurationen im Kern <kap-mitglieder-kern>

Ein Mitglied hat eine Id, zwei Adressen und ein Flag:

#auszug(types-h, "// One server of the cluster", bis: ("struct configuration {", "}"))

- *Adressen als Text.* `raft_address` und `client_address` haben die Form `HOST:PORT`. Der Kern liest sie nie; er gibt sie nur weiter. Der Host schickt Datagramme an die Raft-Adresse (@kap-mitglieder-host), und die Replica nennt die Client-Adresse des Leaders in ihren Umleitungen.
- *Aufsteigende Ids, jede einmal.* Der Decoder nimmt nur solche Listen an (Zeile #zeile("src/raft/codec.cpp", "if (m.id == 0 || (!config.members.empty() && m.id <= config.members.back().id)) {")). So hat jede Konfiguration genau eine Kodierung, wie der Zustand eines Snapshots (@kap-snapshots-zustand), und der Fuzzer kann auch hier streng auf Hin und Zurück prüfen.
- *Der Eintrag.* Ein Eintrag der Art `configuration` (3) trägt die kodierte Konfiguration als Daten (@tab-fmt-konfiguration). Weil ein Server den Eintrag benutzt, sobald er ihn hat, lehnt der Decoder einen Konfigurationseintrag ab, dessen Daten keine gültige Konfiguration sind (Zeile #zeile("src/raft/codec.cpp", "if (entry.kind == entry_kind::configuration && !decode_configuration(entry.data)) {")). Ein Server soll nie einen Eintrag halten, nach dem er nicht zählen kann.

Der Knoten hält seine aktuelle Konfiguration in `configuration_` und den Index, aus dem sie stammt, in `configuration_index_`. Beide sind abgeleitet: aus dem neuesten Konfigurationseintrag im Log, sonst aus dem Snapshot, der seit diesem Kapitel eine Konfiguration mitträgt (@kap-mitglieder-snapshots). Gesucht wird rückwärts:

#auszug(node-cpp, "std::pair<configuration, log_index> node::configuration_at(log_index index) const {")

Neu berechnet wird die Konfiguration nur, wenn sich etwas ändern kann: beim Start, wenn ein Konfigurationseintrag angehängt wird, wenn das Kürzen ihren Eintrag entfernt und wenn ein Snapshot installiert wird. Der Kern sucht also nicht bei jedem Eintrag:

#auszug(node-cpp, "void node::truncate_log_from(log_index index) {", bis: ("void node::append_to_log(std::span<const log_entry> entries) {", "}"))

#figure(
  logbild(
    (
      ([vorher], (1, (t: 1, c: [+6]))),
      ([nachher], (1, 2)),
    ),
    breite: 0.9,
    hervor: ((0, 2),),
  ),
  caption: [Follower 2 von {1, …, 5} bekommt von Leader 1 aus Term 1 dessen No-op und einen Eintrag, der Server 6 als Learner aufnimmt. Sofort zählt er mit {1, …, 5, 6 (Learner)}. Den Eintrag haben nur 1 und 2, eine Minderheit; 3, 4 und 5 wählen 3 zum Leader von Term 2. Dessen No-op ersetzt den Eintrag an Index 2, und für Follower 2 gilt wieder die erste Konfiguration, die aus dem Snapshot bei Index 0.],
) <abb-konfig-kuerzen>

Ein Leader muss seine eigenen Tabellen nachführen, wenn sich seine Konfiguration ändert: `next_index` und `match_index` für jedes neue Mitglied, und wer gegangen ist, fällt heraus. Das erledigt `sync_peers`, aufgerufen von `set_configuration` und beim Amtsantritt:

#auszug(node-cpp, "void node::set_configuration(", bis: ("void node::sync_peers() {", "}"))

Ein neues Mitglied beginnt wie jeder Follower eines neuen Leaders: mit `next_index` hinter dem Log und `match_index` 0. Die Konsistenzprüfung findet dann die Stelle, ab der es Einträge braucht (@kap-log). Antworten von Servern, die nicht in den Tabellen stehen, ignoriert der Leader, wie bisher Antworten von Fremden.

== Wer zählt <kap-mitglieder-zaehlen>

Die Mehrheit ist jetzt eine Mehrheit der Voter. Die beiden Zeilen in `node.h` tragen alles Weitere:

#auszug(node-h, "// Only voters count (section 5.14)", zeilen: 3)

Vier Stellen zählen, und alle fragen `is_voter`:

- *Stimmen.* `become_leader_if_won` zählt nur die Stimmen von Votern. Die Menge `votes` nimmt jede Stimme auf, aber eine Stimme von einem Learner oder von einem Server außerhalb der Konfiguration bringt keinen Candidate ans Ziel. Gefragt werden ohnehin nur Voter (Zeile #zeile(node-cpp, "if (m.id != cfg_.self && m.voter) {")).
- *Commits.* `maybe_advance_commit` nimmt die `match_index` der Voter, und die eigene letzte Position nur, wenn der Leader selbst Voter ist:

#auszug(node-cpp, "void node::maybe_advance_commit() {", bis: "std::ranges::sort(matched, std::greater{});")

- *Lesezugriffe.* `confirmed` zählt für ReadIndex nur die Runden von Votern (@kap-clients-readindex), und den Leader selbst nur, wenn er Voter ist.
- *Wahlen.* Nur ein Voter beginnt eine Wahl, mit einer Ausnahme, Regel 8 (@kap-mitglieder-regel8). Ein Learner, oder ein Server ohne Konfiguration, setzt seinen Timer zurück und wartet (Zeile #zeile(node-cpp, "if (may_campaign()) {")). Ein Learner soll den Cluster nicht stören; er ist Mitglied, um aufzuholen, ohne dass sich eine Mehrheit ändert. Jede Wahl, die er begänne, erhöhte den Term und setzte den Leader ab, etwa weil der Learner eine Weile nichts gehört hat. Gewänne er, führte den Cluster ein Server, der in keiner seiner Mehrheiten zählt.

Gesendet wird an alle: `broadcast_append_entries` schickt jedem Mitglied außer sich selbst Einträge, Voter wie Learner (Zeile #zeile(node-cpp, "for (const auto& m : configuration_.members) { // voters and learners")).

#merke[Ein Leader muss nicht Voter sein. Entfernt er sich selbst, führt er weiter, bis sein Eintrag committed ist, zählt sich aber nicht mit (@kap-mitglieder-selbst).]

== Die erste Konfiguration <kap-mitglieder-start>

Irgendwo muss die erste Konfiguration herkommen. Ein neuer Cluster startet mit `--bootstrap`: Der Host macht aus den `--node`-Angaben eine Konfiguration, in der alle Voter sind, und gibt sie dem Kern als `config::bootstrap`. Der Kern schreibt sie als *Snapshot bei Index 0* in den Speicher, einen Snapshot ohne Zustand, nur mit der Konfiguration. Von da an gilt, was im Speicher steht:

#auszug(node-cpp, "auto ps = storage_->load();", bis: "set_configuration(configuration_at(last_log_index()));")

Die Regel ist streng: Nur ein völlig leerer Speicher wird gebootstrappt, ohne Term, ohne Stimme, ohne Snapshot, ohne Einträge. Ein Server, der schon einmal lief, behält seine Konfiguration, auch wenn sie leer ist, und auch wenn die Kommandozeile etwas anderes sagt. So kann ein zweites `--bootstrap` nie eine gespeicherte Konfiguration überschreiben. `cluster.sh start` gibt es jedes Mal mit; beim zweiten Start ändert es nichts.

#entscheidung(
  [Die erste Konfiguration als Snapshot bei Index 0],
  lage: [Vor dem ersten Eintrag muss jeder Server des neuen Clusters wissen, wer mitzählt, sonst kann niemand gewählt werden. Nach dem Start soll der Speicher gelten, nicht die Kommandozeile.],
  optionen: [(a) Jeder Start liest die Mitglieder wie bisher von der Kommandozeile. (b) Der erste Leader schreibt die Konfiguration als ersten Eintrag, Index 1. (c) Bootstrapping schreibt einen Snapshot bei Index 0, der nur die Konfiguration enthält.],
  wahl: [(c).],
  grund: [(a) widerspricht dem Ziel: Änderungen im Log wären nach einem Neustart vergessen, wenn die Kommandozeile gewinnt. Bei (b) bräuchte schon die erste Wahl eine Konfiguration, die erst der Gewählte schreiben könnte, und alle Indizes verschöben sich um eins, mit ihnen alle Beispiele und Tests. Index 0 bedeutet schon „vor dem ersten Eintrag“, genau das ist eine erste Konfiguration, und der Snapshot ist der Ort, an dem der Kern eine Konfiguration ohne Eintrag ohnehin halten muss.],
  preis: [Die erste Konfiguration steht in keinem Log-Eintrag. Ein Server, der später dazukommt, kennt sie nicht; für Indizes vor dem Eintrag, der ihn aufnimmt, hat er keine Konfiguration (@kap-mitglieder-snapshots).],
)

#entscheidung(
  [Bootstrapping nur ausdrücklich],
  lage: [Ein Server startet mit leerem Verzeichnis. Er kann einen neuen Cluster beginnen oder einem laufenden beitreten, und beides sieht von innen gleich aus.],
  optionen: [(a) Jeder Server bootstrappt, außer er bekommt `--join`. (b) Nur ein Server mit `--bootstrap` bootstrappt; ohne wartet er auf einen Leader.],
  wahl: [(b).],
  grund: [Bei (a) wählt sich ein Server, dem jemand `--join` vergessen hat, zum Leader eines Clusters aus ihm allein. Seine Einträge beginnen bei Index 1 in Term 1, wie die des echten Clusters. Nimmt der echte Cluster ihn später auf, besteht sein Log die Konsistenzprüfung: gleicher Index, gleicher Term, anderer Inhalt. Log Matching wäre verletzt, still. Ein vergessenes `--bootstrap` dagegen hinterlässt nur einen Server, der wartet; er schreibt nichts, und ein neuer Start mit der Option holt es nach.],
  preis: [Ein neuer Cluster braucht eine Option mehr. `cluster.sh start` setzt sie selbst.],
)

Ein Server ohne Konfiguration ist kein Fehler, sondern der normale Anfang eines neuen Mitglieds: Er kennt niemanden, beginnt keine Wahl und nimmt Einträge von jedem Leader an. Der Eintrag, der ihn aufnimmt, macht ihn zum Mitglied.

== Snapshots tragen die Konfiguration <kap-mitglieder-snapshots>

Ein Snapshot ersetzt alle Einträge bis zu seinem Index (@kap-snapshots), auch Konfigurationseinträge. Deshalb merkt er sich die Konfiguration an seinem Index: `snapshot::config`. `compact` holt sie mit `configuration_at(up_to)` (Zeile #zeile(node-cpp, ".config = configuration_at(up_to).first,")), denn ihr Eintrag kann unter denen sein, die wegfallen. Danach stammt die Konfiguration vielleicht aus dem Snapshot, und `configuration_index_` rückt auf dessen Index vor, wie er es nach einem Neustart täte (Zeile #zeile(node-cpp, "configuration_index_ = std::max(configuration_index_, up_to);")).

Mit dem Snapshot reist auch die Konfiguration. InstallSnapshot trägt deshalb als *Nutzlast* erst die kodierte Konfiguration, dann den Zustand (@tab-fmt-snapshot-nutzlast). Die Stücke schneidet der Leader aus beiden Teilen, als wären sie ein Puffer, ohne den Zustand dafür zu kopieren:

#auszug(node-cpp, "// The bytes [from, to) of a followed by b", bis: ("std::vector<std::byte> slice_of_two(", "}"))

Die CRC-32 gilt für die ganze Nutzlast. `wire::crc32` kann an einer früheren Prüfsumme weiterrechnen: `crc32(b, crc32(a))` ist die Prüfsumme von `a` gefolgt von `b`. `set_snapshot` rechnet sie so einmal aus, wenn ein Snapshot entsteht, geladen oder installiert wird:

#auszug(node-cpp, "void node::set_snapshot(snapshot s) {")

Der Follower sammelt die Stücke wie bisher (@kap-snapshots-senden). Nach dem letzten prüft er die CRC und zerlegt die Nutzlast mit `decode_snapshot_payload` in Konfiguration und Zustand. Lässt sich die Konfiguration nicht lesen, behandelt er das wie eine falsche Prüfsumme: alles verwerfen, Versatz 0. Installiert er den Snapshot, gilt dessen Konfiguration, denn sein Log ist danach leer.

Auch die Snapshot-Datei trägt die Konfiguration, zwischen Term und Zustand; ihre Version ist jetzt 2 (@tab-fmt-snapshot). Eine Datei der Version 1 nimmt `load` nicht an: Schritt 10.5 wurde nie freigegeben, und wer einen Cluster von damals hat, startet ihn neu. Index 0 ist jetzt erlaubt, aber nur mit Term 0: Vor dem ersten Eintrag gibt es keinen Term.

Die Konfiguration an einem Index ist auf allen Servern dieselbe, denn bis zu einem committeten Index sind ihre Logs gleich. Eine Ausnahme folgt aus der ersten Konfiguration, die in keinem Eintrag steht. Ein Server, der später beitritt und sein Log ab Index 1 vom Leader bekommt, kennt für die Indizes vor seinem Aufnahme-Eintrag keine Konfiguration. Kompaktiert er dort, trägt sein Snapshot eine leere Konfiguration. Das ist sicher: Eine leere Konfiguration zählt nichts, und wer sie installiert, beginnt keine Wahl, bis die Einträge dahinter ihm die richtige bringen. Verschieden sind dann nur die Bytes zweier Snapshots desselben Index, und die CRC unterscheidet sie. Praktisch kommt es kaum vor: Der Leader hat bis dahin meist selbst kompaktiert und schickt seinen Snapshot, der die richtige Konfiguration trägt.

== Adressen im Host <kap-mitglieder-host>

Der Host nimmt die Adressen der Mitglieder jetzt aus der Konfiguration des Knotens, nicht mehr von der Kommandozeile. Beim Bootstrap schreibt er sie selbst hinein:

#auszug(host-cpp, "raft::config raft_config(const host_config& cfg) {")

Ändert sich die Konfiguration, liest der Host die Raft-Adressen neu. Er vergleicht dazu nach jedem Ereignis die Konfiguration des Knotens mit der, die er zuletzt gesehen hat, und zwar bevor er Nachrichten verschickt: Die Ausgabe kann schon an ein Mitglied gehen, das eben dazugekommen ist.

#auszug(host-cpp, "void host::follow_configuration() {")

Eine Nachricht an einen Server, dessen Adresse der Host nicht kennt, lässt `flush` fallen, mit einer Zeile im Debug-Log. Das kommt vor, wenn ein Server eben entfernt wurde und noch eine Antwort an ihn aussteht. Eine Adresse, die sich nicht lesen lässt, überspringt der Host mit einer Warnung; dieses Mitglied bekommt dann nichts von ihm und kann ihm nichts schicken.

Von Mitgliedern nimmt der Host Datagramme nur an, wenn sie von der Adresse kommen, die die Konfiguration für sie nennt (@kap-netz). Ein Server ohne Konfiguration kennt aber noch kein Mitglied, und ein Follower, der zurückliegt, kennt einen neuen Leader vielleicht noch nicht. Beide müssen trotzdem hören und antworten können; wie der Host das löst, steht in @kap-mitglieder-fremde.

#entscheidung(
  [Adressen in der Konfiguration, als Text],
  lage: [Jeder Server muss wissen, wohin er Datagramme für ein Mitglied schickt. Kommt ein Server im Betrieb dazu, müssen alle anderen seine Adresse erfahren.],
  optionen: [(a) Die Konfiguration enthält nur Ids; die Adressen stehen weiter auf der Kommandozeile jedes Servers. (b) Die Konfiguration enthält die Adressen als Asio-Endpunkte, die der Kern speichert. (c) Sie enthält die Adressen als Text, den nur der Host liest.],
  wahl: [(c).],
  grund: [Mit (a) müsste man zum Aufnehmen eines Servers jeden anderen neu starten. Mit (b) hinge der Kern von Asio ab und wäre nicht mehr sans-I/O (@kap-architektur). Als Text erreicht die Adresse eines neuen Servers alle anderen über das Log, und der Kern bleibt unabhängig davon, was eine Adresse ist.],
  preis: [Der Host muss Adressen aus dem Log lesen und mit einer, die nicht passt, umgehen können.],
)

Beim Start prüft der Host, ob die gespeicherte Konfiguration diesen Server dort erwartet, wo er lauscht:

#auszug(host-cpp, "// The others send to the addresses in the configuration", bis: ("if (const auto* me = stored.find(cfg_.self); me != nullptr) {", "}"))

Die anderen schicken an die Adressen in der Konfiguration und nehmen nur Datagramme an, die von dort kommen (@kap-netz). Ein Server, der mit anderen Ports neu startet, hörte nichts und würde nicht gehört; lieber hält er mit einer Meldung an. Eine Adresse zu ändern heißt, den Server zu entfernen und neu aufzunehmen.

Die Replica nimmt die Client-Adresse für Umleitungen ebenfalls aus der Konfiguration:

#auszug(replica-cpp, "kv::response replica::to_response(")

Kennt ein Server den Leader, aber noch nicht als Mitglied, weil sein Log zurückliegt, nennt die Umleitung keine Adresse, und der Client versucht einen anderen Server (@kap-clients). Der Parameter `client_addresses` des Konstruktors und seine Prüfung sind damit weggefallen.

Auf der Kommandozeile bleibt `--node`, aber seine Bedeutung hat sich verschoben. Der eigene Eintrag sagt, wo der Server lauscht; die übrigen zählen nur mit `--bootstrap`, als Mitglieder des neuen Clusters:

```
hammurabi-server --id 1 --data-dir run/data/1 --bootstrap \
  --node 1=127.0.0.1:7001:8001 --node 2=127.0.0.1:7002:8002 --node 3=127.0.0.1:7003:8003
```

Beim Start schreibt der Host die Mitglieder in sein Log, etwa „members: 1, 2, 3 (configuration of index 0)“, und jede Änderung danach ebenso. Ein Server ohne Konfiguration meldet „no members yet: waiting for a leader to add this node“.

== Eine Änderung vorschlagen <kap-mitglieder-aendern>

Bis hierher kam eine neue Konfiguration nur von außen ins Log, in einem Test. Jetzt kann der Leader sie selbst vorschlagen, mit `propose_configuration`:

#auszug(node-cpp, "std::expected<log_index, change_error> node::propose_configuration(")

Der Ablauf gleicht `propose` (@kap-log): prüfen, anhängen, verteilen. Neu sind die Gründe für ein „nein“. Ein Follower antwortet `not_leader` mit dem Hinweis auf den Leader, wie bei einem Befehl. Die übrigen Gründe nennt `change_refused`:

#auszug(node-h, "// Why a leader refuses a configuration change", bis: "using change_error")

*Ungültig* ist eine Konfiguration, die sich von der aktuellen in mehr als einem Voter unterscheidet, die keinen Voter mehr hat oder die der Decoder ablehnen würde, also mit Ids, die nicht aufsteigen, doppelt oder 0 sind. Diesen Fall prüft der Leader mit dem Decoder selbst: Was der Decoder ablehnt, darf auch nicht ins eigene Log, denn jeder Server muss mit dem Eintrag zählen können, sobald er ihn hat. Dazu muss der Eintrag in ein einziges AppendEntries passen, wie ein Befehl. Den Unterschied in den Votern zählt eine kleine Funktion:

#auszug(node-cpp, "// The voters of a and b differ in at most one id.", bis: ("bool one_voter_apart(", "}"))

Learner dürfen dabei kommen und gehen, denn sie zählen für keine Mehrheit. Die beiden anderen Gründe sind vorübergehend; ein Client kann es später noch einmal versuchen:

#auszug(node-cpp, "std::optional<change_refused> node::change_blocked() const {")

- *Regel 2: eine Änderung auf einmal.* Solange der letzte Konfigurationseintrag nicht committed ist, kommt kein neuer dazu. Schlüge der Leader {1, 2, 3, 4} und gleich darauf {1, 2, 3, 4, 5} vor, zählte ein Server, der noch keinen der beiden Einträge hat, mit {1, 2, 3}, und andere schon mit fünf Votern: zwei Server Unterschied, und zwei Mehrheiten ohne gemeinsamen Server wären wieder möglich (@abb-zwei-mehrheiten). Ist der Eintrag committed, hat ihn eine Mehrheit, und wer ihn nicht hat, gewinnt keine Wahl mehr (@kap-mitglieder-idee).
- *Regel 3: erst ein Eintrag des eigenen Terms.* Ein neuer Leader ändert die Mitglieder erst, wenn ein Eintrag seines Terms committed ist, meist sein No-op wenige Millisekunden nach der Wahl. Warum das nötig ist, zeigt der nächste Abschnitt.

#entscheidung(
  [Ein Server auf einmal statt Joint Consensus],
  lage: [Die Mitglieder sollen sich im Betrieb ändern, ohne dass es je zwei unabhängige Mehrheiten gibt.],
  optionen: [(a) Joint Consensus: eine Zwischenkonfiguration aus alter und neuer, in der jede Entscheidung beide Mehrheiten braucht @ongaro2014[§6]. (b) Änderungen um höchstens einen Voter, nacheinander @ongaro2014diss[§4.1].],
  wahl: [(b).],
  grund: [Mit (b) überschneiden sich alte und neue Mehrheiten von selbst (@tab-ein-server). Jede Änderung ist ein gewöhnlicher Eintrag, gezählt wird immer mit einer einzigen Konfiguration, und der Kern braucht keine doppelte Zählung für Stimmen, Commits und Lesezugriffe. Die Dissertation empfiehlt diesen Weg als den einfacheren; größere Änderungen werden zu einer Folge von Schritten.],
  preis: [Zwei Server auszutauschen braucht vier Änderungen der Voter statt einer. Und der einfache Weg hat eine Falle, die erst nach der Dissertation auffiel: Regel 3 (@kap-mitglieder-2015).],
)

== Der Fehler von 2015 <kap-mitglieder-2015>

Regel 2 allein reicht nicht. 2015, nach seiner Dissertation, beschrieb Diego Ongaro auf der Mailingliste raft-dev einen Ablauf, in dem zwei Leader nacheinander je eine erlaubte Änderung beginnen, in zwei verschiedenen Zweigen des Logs. Jede unterscheidet sich von der gemeinsamen Konfiguration in einem Server, voneinander aber in zweien. Das Beispiel aus PLAN.md, Schritt 11.2: S1 bis S4 sind Voter, S5 ist ein Learner, S1 führt Term 1.

+ S1 macht S5 zum Voter. Der Eintrag erreicht nur S5.
+ S2 gewinnt Term 2 mit den Stimmen von S2, S3 und S4; von da an erreichen seine Nachrichten nur S3. Ohne Regel 3 entfernt er sofort S4. Die neue Konfiguration {S1, S2, S3} braucht 2 von 3, also committen S2 und S3 den Eintrag, zusammen mit dem No-op davor.
+ S1 beginnt eine Wahl in Term 3 und zählt mit seiner eigenen Konfiguration aus fünf Votern. S4 hat keinen Eintrag aus Term 2 gesehen und S5 dasselbe Log wie S1; beide stimmen für ihn. S1, S4 und S5 sind 3 von 5: S1 wird Leader und überschreibt die committeten Einträge.

#figure(
  logbild(
    (
      ([S1], (1, (t: 1, c: [+5]))),
      ([S2], (1, 2, (t: 2, c: [−4]))),
      ([S3], (1, 2, (t: 2, c: [−4]))),
      ([S4], (1,)),
      ([S5], (1, (t: 1, c: [+5]))),
    ),
    breite: 0.9,
    hervor: ((0, 2), (1, 3), (2, 3)),
  ),
  caption: [Die Logs nach Schritt 2, ohne Regel 3. Gegenüber {S1, …, S4} fügt die Konfiguration von S1 einen Voter hinzu, die von S2 nimmt einen weg; untereinander unterscheiden sie sich in zwei Servern. {S2, S3} ist eine Mehrheit von {S1, S2, S3}, {S1, S4, S5} eine von {S1, …, S5}, und beide sind disjunkt.],
) <abb-fehler-2015>

Mit Regel 3 committet S2 erst seinen No-op, auf drei von S1 bis S4. Ist S1 darunter, ersetzt der No-op dessen Konfigurationseintrag, und S1 zählt wieder vier Voter, unter denen S5 nicht ist (Regel 1). Ist S1 nicht darunter, haben S3 und S4 einen Eintrag aus Term 2 und lehnen das ältere Log von S1 ab; S1 bekommt höchstens die Stimmen von S1 und S5, zwei von fünf.

Warum das allgemein hilft: Hat der neue Leader einen Eintrag seines Terms committed, liegt dieser auf einer Mehrheit seiner Konfiguration. Eine Konfiguration aus einem anderen Zweig, die bis dahin noch zählen konnte, hat ein früherer Leader nach denselben Regeln angehängt; sie weicht von der des neuen Leaders in höchstens einem Server ab, so wie die von S1 von {S1, …, S4}. Jede ihrer Mehrheiten enthält also einen Server mit dem neuen Eintrag, und der stimmt nicht für ein älteres Log. Der alte Zweig bringt keinen Leader mehr hervor, und seine Konfiguration zählt nicht mehr. Erst danach ist die nächste Änderung sicher, denn sie weicht nur noch von Konfigurationen ab, die zählen können, und zwar in einem Server.

== Learner befördern <kap-mitglieder-befoerdern>

Ein neuer Server hat ein leeres Log. Nähme ihn der Leader gleich als Voter auf, zählte er sofort mit: In {1, 2, 3, 4} mit leerem 4 braucht ein Commit 3 von 4. Bis 4 aufgeholt hat, reicht dann schon ein langsamer Server unter den alten, um jeden Commit aufzuhalten @ongaro2014diss[§4.2.1]. Deshalb beginnt ein neuer Server als Learner (Regel 4), und der Leader befördert ihn selbst, sobald er aufgeholt hat. Das prüft er jedes Mal, wenn ein `match_index` wächst, am Ende der Antwort-Handler:

#auszug(node-cpp, "void node::maybe_change_members() {")

„Aufgeholt“ heißt: Der `match_index` des Learners hat den Commit-Index erreicht. Er hat dann alles, was committed ist, und zählt vom nächsten Eintrag an wie jeder andere Voter. Die Beförderung ist eine gewöhnliche Änderung um einen Voter, also gelten die Regeln 2 und 3; haben zwei Learner aufgeholt, kommt der zweite erst dran, wenn die Beförderung des ersten committed ist. Der Aufruf von `maybe_change_members` steht in beiden Handlern zuletzt (Zeilen #zeile(node-cpp, "maybe_change_members(); // last: it may end our leadership") und #zeile(node-cpp, "maybe_change_members(); // last: it may end our leadership", nach: "if (m.done) {")): Die Funktion kann die Amtszeit beenden, und danach darf der Handler den Leader-Zustand nicht mehr anfassen.

#entscheidung(
  [Neue Server beginnen als Learner],
  lage: [Ein neuer Server muss erst das Log bekommen, bevor er sinnvoll mitzählen kann. Das kann bei einem großen Log dauern.],
  optionen: [(a) Er wird sofort Voter. (b) Er beginnt als Learner, und der Leader befördert ihn, sobald er aufgeholt hat. (c) Er beginnt als Learner, und ein Mensch befördert ihn mit einem eigenen Befehl.],
  wahl: [(b).],
  grund: [(a) öffnet eine Lücke in der Verfügbarkeit, solange der neue Server aufholt. (c) braucht einen weiteren Befehl und jemanden, der den richtigen Moment abpasst. Der Leader kennt den `match_index` jedes Servers ohnehin, und der Commit-Index ist ein klares Maß für „aufgeholt“.],
  preis: [Ein Learner, der nie aufholt, bleibt Learner, bis man ihn entfernt. Die Dissertation prüft genauer, ob ein Server in Runden schnell genug aufholt @ongaro2014diss[§4.2.1]; hammurabi begnügt sich mit dem Commit-Index.],
)

== Ein Leader entfernt sich selbst <kap-mitglieder-selbst>

Ein Leader darf sich selbst aus der Konfiguration nehmen. Von dem Moment an, in dem er den Eintrag anhängt, gilt für ihn die neue Konfiguration (Regel 1), in der er nicht mehr zählt. Er führt trotzdem weiter, bis der Eintrag committed ist (Regel 5): Jemand muss ihn verteilen und die Bestätigungen zählen, und die Mehrheit dafür kommt allein aus den Votern der neuen Konfiguration. Ist der Eintrag committed, tritt er zurück; das ist der erste Teil von `maybe_change_members`. Weil er weiß, dass seine Entfernung committed ist, beginnt er danach nie wieder eine Wahl (@kap-mitglieder-zaehlen), und die übrigen Voter wählen nach einer Election Timeout einen neuen Leader. Was geschieht, wenn er vor dem Commit ausfällt, zeigt der nächste Abschnitt.

Damit endet eine Amtszeit in hammurabi auf einem zweiten Weg: nicht nur bei einem höheren Term, sondern auch, wenn die committete Konfiguration den Leader nicht mehr zählt (@tab-wechsel). Beide Wege führen über `become_follower`, also scheitern auch hier die wartenden Lesezugriffe, und ihre Clients fragen den nächsten Leader.

== Wenn er vorher ausfällt <kap-mitglieder-regel8>

Regel 5 setzt voraus, dass der Leader bis zum Commit durchhält. Verliert er sein Amt vorher, etwa durch einen Neustart, kann der Cluster für immer stehen bleiben. Die Dissertation zeigt das mit zwei Servern @ongaro2014diss[§4.2.2, Abb. 4.6]: S1 führt {S1, S2} und hängt {S2} an, nimmt sich also selbst heraus. Bevor der Eintrag S1 verlässt, startet S1 neu (@abb-regel8-logs).

#figure(
  logbild(
    (
      ([S1], (1, (t: 1, c: [−1]))),
      ([S2], (1,)),
    ),
    breite: 0.9,
    hervor: ((0, 2),),
  ),
  caption: [Die Logs, als S1 neu startet. Eintrag 2 nimmt S1 heraus, und nur S1 hat ihn. S1 zählt deshalb mit {S2}, S2 noch mit {S1, S2}.],
) <abb-regel8-logs>

Jeder zählt mit der Konfiguration in seinem eigenen Log (Regel 1). S2 kennt Eintrag 2 nicht und zählt mit {S1, S2}: Er braucht zwei Stimmen, also auch die von S1. Die verweigert S1, denn dem Log von S2 fehlt Eintrag 2, und für ein älteres Log stimmt niemand (@kap-sicherheit). S1 zählt mit {S2}, in der er kein Voter mehr ist. Dürften nur Voter um Stimmen werben, wartete S1 für immer, und S2 verlöre jede Wahl. Keiner würde je Leader, obwohl beide laufen und sich erreichen. Gewählt werden kann nur S1, und nur S1 hat den Eintrag, der die Lage auflöst.

Regel 8 erlaubt es ihm: Ein früherer Voter wirbt um Stimmen, bis die Konfiguration committed ist, die ihm seine Stimme genommen hat. `tick` fragt dafür `may_campaign` statt `is_voter`:

#auszug(node-cpp, "// Rule 8: until the configuration that took our vote away is committed", bis: ("bool node::may_campaign() const {", "}"))

- *Gezählt wird nach der neuesten Konfiguration.* S1 fragt die Voter von {S2}, also nur S2, und zählt nur deren Stimmen; seine eigene zählt nicht. Eine Mehrheit von {S2} ist S2 allein. Gewinnt S1, verteilt er Eintrag 2 und seinen No-op, und sobald S2 beide hat, sind sie committed. Dann tritt S1 zurück (Regel 5), und S2 gewinnt die nächste Wahl allein (@abb-regel8-ablauf).
- *Die Sicherheit bleibt.* An der Rechnung aus @kap-mitglieder-idee ändert sich nichts. Jede Mehrheit von {S2} und jede von {S1, S2} haben einen Server gemeinsam, S2, und der stimmt in einem Term nur einmal. Für die Sicherheit zählt nicht, wer kandidiert, sondern wer die Stimmen gibt und nach welcher Konfiguration sie gezählt werden.
- *Nur bis zum Commit.* Weiß S1, dass die Konfiguration committed ist, braucht ihn niemand mehr: Eine Mehrheit der neuen Voter hat den Eintrag und kann unter sich wählen. Von da an wartet er wie jeder Server außerhalb seiner Konfiguration.
- *Nur frühere Voter.* `configuration_at(configuration_index_ - 1)` liefert die Konfiguration vor der neuesten. Wer dort Learner war, dessen Stimme hat nie gezählt, also hängt auch keine Mehrheit von ihm ab.

#figure(
  sequenz(
    (([S1], farbe.leader), ([S2], farbe.follower)),
    (
      (bei: 0, text: [Leader in Term 1: hängt {S2} an, als Index 2], farbe: farbe.leader),
      (bei: 0, text: [Neustart, bevor Eintrag 2 ihn verlässt], farbe: farbe.fehler),
      (bei: 1, text: [Timeout: Term 2, zählt mit {S1, S2}], farbe: farbe.candidate),
      (von: 1, nach: 0, text: [RequestVote(term 2, letzter Eintrag 1)], farbe: farbe.candidate),
      (von: 0, nach: 1, text: [nein: dein Log ist älter]),
      (bei: 0, text: [Timeout: Term 3, zählt mit {S2} (Regel 8)], farbe: farbe.candidate),
      (von: 0, nach: 1, text: [RequestVote(term 3, letzter Eintrag 2)], farbe: farbe.candidate),
      (von: 1, nach: 0, text: [ja]),
      (bei: 0, text: [Leader mit der Stimme von S2, dem einzigen Voter], farbe: farbe.leader),
      (von: 0, nach: 1, text: [AppendEntries: No-op 3 hinter Eintrag 2], farbe: farbe.leader),
      (von: 1, nach: 0, text: [nein, mein Log endet bei 1]),
      (von: 0, nach: 1, text: [AppendEntries: Einträge 2 und 3], farbe: farbe.leader),
      (von: 1, nach: 0, text: [ok, bis 3]),
      (bei: 0, text: [3 committed, also auch 2: Rücktritt (Regel 5)], farbe: farbe.follower),
      (bei: 1, text: [Timeout: Term 4, zählt mit {S2}: Leader], farbe: farbe.leader),
    ),
    breite: 5.2,
  ),
  caption: [Regel 8 löst die Lage aus @abb-regel8-logs auf. Ohne sie wiederholten sich die drei Zeilen unter dem Neustart für immer: S2 wirbt, S1 lehnt ab, und S1 selbst wirbt nie. Die Ablehnung danach ist die gewöhnliche Konsistenzprüfung (@kap-log): Ein neuer Leader beginnt jeden Follower hinter seinem Log, und S2 fehlt Eintrag 2.],
) <abb-regel8-ablauf>

Gefunden hat den Fehler der Chaos-Test aus @kap-tests-chaos-mitglieder, in einem von 1000 Läufen; seit er den Cluster bis auf einen Server schrumpfen lässt, bleiben ohne Regel 8 127 von 1000 stehen (@tab-mutationen). Am Ende stand der Cluster still: Der alte Leader hatte seine Entfernung angehängt und sein Amt verloren, bevor der Eintrag committed war, und der einzige Voter der neuen Konfiguration kannte den Eintrag nicht. Die erste Fassung von Phase 11 ließ nur Voter werben. Die Dissertation nennt die Regel am Ende von §4.2.2, als eine von zwei Folgen der Selbstentfernung, die „überraschen mögen“: Ein Server, der nicht in seiner eigenen neuesten Konfiguration steht, soll trotzdem Wahlen beginnen, denn bis zum Commit wird er vielleicht noch gebraucht; seine eigene Stimme zählt er dabei nicht. Die Lücke betraf nur die Lebendigkeit; die Sicherheit war nie in Gefahr, und kein Invariantenprüfer schlug an. Sichtbar wurde sie, weil der Test am Ende verlangt, dass Clients und Admin fertig werden.

#entscheidung(
  [Ein früherer Voter wirbt bis zum Commit],
  lage: [Ein Server ist in seiner neuesten Konfiguration kein Voter mehr, aber die ist noch nicht committed. Die anderen zählen vielleicht noch mit der alten und brauchen seine Stimme.],
  optionen: [(a) Nur Voter werben um Stimmen, wie in der ersten Fassung. (b) Jeder Server, der nicht in seiner neuesten Konfiguration steht, wirbt bis zum Commit, wie es die Dissertation wörtlich sagt. (c) Nur wer in der Konfiguration davor Voter war, wirbt bis zum Commit.],
  wahl: [(c).],
  grund: [(a) kann den Cluster für immer anhalten (@abb-regel8-ablauf). (b) ließe auch einen entfernten Learner werben, dessen Stimme nie gezählt hat; ihn braucht keine Mehrheit, er störte nur. (c) trifft genau die Server, die gebraucht werden können, und steht an einer Stelle, in `may_campaign`.],
  preis: [Ein früherer Voter, der nie erfährt, dass seine Entfernung committed ist, wirbt weiter, in immer höheren Terms, bis man ihn anhält. Regel 6 hält ihn von einem Cluster mit Leader fern (@kap-mitglieder-regel6). Ist sein Log so aktuell wie das einer Mehrheit, kann er sogar noch einmal gewinnen; dann committet er seinen No-op, erfährt so vom Commit seiner Entfernung und tritt zurück.],
)

== Entfernte Server stören nicht <kap-mitglieder-regel6>

Entfernt der Leader einen Follower, schickt er ihm ab sofort nichts mehr, denn der Follower steht nicht mehr in der Konfiguration. Der entfernte Server erfährt deshalb nie von seiner Entfernung. Für ihn bleibt alles beim Alten, bis seine Election Timeout abläuft; dann wirbt er um Stimmen, in einem höheren Term, und danach immer wieder. Ebenso wirbt ein früherer Voter nach Regel 8, der den Commit seiner Entfernung nicht mehr mitbekommt. Ohne Gegenmaßnahme übernähme jeder Server diesen Term, der Leader träte zurück, und der Cluster wählte neu, immer wieder, bis jemand den entfernten Server anhält. Regel 6 @ongaro2014diss[§4.2.3] steht deshalb ganz am Anfang von `receive`:

#auszug(node-cpp, "void node::receive(const envelope& env) {", zeilen: 4)

#auszug(node-cpp, "bool node::hears_from_leader() const {")

Ein Leader ignoriert RequestVote immer, ein Follower nur, solange er in der minimalen Election Timeout von einem Leader gehört hat. Ignorieren heißt: kein neuer Term, keine Stimme, keine Antwort. Das ist sicher, denn eine ignorierte Nachricht gleicht einer verlorenen. Fällt der Leader wirklich aus, hat jeder Follower spätestens nach der minimalen Election Timeout nichts mehr gehört, und die Wahl verläuft wie immer.

#entscheidung(
  [RequestVote ignorieren, solange ein Leader lebt],
  lage: [Ein entfernter Server bekommt nichts mehr, läuft aber vielleicht weiter und beginnt eine Wahl nach der anderen.],
  optionen: [(a) Nichts tun; der Betreiber hält entfernte Server an. (b) PreVote: Jeder Server fragt erst unverbindlich, ob er gewinnen könnte @ongaro2014diss[§9.6]. (c) Regel 6: RequestVote ignorieren, solange ein Leader lebt @ongaro2014diss[§4.2.3].],
  wahl: [(c).],
  grund: [Mit (a) legt ein vergessener Prozess den Cluster lahm, Wahl um Wahl. (b) bräuchte eine neue Nachrichtenart und einen weiteren Zustand im Kern. (c) ist eine Bedingung an einer Stelle und reicht, solange die Heartbeats des Leaders ankommen: Der Leader schickt dem entfernten Server nichts, also kann ihn auch keine Antwort mit höherem Term erreichen.],
  preis: [Einen Server, der noch Mitglied ist und zurückkehrt, hält Regel 6 nicht auf. Der Leader schickt ihm Heartbeats, und dessen Antwort trägt den höheren Term (@abb-stoerer); das könnte erst PreVote verhindern. Dasselbe geschieht, wenn ein Follower die Heartbeats eine minimale Election Timeout lang verpasst: Er nimmt den Term des entfernten Servers an und trägt ihn mit seiner nächsten Antwort zum Leader. Und eine Wahl kann sich verzögern, wenn die Anfrage eines Candidates einen Follower kurz vor dem Ende seiner Wartezeit erreicht.],
)

== Server aufnehmen und entfernen <kap-mitglieder-admin>

Bis hierher konnte nur ein Test eine Änderung anstoßen. Jetzt kann es ein Betreiber, mit drei *Admin-Anfragen* im Client-Protokoll: `add_member` nimmt einen Server als Learner auf, `remove_member` entfernt einen, und `get_members` liest die Liste. An der Kommandozeile sieht das so aus, mit einem vierten Server, der ohne `--bootstrap` startet und wartet, bis ein Leader ihn aufnimmt (@kap-mitglieder-start):

```
$ scripts/cluster.sh start 3
$ hammurabi-server --id 4 --data-dir run/data/4 --node 4=127.0.0.1:7004:8004 &
$ hammurabi-cli add-node 4=127.0.0.1:7004:8004
ok
$ hammurabi-cli members
1 127.0.0.1:7001 127.0.0.1:8001 voter
2 127.0.0.1:7002 127.0.0.1:8002 voter
3 127.0.0.1:7003 127.0.0.1:8003 voter
4 127.0.0.1:7004 127.0.0.1:8004 voter
$ hammurabi-cli remove-node 1
ok
```

Direkt nach `add-node` kann `members` den neuen Server noch als `learner` zeigen; Voter wird er, sobald er aufgeholt hat. Wer danach einen anderen Server entfernen will, wartet, bis `members` den neuen als `voter` zeigt. Solange er Learner ist, zählt er nicht, und wer Voter entfernt, während die neuen noch Learner sind, landet womöglich bei einem einzigen Voter, dessen Entfernung der Leader dann ablehnt (@kap-tests-chaos-mitglieder). `scripts/cluster.sh add 4` erledigt die ersten beiden Schritte in einem, `scripts/cluster.sh remove 1` entfernt den Server und hält ihn an (@kap-mitglieder-werkzeuge). Was zwischen `add-node` und „ok“ geschieht, zeigt @abb-admin-weg.

#figure(
  sequenz(
    (([`hammurabi-cli`], farbe.client), ([S1, Leader], farbe.leader), ([S4, neu], farbe.netz), ([S2 und S3], farbe.follower)),
    (
      (von: 0, nach: 1, text: [`add_member` 4], farbe: farbe.client),
      (bei: 1, text: [{1, 2, 3, 4 (Learner)} anhängen], farbe: farbe.leader),
      (von: 1, nach: 3, text: [AppendEntries mit der Konfiguration], farbe: farbe.leader),
      (von: 1, nach: 2, text: [AppendEntries], farbe: farbe.leader),
      (von: 3, nach: 1, text: [Erfolg], farbe: farbe.follower),
      (von: 1, nach: 0, text: [committed: ok], farbe: farbe.leader),
      (bei: 1, bis: 2, text: [S4 holt auf: erst der Snapshot in Stücken, dann die Einträge], farbe: farbe.netz),
      (bei: 1, text: [S4 hat den Commit-Index: {1, 2, 3, 4} anhängen], farbe: farbe.leader),
    ),
    breite: 3.3,
  ),
  caption: [Ein Server kommt dazu. S1 antwortet, sobald der Eintrag mit dem Learner auf zwei der drei Voter liegt; S4 zählt dafür nicht mit. Voter wird S4 später von selbst, in einer zweiten Änderung, sobald er aufgeholt hat (@kap-mitglieder-befoerdern).],
) <abb-admin-weg>

=== Das Protokoll, Version 2 <kap-mitglieder-protokoll>

Eine Anfrage ist jetzt entweder eine Anfrage an den Key-Value-Speicher oder eine Admin-Anfrage:

#auszug(protocol-h, "// Admin requests change or list the members", bis: "using client_request")

Auf der Leitung unterscheidet sie ein Byte hinter der Version: 1 für Key-Value, 2 für Admin (@tab-fmt-client). Ids sind hier einfache `uint32_t`, denn `hammurabi_kv` hängt nicht von `hammurabi_raft` ab. Die Antwort auf `get_members` ist eine neue Art, `members`: die Konfiguration des Leaders und ob ihr Eintrag schon committed ist. Dazu kommen zwei Gründe für eine Ablehnung: `change_in_progress`, wenn gerade eine andere Änderung läuft, und `invalid_change`, wenn die Änderung nie erlaubt ist. Das Format hat deshalb die Version 2. Ein Client der Version 1 bekommt Antworten, die er nicht lesen kann, und meldet `protocol_error` (@tab-client-fehler).

Admin-Anfragen laufen ohne Session. Jede nennt den Zustand, den sie will: „4 ist Mitglied, mit diesen Adressen“ oder „1 ist kein Mitglied“. Eine Wiederholung findet diesen Zustand schon vor und ändert nichts.

#entscheidung(
  [Admin-Anfragen ohne Session],
  lage: [Der Client wiederholt eine Anfrage, wenn keine Antwort kommt (@kap-netz). Vielleicht hat der erste Versuch schon gewirkt.],
  optionen: [(a) Admin-Anfragen laufen in Sessions, wie Schreibzugriffe (@kap-clients). (b) Sie sind so gebaut, dass eine Wiederholung nichts ändert, und brauchen keine Session.],
  wahl: [(b).],
  grund: [Ist ein Mitglied mit denselben Adressen schon da, oder ein entferntes schon weg, antwortet der Leader „ok“, ohne einen Eintrag anzuhängen. Eine Session kostete bei jedem Aufruf von `hammurabi-cli` einen Eintrag für die Anmeldung und einen der 10~000 Plätze für Sessions, und das für eine Handvoll Änderungen.],
  preis: [Eine späte Wiederholung kann die Änderung eines anderen zurücknehmen: A entfernt 4, die Antwort geht verloren, B nimmt 4 wieder auf, und die Wiederholung von A entfernt 4 noch einmal. Dafür müssten zwei Betreiber innerhalb derselben Frist von 5 s gegeneinander arbeiten.],
)

=== In der Replica <kap-mitglieder-replica>

#auszug(replica-cpp, "void replica::submit(request_id id, const kv::admin_request& req) {")

Nur der Leader antwortet. Ein Follower rechnet vielleicht mit einer Konfiguration, die nicht mehr die neueste ist, oder mit einer neueren, deren Eintrag wieder abgeschnitten wird; er leitet weiter wie bei einem Befehl. `get_members` geht den Weg eines Lesezugriffs (@kap-clients-readindex): Die Liste kommt erst, wenn eine Heartbeat-Runde bestätigt hat, dass der Server noch Leader ist. Sonst nennte ein abgesetzter Leader, der davon nichts weiß, eine Liste, die ein neuer Leader längst geändert hat. Damit ReadIndex mehr als ein `get` beantworten kann, merkt sich die Replica zu jedem wartenden Lesezugriff, was er beantwortet (`read_answer`), und `read_then_answer` fasst Anfrage und Merken zusammen.

Für eine Änderung rechnet die Replica aus, welche Konfiguration die Anfrage verlangt:

#auszug(replica-cpp, "// The configuration an admin request asks for", bis: ("std::optional<raft::configuration> requested(raft::configuration config, const kv::remove_member& req) {", "}"))

Ein neuer Server kommt als Learner an die Stelle, die die Ids aufsteigend hält, wie der Decoder es verlangt (@kap-mitglieder-kern). Steht die Id schon mit denselben Adressen da, bleibt alles, wie es ist, ob der Server noch Learner oder schon Voter ist. Steht sie mit anderen Adressen da, ist es ein anderer Server unter derselben Id, und keine Konfiguration erfüllt die Anfrage: `invalid_change`. Eine Adresse ändert man, indem man den Server entfernt und neu aufnimmt (@kap-mitglieder-host).

#auszug(replica-cpp, "void replica::change_members(request_id id, const std::optional<raft::configuration>& next) {")

- *Nichts zu ändern (Zeilen #zeilen(replica-cpp, "if (*next == node_.current_configuration()) {")).* Das ist meist eine Wiederholung. „ok“ darf die Replica aber erst sagen, wenn die Konfiguration sicher ist. Ist ihr Eintrag noch nicht committed, kann ein neuer Leader ihn abschneiden; die Antwort ist dann `change_in_progress`, und der Client fragt wieder. Ist er committed, geht die Antwort über ReadIndex, aus demselben Grund wie bei `get_members`.
- *Vorschlagen (Zeilen #zeilen(replica-cpp, "const auto index = node_.propose_configuration(*next);", bis: "assert(inserted);")).* Sonst schlägt die Replica die Konfiguration mit `propose_configuration` vor und merkt sich den Index wie bei einem Befehl. Ist der Eintrag committed, antwortet sie „ok“, ein leeres `kv::result` (Zeile #zeile(replica-cpp, "result = kv::result{}; // the node counts")). Alles andere in `take_output` gilt unverändert (@tab-replica-antworten): Überschreibt ein neuer Leader den Eintrag oder tritt dieser Leader vor dem Commit zurück, bekommt der Client `not_leader` und fragt den nächsten.
- *Abgelehnt.* Die Gründe des Kerns werden zu zwei Antworten:

#auszug(replica-cpp, "kv::response replica::to_response(const raft::change_error& error) const {")

`change_pending` und `term_not_committed` vergehen von selbst, meist in Millisekunden: Die vorige Änderung wird committed, etwa die Beförderung eines Learners, oder der No-op eines neuen Leaders. Für den Client heißt beides dasselbe, „gleich noch einmal“. `invalid` dagegen bleibt: Die Änderung ließe keinen Voter übrig, oder die Konfiguration passte nicht mehr in einen Eintrag.

Auch ein Leader, der sich selbst entfernt, antwortet noch. Sein Eintrag wird committed, die Schleife in `take_output` beantwortet den Client, und erst danach stellt die Prüfung der Rolle fest, dass der Knoten zurückgetreten ist (@kap-mitglieder-selbst).

#figure(
  table(
    columns: (2.3fr, 1.5fr, 2.4fr),
    table.header[Fall][Antwort][Warum],
    [Der Server ist nicht Leader.], [`not_leader` mit Hinweis], [nur der Leader kennt die neueste Konfiguration sicher],
    [Die Änderung ist vorgeschlagen, ihr Eintrag committed.], [ok], [die neue Konfiguration gilt auf einer Mehrheit],
    [Nichts zu ändern, die Konfiguration ist committed.], [ok, nach ReadIndex], [das Ziel ist erreicht, und dieser Server ist noch Leader],
    [Nichts zu ändern, aber nicht committed; die vorige Änderung ist offen; noch kein Eintrag des eigenen Terms ist committed.], [`change_in_progress`], [vergeht von selbst; der Client fragt wieder],
    [Kein Voter bliebe übrig; die Id gehört einem Mitglied mit anderen Adressen; der Eintrag wäre zu groß.], [`invalid_change`], [bleibt so],
    [Eine Adresse steht nicht in der Schreibweise des Hosts.], [`invalid_change`, vom Host], [@kap-mitglieder-fremde],
    [`get_members`], [die Liste, nach ReadIndex], [wie ein `get`],
  ),
  caption: [Die Antworten auf Admin-Anfragen. Wie bei Befehlen bekommt ein Client `not_leader`, wenn der Leader vor dem Commit zurücktritt oder ein neuer Leader den Eintrag überschreibt (@tab-replica-antworten).],
) <tab-admin-antworten>

#entscheidung(
  [„ok“, sobald der Eintrag committed ist],
  lage: [Ein Client will wissen, wann seine Änderung gilt. `add_member` nimmt aber erst einen Learner auf; Voter wird der Server später, von selbst.],
  optionen: [(a) Antworten, sobald der Eintrag angehängt ist. (b) Antworten, wenn er committed ist. (c) Bei `add_member` warten, bis der Server Voter ist.],
  wahl: [(b).],
  grund: [Mit (a) könnte ein neuer Leader den Eintrag noch abschneiden, und „ok“ wäre falsch gewesen. Mit (c) hinge die Antwort davon ab, wie schnell der neue Server aufholt; mit einem großen Snapshot dauert das länger als die Frist des Clients, und die Replica müsste sich Anfragen über eine zweite Änderung hinweg merken. Mit (b) behandelt die Replica eine Änderung wie einen Befehl: committed heißt sicher.],
  preis: [Nach „ok“ ist ein neuer Server erst Learner. Wer wissen will, wann er mitzählt, fragt mit `members` nach, wie der Smoke-Test es tut, und wer als Nächstes einen Server entfernen will, muss darauf warten (@kap-mitglieder-admin).],
)

=== Im Host: Fremde und Adressen <kap-mitglieder-fremde>

Ein neuer Server kennt niemanden, bis ihn ein Eintrag aufnimmt; seine Konfiguration ist leer. Nähme sein Host wie bisher nur Datagramme von Mitgliedern an, hörte er den Leader nie und holte nie auf. Ebenso ginge es einem Follower, der zurückliegt und den neuen Leader noch nicht als Mitglied kennt, etwa einen Server, der erst später dazukam. Regel 7 sagt, dass der Kern solche Nachrichten annimmt; jetzt lässt der Host sie auch durch:

#auszug(host-cpp, "bool host::accept_from(raft::node_id id, const asio::ip::udp::endpoint& sender) {", bis: ("const asio::ip::udp::endpoint* host::endpoint_of(raft::node_id id) const {", "}"))

Ein Mitglied muss weiter von seiner Adresse aus der Konfiguration senden. Ein *Fremder*, ein Server außerhalb der Konfiguration, darf von überall senden. Der Host merkt sich in `strangers_`, woher, und schickt die Antworten dorthin: `flush` fragt `endpoint_of`, das erst unter den Mitgliedern sucht und dann unter den Fremden. Die Tabelle hält höchstens 64 Fremde; ist sie voll, beginnt der Host von vorn. So wächst sie nicht mit erfundenen Ids, und ein echter Fremder sendet mit dem nächsten Heartbeat wieder. Wird ein Fremder Mitglied, streicht ihn `follow_configuration`, und von da an gilt seine Adresse aus der Konfiguration. Die Id 0 und die eigene nimmt der Host von niemandem an.

#entscheidung(
  [Der Host hört auch Fremde],
  lage: [Ein Server ohne Konfiguration, oder mit einer veralteten, muss einem Leader antworten können, den er nicht als Mitglied kennt. Bisher verwarf der Host solche Datagramme.],
  optionen: [(a) Ein neuer Server bekommt beim Start die Mitglieder auf der Kommandozeile, nur um sie zu hören. (b) Der Host nimmt Datagramme von Servern außerhalb der Konfiguration an und antwortet an ihre Absenderadresse.],
  wahl: [(b).],
  grund: [(a) hülfe nur dem neuen Server, nicht dem Follower, der einen neuen Leader noch nicht kennt, und die Liste auf der Kommandozeile wäre nach der nächsten Änderung veraltet. Mit (b) gilt im Host dasselbe wie im Kern: Nachrichten zählen unabhängig von der Konfiguration (Regel 7). Die Adresse braucht der Host nur für die Antwort, und die steht im Datagramm.],
  preis: [Die Prüfung der Absenderadresse schützt nur noch vor falsch eingerichteten Mitgliedern. Ein Server eines anderen Clusters, dessen Id hier kein Mitglied ist, wird als Fremder gehört, und der Kern verarbeitet seine Nachrichten wie die eines Leaders, den er noch nicht kennt. Dagegen hülfe eine Cluster-Id in jedem Umschlag (@kap-grenzen).],
)

Die Adressen eines neuen Mitglieds kann die Replica nicht prüfen; sie liest sie so wenig wie der Kern. Also prüft der Host sie, bevor die Anfrage die Replica erreicht (Zeile #zeile(host-cpp, "} else if (!addresses_valid(*request)) {")):

#auszug(host-cpp, "// An address the way the host writes it", bis: ("bool addresses_valid(const kv::client_request& req) {", "}"))

Eine Adresse muss sich lesen lassen und genau so dastehen, wie der Host sie selbst schreibt: `127.0.0.1:7004`, nicht `localhost:7004`, denn Namen löst der Host nicht auf, und auch nicht `127.0.0.1:07004`, obwohl er daraus denselben Endpunkt läse. Eine Adresse, die kein Host lesen kann, ergäbe ein Mitglied, das niemand erreicht; es holte nie auf und bliebe für immer Learner. Und gleiche Server müssen gleichen Text ergeben. `requested` vergleicht Adressen als Text, wenn es prüft, ob ein Mitglied schon da ist, und beim Neustart vergleicht der Host seine `--node`-Angabe, in seiner eigenen Schreibweise, mit dem Eintrag in der Konfiguration (@kap-mitglieder-host). `hammurabi-cli add-node` bringt die Adressen deshalb selbst in diese Form.

=== Client, Kommandozeile und Skripte <kap-mitglieder-werkzeuge>

`net::client` hat drei neue Methoden, `add_member`, `remove_member` und `members`. Alle drei laufen über `administer`:

#auszug(client-cpp, "asio::awaitable<std::expected<kv::response, client_error>> client::administer(kv::admin_request request) {")

Den Leader sucht `send` wie für jede Anfrage (@abb-client-ablauf). Neu ist die Schleife darum: Auf `change_in_progress` wartet der Client 50 ms und fragt wieder, bis die Frist abläuft. Das ist der häufigste Fall gleich nach `add-node`, denn der Leader befördert den neuen Learner, und bis das committed ist, muss jede weitere Änderung warten. Läuft die Frist ab, unterscheidet der Client wie bei Schreibzugriffen (@tab-client-fehler): Ging eine Änderung ganz hinaus, ohne dass eine Antwort kam, hat sie vielleicht gewirkt, also `outcome_unknown`. Sonst meldet er `change_in_progress`, wenn die letzte Antwort so lautete, und `unavailable`, wenn niemand antwortete. Dafür führt `send` ein neues Feld, `unanswered`: Ein Server könnte die ganze Anfrage bekommen haben, ohne zu antworten. Für `members` gibt es kein `outcome_unknown`, denn es ändert nichts.

`hammurabi-cli` hat drei neue Befehle:

- `add-node ID=HOST:RAFT_PORT:CLIENT_PORT`, in derselben Form wie `--node` beim Server;
- `remove-node ID`;
- `members`: ein Mitglied pro Zeile, `ID RAFT CLIENT voter` oder `learner`, leicht zu lesen auch für Skripte. Solange der Eintrag der Konfiguration nicht committed ist, steht auf stderr zusätzlich „note: the last change is not committed yet“.

Die Exit-Codes sind dieselben wie bei den anderen Befehlen (@tab-exit): 0 für „ok“ und für die Liste, 2, wenn die Änderung nicht ausgeführt wurde oder niemand weiß, ob, auch bei `invalid_change` und `change_in_progress`. Eine Angabe, die sich nicht lesen lässt, lehnt schon CLI11 ab, mit einem Code ab 100.

`scripts/cluster.sh` führt die Mitglieder jetzt als Liste in `run/nodes` statt als feste Anzahl. `add ID` trägt den Server in die Liste ein, startet ihn ohne `--bootstrap` und schickt `add-node` an die bisherigen Server, denn der neue kann noch nicht antworten. Beides darf man wiederholen: Ein laufender Server wird nicht noch einmal gestartet, und ein Mitglied zweimal aufzunehmen ändert nichts. `remove ID` schickt `remove-node`, hält den Server an und streicht ihn aus der Liste; sein Verzeichnis bleibt. `start` ohne Zahl startet die Server der Liste wieder (@tab-cluster).

== Tests <kap-mitglieder-tests>

Die Tests mit dem Tag `[membership]` prüfen das Fundament in `tests/unit/raft_membership_tests.cpp`, im Codec, in der Replica und mit echten Dateien:

- Bootstrapping schreibt den Snapshot bei Index 0 einmal. Ein Neustart mit einer anderen oder ohne Bootstrap-Konfiguration behält die gespeicherte, und ein Speicher mit Term oder Einträgen wird nie gebootstrappt.
- Ein Server ohne Bootstrap hat keine Mitglieder, beginnt keine Wahl und schreibt nichts, bis ein Leader ihm das Log bringt.
- Ein Konfigurationseintrag gilt, sobald er angehängt ist. Das Kürzen nimmt ihn zurück, Eintrag für Eintrag, und ein Neustart findet dieselbe Konfiguration.
- Ein Learner bekommt Einträge, zählt aber weder für Stimmen noch für Commits noch für Lesezugriffe. Eine Stimme von außerhalb der Konfiguration zählt nicht. Learner und Server, die nie Mitglied waren, beginnen nie eine Wahl.
- Ein Snapshot trägt die Konfiguration an seinem Index, auch nach einem Neustart. Ein Follower übernimmt sie mit dem Snapshot des Leaders; eine Nutzlast, deren Konfiguration sich nicht lesen lässt, lehnt er ab wie eine beschädigte.
- Der Codec: Konfigurationen hin und zurück, auch leere und mit Learnern; Ids, die nicht aufsteigen, doppelt oder 0 sind; zu große Anzahlen; Konfigurationseinträge mit ungültigen Daten; die Nutzlast eines Snapshots.
- Die Snapshot-Datei hält die Konfiguration, auch die bei Index 0. Eine wohlgeformte Datei mit Version 1, mit einem Term für Index 0 oder mit einer unlesbaren Konfiguration hält `load` an.
- Jeder Grund, aus dem ein Leader eine Änderung ablehnt; eine gültige Änderung hängt genau einen Eintrag an, der sofort gilt.
- Ein Learner wird befördert, sobald er den Commit-Index erreicht hat, und nicht vorher; ein zweiter wartet, bis die erste Beförderung committed ist.
- Ein Leader, der sich entfernt, führt bis zum Commit weiter, ohne sich mitzuzählen, tritt dann zurück und beginnt nie wieder eine Wahl.
- Regel 8: Ein früherer Voter, dessen Entfernung noch nicht committed ist, wirbt bei den Votern seiner neuesten Konfiguration; ein früherer Learner wirbt nie, und nach dem Commit wirbt keiner mehr. Das Beispiel aus @abb-regel8-logs mit zwei Knoten: Ohne Regel 8 bleibt S2 für immer Candidate; mit ihr gewinnt S1, committet seine Entfernung, tritt zurück, und S2 führt allein.
- Leader und Follower ignorieren RequestVote, solange sie vom Leader hören; danach stimmt der Follower. Ein entfernter Server wirbt in immer höheren Terms, aber der Leader bleibt im Amt.
- Das Beispiel aus @kap-mitglieder-2015 mit fünf Knoten, Nachricht für Nachricht zugestellt: Vor seinem No-op darf der neue Leader nichts ändern. Danach bekommt S1 in zwei Wahlen je nur die Stimme von S5, oder der No-op ersetzt seinen Konfigurationseintrag.
- Admin-Anfragen in der Replica, mit dem Tag `[replica][membership]`: Ein Follower leitet weiter. `add_member` hängt einen Learner an und antwortet erst nach dem Commit. `get_members` antwortet erst, wenn eine Heartbeat-Runde den Leader bestätigt hat; ein isolierter Leader antwortet nicht, bis die Verbindung zurück ist. Nichts zu ändern ergibt „ok“ ohne neuen Eintrag, andere Adressen unter derselben Id ergeben `invalid_change`. Solange eine Änderung nicht committed ist, antwortet der Leader `change_in_progress`. Den letzten Voter zu entfernen ist ungültig. Ein Leader, der sich entfernt, bekommt „ok“, tritt zurück, und die übrigen wählen einen neuen.
- Das Protokoll: Admin-Anfragen und Mitgliederlisten hin und zurück, feste Kodierungen der Version 2, ungültige Bytes an jeder Stelle und eine Anzahl von Mitgliedern, die mehr ankündigt, als Bytes folgen.
- Mit echten Hosts, in `tests/integration/membership_tests.cpp`: Ein vierter Host tritt bei, holt auf und wird Voter. Host 1 wird entfernt und angehalten, Wiederholungen ändern nichts, und nachdem auch Host 2 angehalten ist, braucht jede Mehrheit den neuen Host 4. Eine Adresse, die der Host nicht lesen kann, ergibt `invalid_change`.
- Der Smoke-Test nimmt Knoten 4 auf, der über den Snapshot des Leaders aufholt und Voter wird, entfernt Knoten 1 und startet danach den ganzen Cluster neu (@kap-netz).
- In der Simulation (@kap-tests-mitglieder), mit dem Tag `[sim][membership]`: Ein Knoten, der später startet, wird aufgenommen, holt über einen Snapshot auf und wird Voter. Ein entfernter Follower wird angehalten, und die beiden übrigen arbeiten weiter. Ein entfernter Leader tritt zurück, und die übrigen wählen einen neuen. Ein entfernter Knoten, der von seiner Entfernung nichts mitbekommen hat, läuft weiter und wirbt in immer höheren Terms, aber der Leader bleibt Leader, im selben Term (Regel 6).
- Der Invariantenprüfer sieht nach jedem Schritt in jedem Log nach, ob aufeinanderfolgende Konfigurationen sich in höchstens einem Voter unterscheiden (@tab-invarianten).
- Der Chaos-Test `cluster: members change under chaos, and the history stays linearizable` nimmt Server auf und entfernt sie, während Netz und Knoten ausfallen, Snapshots entstehen und Clients arbeiten (@kap-tests-chaos-mitglieder). Der simulierte Admin und sein Verhalten bei Hinweisen, fehlenden Antworten und `change_in_progress` haben eigene Tests.

Alle früheren Tests laufen unverändert weiter, nun mit einer Bootstrap-Konfiguration. Wo ein Test einen Knoten auf vorbereitetem Speicher startet, legt er die erste Konfiguration selbst hinein (`bootstrapped({1, 2, 3})`), denn ein Speicher mit Term oder Einträgen wird nicht mehr gebootstrappt. Die Simulation bootstrappt die Knoten, mit denen sie beginnt, mit den Votern 1 bis $n$, bei jedem Start, wie `cluster.sh start`; Knoten, die sie später startet, nie.

#fragen(
  [Drei Server sollen zu fünf werden. Warum darf man nicht beide neuen Server in einem Schritt aufnehmen, wohl aber nacheinander?],
  [Warum gilt eine Konfiguration schon, wenn ihr Eintrag angehängt ist, und nicht erst, wenn er committed ist?],
  [Ein Follower hat einen Konfigurationseintrag angehängt, der nie committed wird. Was geschieht mit seiner Konfiguration, wenn der nächste Leader den Eintrag überschreibt?],
  [Warum zählt die Stimme eines Learners nicht, und warum beginnt ein Learner keine Wahl?],
  [Warum ist die erste Konfiguration ein Snapshot bei Index 0 und kein Eintrag bei Index 1?],
  [Ein Server startet ohne `--bootstrap` in einem leeren Verzeichnis. Was tut er? Was geschähe, wenn Server stattdessen standardmäßig bootstrappten und man zum Beitreten `--join` bräuchte, es aber vergäße?],
  [Warum merkt sich ein Snapshot die Konfiguration an seinem Index?],
  [Warum prüft der Host beim Start, ob die gespeicherte Konfiguration ihn unter seinen Ports erwartet, statt einfach die Kommandozeile zu nehmen?],
  [Warum reicht Regel 2 nicht, und was genau verhindert Regel 3 im Beispiel aus @abb-fehler-2015?],
  [In {1, 2, 3} soll ein neuer, leerer Server 4 dazukommen. Was geschähe, wenn er sofort Voter würde und Server 3 langsam ist?],
  [Warum tritt ein Leader, der sich selbst entfernt, nicht sofort zurück?],
  [Im Beispiel aus @abb-regel8-logs: Warum gewinnt S2 nicht einfach allein, so wie am Ende von @abb-regel8-ablauf? Und warum kann S1 gewinnen, obwohl seine eigene Stimme nicht zählt?],
  [Warum wirbt ein früherer Voter bis zum Commit um Stimmen, ein früherer Learner aber nie? Was kostet es, dass ein früherer Voter wirbt?],
  [Warum ignoriert ein Follower RequestVote nur, solange er vom Leader hört, und nicht immer, wenn er einen Leader kennt?],
  [Warum brauchen Admin-Anfragen keine Session? Was kann eine späte Wiederholung trotzdem anrichten?],
  [Warum beantwortet der Leader `get_members` erst nach einer Heartbeat-Runde? Und warum auch eine Änderung, die nichts zu ändern findet?],
  [`hammurabi-cli add-node` meldet „ok“. Zählt der neue Server dann schon mit? Wie findet ein Skript heraus, wann er Voter ist?],
  [Warum nimmt der Host Datagramme von Servern an, die nicht in der Konfiguration stehen, und was kostet das?],
  [Warum prüft der Host die Adressen in `add_member`, und warum muss eine Adresse genau in seiner Schreibweise stehen?],
)
