#import "../vorlage.typ": *
#let cluster-cpp = "tests/sim/cluster.cpp"
#let linearizability-cpp = "tests/sim/linearizability.cpp"
#let checker-cpp = "tests/sim/invariant_checker.cpp"
#let admin-cpp = "tests/sim/admin.cpp"
#let sim-tests-cpp = "tests/sim/sim_tests.cpp"

= Tests <kap-tests>

Fehler in einem verteilten System brauchen meist eine seltene Reihenfolge von Ereignissen: eine Nachricht, die genau so lange unterwegs ist, dass inzwischen ein neuer Leader gewählt wurde; ein Absturz zwischen zwei bestimmten Schritten. Auf echten Rechnern lässt sich so eine Reihenfolge kaum herstellen und nie wiederholen. hammurabi testet deshalb vor allem in einer Simulation, in der der Test jede Reihenfolge bestimmt, und zwar aus einer einzigen Zahl, dem *Seed*.

== Überblick

#figure(
  table(
    columns: (1.1fr, 0.6fr, 3.2fr, 1.4fr),
    table.header[Ebene][Tests][Was sie prüft][Wo],
    [Unit], [239], [Einzelne Teile: Kodierung, CRC, Dateispeicher, Zustandsmaschine, Protokoll, Raft-Knoten, Snapshots, Konfigurationen, Replica. Ohne Zeit und ohne Netz; jeder Test braucht Millisekunden.], [`tests/unit/`],
    [Simulation], [78], [Ein ganzer Cluster in einem Prozess, mit Netzfehlern, Abstürzen, Snapshots und wechselnden Mitgliedern: Invarianten, Clients, Admin, Linearisierbarkeit.], [`tests/sim/`],
    [Integration], [18], [Echte Sockets auf `localhost`: UDP-Transport, Frames, Host und Client, Server aufnehmen und entfernen.], [`tests/integration/`],
    [Smoke-Test], [Skript], [Echte Prozesse, echte Signale, die echte Kommandozeile, Snapshots auf echten Platten (@kap-netz).], [`scripts/`],
    [Fuzzing], [1 Ziel], [Die Decoder der Nachrichten, Log-Einträge, Konfigurationen und Snapshots mit Millionen zufälliger Eingaben.], [`fuzz/`],
  ),
  caption: [Die Testebenen. Die 335 Tests der ersten drei Ebenen laufen über `ctest`; ihre Catch2-Tags werden zu `ctest`-Labels, sodass `ctest --preset conan-debug -L chaos` nur die vier Chaos-Tests startet.],
) <tab-testebenen>

Die Unit-Tests des Raft-Knotens bedienen ihn von Hand: Nachrichten hinein, `take_output()`, Ergebnis prüfen. @kap-kern zeigt als Beispiel den Test zu Abbildung 8 des Papers. Dieses Kapitel konzentriert sich auf die Simulation, weil sie das meiste Vertrauen stiftet, und auf die Werkzeuge drumherum.

== Die Simulation

Weil der Raft-Kern kein I/O macht (@kap-architektur), kann ein Test ihn genauso gut antreiben wie der Host. Die Klasse `sim::cluster` ist dieser dritte Treiber: Sie hält alle Replicas in einem Prozess, auf einem Thread, und spielt das Netz, die Uhr und den Host. Zeit ist ein Zähler. Zufall kommt aus Generatoren, die alle aus dem einen Seed abgeleitet sind. Derselbe Seed ergibt deshalb Bit für Bit denselben Lauf; ein Test prüft genau das.

#figure(
  {
  set text(size: 8.5pt)
  show raw: set text(size: 7.4pt)
  diagram(
    spacing: (9mm, 7mm),
    node-stroke: 0.6pt,
    node-corner-radius: 3pt,
    node((0, -1), [Simulierter Admin:\ aufnehmen, entfernen], fill: hell(farbe.client), stroke: farbe.client, width: 30mm, name: <ad>),
    node((0, 0), [Simulierte Clients\ 1 … 4], fill: hell(farbe.client), stroke: farbe.client, width: 30mm, name: <cl>),
    node((1, 0), [Client-Netz], fill: hell(farbe.netz), stroke: farbe.netz, width: 22mm, name: <cn>),
    node((2, 0), [Replicas 1, 2, …:\ Raft-Knoten und\ Zustandsmaschine], fill: hell(farbe.follower), stroke: farbe.follower, width: 32mm, name: <r>),
    node((3, 0), [Raft-Netz], fill: hell(farbe.netz), stroke: farbe.netz, width: 20mm, name: <rn>),
    node((2, 1), [`memory_storage`,\ überlebt Abstürze], fill: hell(farbe.disk), stroke: farbe.disk, width: 32mm, name: <st>),
    node((2, -1), [Invariantenprüfer,\ in jedem Schritt], fill: hell(farbe.fehler), stroke: farbe.fehler, width: 32mm, name: <ic>),
    node((0, 1), [Historie aus\ `recorded_op`], fill: hell(farbe.client), stroke: farbe.client, width: 30mm, name: <h>),
    node((0, 2), [Linearisierbarkeits-\ prüfer, am Ende], fill: hell(farbe.fehler), stroke: farbe.fehler, width: 30mm, name: <lc>),
    edge(<ad>, <cn>, "<|-|>"),
    edge(<cl>, <cn>, "<|-|>"),
    edge(<cn>, <r>, "<|-|>"),
    edge(<r>, <rn>, "-|>", bend: 35deg, [senden]),
    edge(<rn>, <r>, "-|>", bend: 35deg, [zustellen]),
    edge(<r>, <st>, "-|>"),
    edge(<r>, <ic>, "-|>", [Leader, Logs, Commits], label-side: left),
    edge(<cl>, <h>, "-|>"),
    edge(<h>, <lc>, "-|>"),
  )
  },
  caption: [Die Simulation. Alles außer dem Linearisierbarkeitsprüfer gehört zu `sim::cluster` und läuft in `cluster::step()`, einmal pro Tick. Die beiden Netze sind zwei Exemplare derselben Klasse mit getrennten Fehlereinstellungen. Seit Phase 11 startet der Cluster auch neue Knoten, und der Admin nimmt sie auf oder entfernt Mitglieder (@kap-tests-mitglieder).],
) <abb-simulation>

=== Das Netz

`sim::network` ist eine Vorlage für beide Arten von Paketen, `raft::envelope` und `client_packet`. Das Konzept `routable` verlangt nur, dass ein Paket kopierbar ist und `from` und `to` vom selben, geordneten Typ hat. Die wichtigste Entscheidung steht als Kommentar in der Deklaration: Alle Fehler werden beim *Senden* entschieden, nicht beim Zustellen.

#auszug("tests/sim/network.h", "void network<Packet>::send(Packet packet, tick_t now) {")

Ein Paket ist verloren, wenn Absender und Empfänger in verschiedenen Teilen des Netzes sind oder der Zufall es so will (Zeile #zeile("tests/sim/network.h", "if (!reachable(packet.from, packet.to)")). Sonst kommt es mit einer zufälligen Verzögerung in die Warteschlange, und vielleicht ein zweites Mal mit einer eigenen Verzögerung. Weil die Verzögerungen verschieden sein können, entstehen auch vertauschte Pakete. Das Netz kann also alles, was @tab-netzfehler aufzählt.

Dass Fehler beim Senden fallen, hat zwei Folgen, die je ein Test festhält. Ein Paket, das vor einer Teilung abgeschickt wurde, kommt noch an, wie ein Paket, das schon auf der Leitung war. Und ein Paket, das während einer Teilung abgeschickt wurde, bleibt verloren, auch wenn die Teilung vor seiner Ankunft endet. Der Vorteil: Jedes Paket verbraucht seine Zufallszahlen beim Senden, in fester Reihenfolge, und was später mit dem Netz geschieht, ändert nichts mehr an ihm. Das hält die Läufe reproduzierbar und das Netz einfach.

#auszug("tests/sim/network.h", "std::vector<Packet> network<Packet>::deliver(tick_t now) {")

Zugestellt wird nach Fälligkeit und bei Gleichstand nach Sendereihenfolge (`seq`). Ohne diese zweite Sortierung hinge die Reihenfolge innerhalb eines Ticks davon ab, wie die Standardbibliothek sortiert.

#merke[Auch die Zufallszahlen sind portabel gewählt. `random_between` rechnet selbst mit `rng() % n`, statt `std::uniform_int_distribution` zu benutzen, und eine Teilung entsteht durch einen Münzwurf pro Knoten statt durch `std::shuffle`. Beide liefern je nach Standardbibliothek andere Ergebnisse; so ergibt ein Seed auf Linux und macOS denselben Lauf.]

=== Ein Schritt

#auszug("tests/sim/cluster.cpp", "void cluster::step() {")

- *Zeile #zeile(cluster-cpp, "now_ += 1;", nach: "void cluster::step() {"):* Ein Schritt ist ein Tick für alle.
- *Zeilen #zeilen(cluster-cpp, "for (const auto& packet : net_.deliver(now_)) {"):* Fällige Raft-Nachrichten gehen an ihre Replicas. Ist ein Knoten gerade abgestürzt, ist die Nachricht verloren.
- *Zeilen #zeilen(cluster-cpp, "for (const auto& packet : client_net_.deliver(now_)) {"):* Fällige Client-Pakete: Anfragen gehen an Replicas, Antworten an Clients und den Admin. Der Cluster merkt sich zu jeder Anfrage, wer auf die Antwort wartet, wie der Host in `waiting_`.
- *Zeilen #zeilen(cluster-cpp, "for (const auto& request : admin_.take_done()) {"):* Was ein Leader dem Admin eben mit „ok“ beantwortet hat. Ein entfernter Knoten wird vorgemerkt; anhalten wird ihn erst `stop_removed` (@kap-tests-mitglieder).
- *Zeilen #zeilen(cluster-cpp, "for (const auto& [id, r] : replicas_) {", nach: "void cluster::step() {"):* Jede Replica tickt; ihre Ausgabe wird verteilt. Nachrichten gehen ins Raft-Netz, committete Einträge an den Invariantenprüfer, Antworten ins Client-Netz.
- *Zeilen #zeilen(cluster-cpp, "for (auto& c : clients_) {", nach: "void cluster::step() {"):* Jeder Client tickt und schickt, was er zu schicken hat.
- *Zeilen #zeilen(cluster-cpp, "admin_.tick(now_);"):* Ebenso der Admin.
- *Zeilen #zeile(cluster-cpp, "for (const auto& [id, r] : replicas_) {", nach: "admin_.tick(now_);")–#ende(cluster-cpp, "for (auto a = replicas_.begin(); a != replicas_.end(); ++a) {"):* Der Invariantenprüfer sieht sich alle Leader, die Konfigurationen in jedem Log und alle Paare von Logs an, jedes Log als `log_view`: Snapshot und Einträge danach (@kap-snapshots-sim).
- *Zeilen #zeilen(cluster-cpp, "} catch (const invariant_violation& e) {"):* Ein Verstoß bekommt die letzten 200 Ereignisse angehängt: wer wann was geschickt, zugestellt und committet hat.

Da jede Verzögerung mindestens einen Tick beträgt, kommt nichts, was in Schritt $t$ gesendet wird, noch in Schritt $t$ an. Die Reihenfolge der Knoten innerhalb eines Schritts spielt deshalb keine Rolle.

*Einstellungen.* Was der Cluster seinen Replicas mitgibt, steht in `cluster_options`: wie oft sie Snapshots nehmen (`snapshot_every`, voreingestellt nie) und wie viele Bytes eine Nachricht an Einträgen oder Snapshot tragen darf (`max_append_bytes`, voreingestellt 1300 wie im Server). Die Chaos-Tests würfeln beides aus dem Seed (@kap-snapshots-sim).

*Abstürze.* `crash(id)` zerstört die Replica: Rolle, Commit-Index, Zustandsmaschine und wartende Anfragen sind weg. Ihr `memory_storage` bleibt, wie eine Platte. `restart(id)` baut eine neue Replica, die aus demselben Speicher lädt (@kap-sicherheit). Sie bekommt einen neuen Seed, so wie ein echter Server nach dem Neustart neue Zufallszahlen aus `std::random_device` zieht.

=== Der Invariantenprüfer

Der Prüfer beobachtet den Cluster von außen und vergleicht, was er sieht, mit den Garantien aus @tab-garantien, seit Phase 11 auch mit der Grundregel der Mitgliederwechsel:

#figure(
  table(
    columns: (1.5fr, 1.5fr, 3fr),
    table.header[Eigenschaft][Wann][Wie],
    [Election Safety], [in jedem Schritt, für jeden Knoten in der Leader-Rolle], [Der Prüfer merkt sich zu jedem Term den ersten Leader. Ein anderer Leader im selben Term ist ein Verstoß.],
    [Leader Completeness], [wenn der Leader eines Terms zum ersten Mal erscheint], [Sein Log muss jeden Eintrag enthalten, den je ein Knoten als committet ausgegeben hat, am selben Index. Unter seinem Snapshot sind die Einträge weg; am Index des Snapshots zählt dessen Term.],
    [State Machine Safety], [bei jeder Ausgabe committeter Einträge], [Der Prüfer merkt sich zu jedem Index den ausgegebenen Eintrag. Ein anderer Eintrag am selben Index ist ein Verstoß.],
    [Log Matching], [in jedem Schritt, für jedes Paar laufender Knoten], [Über den Anker, siehe unten.],
    [Leader Append-Only], [nicht in der Simulation], [Folgt aus dem Aufbau des Codes (@kap-sicherheit).],
    [Ein Voter pro Änderung (@kap-mitglieder-idee)], [in jedem Schritt, für jeden laufenden Knoten], [Aufeinanderfolgende Konfigurationen im Log unterscheiden sich in höchstens einem Voter; die erste nach dem Snapshot in höchstens einem von der des Snapshots. Siehe unten.],
  ),
  caption: [Was der Invariantenprüfer prüft.],
) <tab-invarianten>

Log Matching sagt: Haben zwei Logs am selben Index einen Eintrag desselben Terms, sind sie bis zu diesem Index gleich. Alle Paare von Indizes einzeln zu prüfen, wäre teuer. Es genügt der höchste solche Index, der *Anker*:

#auszug("tests/sim/invariant_checker.cpp", "void invariant_checker::check_log_matching(")

Sind die Logs bis zum Anker gleich, sind sie auch bis zu jedem kleineren Index gleich, an dem die Terme übereinstimmen. Oberhalb des Ankers dürfen sich die Logs beliebig unterscheiden.

Seit Phase 10 können Logs kompaktiert sein. Der Prüfer vergleicht deshalb erst ab `first`, dem ersten Index, den beide Logs noch haben. Was darunter liegt, steckt in einem Snapshot; es war committed, und das prüft State Machine Safety. `log_view::at` rechnet den Index in eine Stelle von `entries` um, wie `term_at` im Kern (@kap-snapshots-kern).

*Konfigurationen.* Seit Phase 11 sieht der Prüfer auch nach, ob jede Änderung der Mitglieder höchstens einen Voter betrifft (@kap-mitglieder-idee). Er prüft jedes Log, nicht nur die committeten Konfigurationen: Eine Konfiguration gilt ab dem Anhängen (Regel 1), eine falsche richtete also schon Schaden an, bevor sie committed oder abgeschnitten wird.

#auszug(checker-cpp, "void invariant_checker::check_configurations(")

- *Zeilen #zeilen(checker-cpp, "const raft::configuration* previous =", bis: "std::optional<raft::configuration> first_of_joined;"):* Die erste Konfiguration im Log vergleicht er mit der des Snapshots. Deshalb trägt `log_view` seit Schritt 11.4 auch sie (`snapshot_config`), und der Knoten hat dafür eine neue Abfrage, `snapshot_configuration()`. Ein Knoten, der beigetreten ist, hat keinen Bootstrap gemacht: Sein Snapshot an Index 0 hat keine Mitglieder. Seine erste Konfiguration lässt sich mit nichts vergleichen. Der Prüfer hält sie in `first_of_joined` fest, als Vergleich für die nächste, merkt sie sich aber nicht als geprüft.
- *Zeilen #zeilen(checker-cpp, "const auto key = std::pair{index, entry.term};", bis: "continue;"):* Was er schon geprüft hat, merkt er sich mit Index und Term. Nach Log Matching hat jedes Log, das denselben Eintrag hat, davor dieselben Einträge, also auch dieselbe Konfiguration davor. So dekodiert er jede Konfiguration nur einmal, obwohl er in jedem Schritt jedes Log durchgeht.
- *Zeilen #zeilen(checker-cpp, "if (voters_changed(*previous, *config) > 1) {"):* Er zählt die geänderten Voter selbst (`voters_changed`), statt `one_voter_apart` aus dem Kern zu benutzen. Ein Fehler dort soll ihm ja auffallen. Aus demselben Grund beschreibt der Linearisierbarkeitsprüfer die Operationen ein zweites Mal (@kap-tests-linear).

Der Test `cluster: chaos with proposals keeps every safety invariant` füttert den Prüfer mit schwierigem Material: Jeder Knoten in der Leader-Rolle schlägt zufällig Befehle vor, etwa alle 50 Ticks einen, auch ein veralteter Leader in einer Minderheit, dessen Einträge später überschrieben werden müssen. Jeder Befehl ist ein `put` auf einen neuen Schlüssel und damit einmalig; verwechselte Raft zwei Einträge, wäre der Unterschied sichtbar. Die Session der Befehle wurde nie angemeldet, also antwortet jede Zustandsmaschine `session_expired`. Das ist gleich, denn hier zählt nur der Eintrag im Log.

#achtung[Nach Schritt 8.2 replizierte dieser Test nur noch No-ops. Er schlug damals `get`s ohne Session vor, und die beantwortet seit ReadIndex der Leader, ohne einen Log-Eintrag zu schreiben. Der Test bestand trotzdem, denn er prüfte nur, dass er etwas vorgeschlagen hatte. Aufgefallen ist es erst beim Schreiben dieses Handbuchs. Seitdem prüft er am Ende, dass Befehle committet wurden. Die zählt inzwischen der Invariantenprüfer (`committed_count`), denn nach einem Snapshot steht im Log des Leaders vielleicht keiner mehr. Ein Test sollte prüfen, was er bewirken soll, nicht, was er selbst getan hat.]

=== Simulierte Clients

`sim::client` verhält sich wie die Kommandozeile, nur ohne I/O: Er meldet eine Session an, führt dann zufällige Operationen nacheinander aus und wiederholt jede, bis eine Antwort kommt oder er aufgibt.

#auszug("tests/sim/client.cpp", "kv::operation client::random_operation(std::uint64_t op_number) {")

Jeder geschriebene Wert ist einmalig, etwa `"c3.10"` für die zehnte Operation von Client 3. So zeigt jedes Ergebnis eines `get` auf genau einen Schreibzugriff, und der Prüfer muss nicht raten. Ein `cas` erwartet den Wert, den der Client zuletzt gesehen hat; so hat es eine faire Chance zu gelingen.

#figure(
  table(
    columns: (1.6fr, 1fr, 1.4fr, 3fr),
    table.header[Einstellung][Standard][Linearisierbarkeits-Test][Bedeutung],
    [`retry_after`], [30], [20], [Ticks ohne Antwort, dann zum nächsten Knoten],
    [`give_up_after`], [500], [150], [Ticks seit dem ersten Senden, dann gilt das Ergebnis als unbekannt],
    [`no_leader_backoff`], [5], [5], [Wartezeit nach „nicht Leader“ ohne Hinweis],
    [`max_think`], [5], [150], [Pause zwischen zwei Operationen, zufällig zwischen 0 und diesem Wert],
    [`operations`], [20], [25], [danach ist der Client fertig],
    [`keys`], [3], [2], [Schlüssel `k0`, `k1`, …],
  ),
  caption: [Die Einstellungen eines simulierten Clients, in Ticks. Der Linearisierbarkeits-Test gibt früher auf, damit Operationen mit unbekanntem Ausgang entstehen, und verteilt die Operationen mit langen Pausen über die ganze Chaos-Phase.],
) <tab-sim-client>

Jede abgeschlossene Operation landet als `recorded_op` in der Historie: Client, Operation, Ergebnis, Tick des ersten Sendens (`call`) und Tick der Antwort (`ret`). Gibt der Client auf, ist das Ergebnis `nullopt` und `ret` der Wert `never`. Hat er dabei einen nummerierten Schreibzugriff aufgegeben, beendet er auch seine Session, denn die nächste Nummer ließe eine Lücke, falls der aufgegebene Zugriff nie ausgeführt wurde. Ebenso behandelt er `session_expired` (@kap-clients).

=== Mitglieder in der Simulation <kap-tests-mitglieder>

Für Phase 11 kann der Cluster, was `cluster.sh add` und `cluster.sh remove` können (@kap-mitglieder-werkzeuge):

- `start_node()` startet einen Knoten mit leerem Speicher und ohne Bootstrap. Er bekommt die Id nach der höchsten bisher vergebenen; keine Id kommt zweimal vor, auch nicht die eines entfernten Knotens. Die Clients und der Admin lernen seine Adresse (`learn`), sonst liefe ein Hinweis auf ihn ins Leere. Den Bootstrap bekommen nur die Knoten aus dem Konstruktor (`initial_`), bei jedem Start wie bei `cluster.sh start`; wirken kann er nur auf leerem Speicher (@kap-mitglieder-start).
- `add_member(id)` und `remove_member(id)` geben dem Admin eine Anfrage; `admin_done()` sagt, ob er alle erledigt hat.
- `stop_removed()` hält die Knoten an, deren Entfernung der Admin mit „ok“ beantwortet bekam, und zwar endgültig: `restart` nimmt sie nicht mehr an, und `node_ids()` nennt sie nicht mehr. Bis dahin läuft ein entfernter Knoten weiter. Hat er seine Entfernung verpasst, läuft sein Timer ab, und er bittet um Stimmen, mit immer höheren Terms; ebenso ein früherer Voter, der den Commit seiner Entfernung nicht mitbekommt (Regel 8). Dafür gibt es Regel 6 (@kap-mitglieder-regel6), und ein eigener Test zeigt, dass der Leader dabei Leader bleibt.

Der Admin, `sim::admin`, arbeitet wie `hammurabi-cli add-node` (@kap-mitglieder-werkzeuge): eine Anfrage nach der anderen, jeweils an den Knoten, der zuletzt nach Leader aussah.

#auszug(admin-cpp, "void admin::receive(const client_packet& packet, tick_t now) {")

- *„ok“* beendet die Anfrage, ob die Änderung eben committed wurde oder nichts zu ändern war.
- *`not_leader`* mit Hinweis schickt die Anfrage sofort an den genannten Knoten. Ohne Hinweis wartet der Admin kurz und versucht den nächsten Knoten, ebenso, wenn 30 Ticks lang keine Antwort kommt.
- *`change_in_progress`* heißt: Der Leader ist da, aber mit einer anderen Änderung beschäftigt. Der Admin fragt ihn nach 10 Ticks noch einmal, nicht den nächsten Knoten (Zeile #zeile(admin-cpp, "op.paused = true;")).
- *Jede andere Antwort* ist ein Fehler im Test oder im System. Der Admin wirft eine Ausnahme, und der Test schlägt fehl.

Anders als der echte Client gibt der Admin nie auf.

#entscheidung(
  [Der simulierte Admin gibt nie auf],
  lage: [Ein simulierter Client gibt nach `give_up_after` Ticks auf und zeichnet „unbekannt“ auf; der Linearisierbarkeitsprüfer kommt damit zurecht. Für die Mitglieder gibt es keinen solchen Prüfer. Am Ende vergleicht der Test die Konfiguration des Leaders mit der Liste, die er selbst führt.],
  optionen: [(a) Aufgeben wie der Client und am Ende beide Ausgänge zulassen; (b) nie aufgeben.],
  wahl: [(b).],
  grund: [Nach (a) bliebe jede aufgegebene Änderung eine offene Frage, und mit jeder weiteren verdoppelten sich die möglichen Endzustände. Mit (b) steht das Ende fest. Das ist sicher, weil Admin-Anfragen idempotent sind (@kap-mitglieder-protokoll): Ging ein früherer Versuch durch, ist beim nächsten nichts mehr zu ändern, und die Antwort ist trotzdem „ok“.],
  preis: [Eine Änderung, die nie gelingen kann, hält den Test bis an seine Grenze auf, 10 000 Ticks; dann schlägt er fehl. Das ist gewollt, denn so eine Änderung wäre ein Fehler.],
)

=== Der Linearisierbarkeitsprüfer <kap-tests-linear>

Am Ende eines Laufs liegt eine Historie vor. Der Prüfer beantwortet die Frage aus @kap-clients: Gibt es eine Reihenfolge aller Operationen, die

+ die Echtzeit achtet: Endete A, bevor B begann, kommt A vor B; und
+ auf einer gewöhnlichen `std::map` nachgespielt genau die aufgezeichneten Ergebnisse liefert?

Ein unbekanntes Ergebnis passt zu allem, und eine Operation mit unbekanntem Ausgang darf auch ganz fehlen. Die Zeit zählt in Ticks; zwei Ereignisse im selben Tick lassen sich nicht ordnen. A kommt deshalb nur dann sicher vor B, wenn `A.ret < B.call`. Im Zweifel nimmt der Prüfer also Gleichzeitigkeit an und erlaubt mehr Reihenfolgen; einen Fehlalarm kann das nicht auslösen.

Der Prüfer sucht nach dem Verfahren von Wing und Gong @wing1993, mit einem Gedächtnis für Sackgassen, wie es auch Knossos @knossos und Porcupine @porcupine tun:

#auszug("tests/sim/linearizability.cpp", "    bool search(const model& current) {")

- *Zeilen #zeilen(linearizability-cpp, "if (known_left_ == 0) {"):* Sind nur noch Operationen mit unbekanntem Ausgang übrig, ist die Suche fertig: Sie wirken später oder nie.
- *Zeilen #zeilen(linearizability-cpp, "tick_t earliest_ret = never;", bis: "ops_[i]->call <= earliest_ret"):* Als Nächstes darf nur eine Operation kommen, vor der keine verbleibende Operation schon beendet war. Ihr Aufruf muss also spätestens bei der frühesten verbleibenden Antwort liegen. Weil die Operationen nach Aufruf sortiert sind, kann die Schleife beim ersten zu späten Aufruf aufhören.
- *Zeilen #zeilen(linearizability-cpp, "auto [result, next] = apply(current, op.op);"):* Der Prüfer spielt die Operation auf dem Modell nach, einem `std::optional<std::string>` für den einen Schlüssel. Liefert sie hier ein anderes Ergebnis als aufgezeichnet, passt sie an dieser Stelle nicht.
- *Zeilen #zeilen(linearizability-cpp, "take(i);", nach: "bool search(const model& current) {"):* Sonst nimmt er sie, sucht rekursiv weiter und legt sie danach zurück. Das ist Backtracking.
- *Zeile #zeile(linearizability-cpp, "dead_ends_.emplace(done_, current);"):* Führt kein Weg weiter, merkt er sich den Zustand als Sackgasse.

@abb-suche zeigt die Suche an einem kleinen Beispiel.

#figure(
  stack(dir: ttb, spacing: 7mm,
    zeitachse(7, 1.25, (
      (wer: [P], von: 1, bis: 3, text: [`put x 1` → ok]),
      (wer: [G1], von: 2, bis: 5, text: [`get x` → fehlt]),
      (wer: [G2], von: 4, bis: 6, text: [`get x` → 1]),
    ), marken: (1, 2, 3, 4, 5, 6)),
    {
    set text(size: 8pt)
    show raw: set text(size: 7.2pt)
    let gut = (fill: hell(farbe.disk), stroke: farbe.disk)
    let schlecht = (fill: hell(farbe.fehler), stroke: farbe.fehler)
    diagram(
      spacing: (5mm, 5mm),
      node-stroke: 0.6pt,
      node-corner-radius: 3pt,
      node((1.5, 0), [Start: `x` fehlt], fill: hell(farbe.netz), stroke: farbe.netz, name: <s>),
      node((0.5, 1), [① P: ok ✓\ jetzt `x` = 1], ..gut, name: <p>),
      node((2.5, 1), [④ G1: fehlt ✓\ `x` fehlt weiter], ..gut, name: <g1>),
      node((0, 2), [② G1: liefert 1 ✗\ aufgezeichnet: fehlt], ..schlecht, name: <pg1>),
      node((1, 2), [③ G2: 1 ✓], ..gut, name: <pg2>),
      node((1, 3), [G1: liefert 1 ✗\ Sackgasse, gemerkt], ..schlecht, name: <pg2g1>),
      node((2.5, 2), [⑤ P: ok ✓\ G2 darf noch nicht], ..gut, name: <g1p>),
      node((2.5, 3), [⑥ G2: 1 ✓\ gefunden: G1, P, G2], fill: hell(farbe.leader), stroke: farbe.leader, name: <ziel>),
      edge(<s>, <p>, "-|>"),
      edge(<s>, <g1>, "-|>"),
      edge(<p>, <pg1>, "-|>"),
      edge(<p>, <pg2>, "-|>"),
      edge(<pg2>, <pg2g1>, "-|>"),
      edge(<g1>, <g1p>, "-|>"),
      edge(<g1p>, <ziel>, "-|>"),
    )
    },
  ),
  caption: [Oben eine Historie für einen Schlüssel, unten die Suche, die Ziffern geben die Reihenfolge an. Am Anfang dürfen P und G1 zuerst kommen, G2 nicht, denn P endete (Tick 3), bevor G2 begann (Tick 4). Der Prüfer versucht zuerst P; danach liefert jedes `get` den Wert 1, und G1 passt nirgends mehr hin. Also geht er zurück und versucht G1 zuerst. Die Reihenfolge G1, P, G2 erklärt alle Ergebnisse: Die Historie ist linearisierbar.],
) <abb-suche>

*Das Gedächtnis.* Ohne es probiert die Suche im schlimmsten Fall alle $n!$ Reihenfolgen. Doch wie es weitergeht, hängt nur davon ab, *welche* Operationen schon eingeordnet sind und welchen Wert das Modell hat, nicht von deren Reihenfolge. Das Paar aus beidem ist der Schlüssel in `dead_ends_`. Erreicht die Suche dasselbe Paar auf einem anderen Weg, weiß sie sofort, dass es nicht weitergeht. Weil die Echtzeit die meisten Reihenfolgen ohnehin verbietet, bleibt die Zahl der Zustände klein: Ein Test mit 400 Operationen auf einem Schlüssel, von denen sich bis zu fünf überlappen, braucht in einem Debug-Build 21 Millisekunden.

*Pro Schlüssel.* Linearisierbarkeit ist lokal (@kap-clients): Eine Historie ist genau dann linearisierbar, wenn die Operationen jedes einzelnen Schlüssels es sind. `non_linearizable_key` zerlegt die Historie deshalb nach Schlüsseln und meldet den ersten, für den es keine Reihenfolge gibt. Zwei kleine Suchen sind viel billiger als eine große.

*Unabhängig vom Code.* Das Modell in `linearizability.cpp` beschreibt `get`, `put`, `delete` und `cas` ein zweites Mal, absichtlich getrennt von `kv::state_machine`. Ein Fehler dort wiederholte sich sonst im Prüfer und bliebe unsichtbar.

Der Prüfer hat 15 eigene Tests mit Historien, deren Antwort feststeht. Darunter: ein verlorenes Update wird abgelehnt; zwei `cas` vom selben Wert aus können nicht beide gewinnen; ein doppelt ausgeführter Schreibzugriff fällt auf, sobald jemand die erste Ausführung gesehen hat (@abb-put-doppelt).

== Chaos

Vier Tests werfen alles zusammen, was schiefgehen kann:

#figure(
  table(
    columns: (2.6fr, 0.8fr, 0.8fr, 0.7fr, 2.6fr),
    table.header[Test][Knoten][Ticks][Seeds][Danach geprüft],
    [`cluster: chaos, then heal → a stable leader`], [5], [5000], [50], [Nach dem Heilen gibt es binnen 500 Ticks genau einen Leader, und alle anderen folgen ihm im selben Term.],
    [`cluster: chaos with proposals keeps every safety invariant`], [5], [5000], [20], [Die Invarianten in jedem Schritt, danach wie oben; Befehle wurden committet.],
    [`cluster: under chaos, the clients' history stays linearizable`], [5], [3000], [20], [Vier Clients mit je 25 Operationen auf zwei Schlüsseln werden fertig, und ihre Historie ist linearisierbar.],
    [`cluster: members change under chaos, and the history stays linearizable`], [3 am Anfang, dann 1 bis 5 Mitglieder], [3000], [20], [Der Admin und drei Clients werden fertig. Alle holen auf, die Konfiguration des Leaders enthält genau die erwarteten Mitglieder, alle als Voter, die Zustandsmaschinen sind gleich, und die Historie ist linearisierbar.],
  ),
  caption: [Die Chaos-Tests in `tests/sim/sim_tests.cpp`. Alle vier würfeln aus dem Seed auch, ob und wie oft die Replicas Snapshots nehmen (@kap-snapshots-sim).],
) <tab-chaos>

Ein Chaos-Lauf besteht aus *Epochen* von 50 bis 300 Ticks. Eine Epoche ist lang genug für Wahlen; ein Fehler, der nur einen Tick dauerte, würde Raft kaum stören. Zu Beginn jeder Epoche würfelt der Test eine neue Lage aus:

#auszug("tests/sim/sim_tests.cpp", "void apply_random_faults(")

Ein Drittel der Epochen hat keine Teilung, damit zwischendurch auch Leader gewählt werden können. Die Verzögerung bleibt weit unter dem Wahl-Timeout von mindestens 15 Ticks. Der Linearisierbarkeits-Test stört zusätzlich das Client-Netz, und in jeder Epoche kann ein Knoten abstürzen oder ein abgestürzter neu starten, aber nie so viele, dass die Mehrheit fehlt:

#auszug("tests/sim/sim_tests.cpp", "void apply_random_crashes(")

Bei fünf Knoten stürzt also nur ein Knoten ab, solange höchstens einer fehlt; mehr als zwei sind nie gleichzeitig weg. Nach der Chaos-Phase heilt der Test das Netz, startet die abgestürzten Knoten neu und prüft dann.

Die Helfer bekommen die Knoten als Liste, `c.node_ids()`, seit Phase 11 die Knoten sich ändern können. Für die drei älteren Tests mit festen fünf Knoten ändert das nichts, nicht einmal die Zufallszahlen: Ein Seed ergibt dieselben Fehler wie zuvor.

#figure(
  cetz.canvas(length: 1cm, {
    import cetz.draw: *
    let teile = (
      (2.0, [ohne Teilung], hell(farbe.netz), none),
      (2.8, [{1, 4} | {2, 3, 5}], hell(farbe.candidate), none),
      (1.8, [3 isoliert], hell(farbe.leader), [2 stürzt ab]),
      (2.3, [ohne Teilung], hell(farbe.netz), none),
      (2.0, [{2} | {1, 3, 4, 5}], hell(farbe.candidate), [2 startet neu]),
      (0.8, […], white, none),
      (2.6, [Ruhe, dann prüfen], hell(farbe.disk), [alle laufen wieder]),
    )
    let x = 0
    for (breite, was, f, absturz) in teile {
      rect((x, 0), (x + breite, 0.8), fill: f, stroke: 0.5pt + luma(140))
      content((x + breite / 2, 0.4), text(size: 7.5pt, was))
      if absturz != none {
        line((x, -0.15), (x, 0.95), stroke: 1.2pt + farbe.fehler)
        content((x + 0.06, -0.12), anchor: "north-west", text(size: 6.8pt, fill: farbe.fehler, absturz))
      }
      x += breite
    }
    // Brace over the second epoch, and over the calm phase at the end.
    let klammer(a, b, was) = {
      line((a, 1.0), (a, 1.15), (b, 1.15), (b, 1.0), stroke: 0.6pt + luma(110))
      content(((a + b) / 2, 1.2), anchor: "south", text(size: 7pt, fill: luma(80), was))
    }
    klammer(2.0, 4.8, [eine Epoche: 50–300 Ticks])
    klammer(x - 2.6, x, [ohne Fehler])
    content((0, -0.6), anchor: "north-west", text(size: 7pt, fill: luma(80))[Jede Epoche außerdem: Verlust 0–200 ‰, Verdopplung 0–100 ‰, Verzögerung 1 bis n Ticks mit n zwischen 1 und 5.])
  }),
  caption: [Ein möglicher Chaos-Lauf, nicht maßstäblich. Jede Epoche würfelt Teilung, Verlust, Verdopplung und Verzögerung neu aus; Abstürze und Neustarts fallen auf Epochengrenzen.],
) <abb-chaos>

=== Mitglieder unter Chaos <kap-tests-chaos-mitglieder>

Der vierte Test beginnt mit drei Knoten und ändert die Mitglieder, während alles andere schiefgeht: Teilungen, Verluste, Verdopplungen und Abstürze in beiden Netzen, Snapshots nach den Einstellungen des Seeds, drei Clients, die lesen und schreiben. Eine Änderung sieht so aus:

#auszug(sim-tests-cpp, "bool change_random_member(")

Der Test führt in `members` mit, was die Konfiguration enthalten muss, sobald der Admin fertig ist. Er hält einen bis fünf Mitglieder. Entfernt wird ein beliebiges Mitglied, manchmal der Leader (Regel 5), manchmal ein Knoten, der gerade abgestürzt ist, manchmal ein Learner. Ist der Admin frei, beginnt mit einer Wahrscheinlichkeit von 1 % pro Tick die nächste Änderung, im Mittel also etwa 100 Ticks nach dem Ende der letzten (Zeile #zeile(sim-tests-cpp, "if (c.admin_done() && random_between(chaos, 0, 99) == 0 && change_random_member(c, chaos, members)) {")).

Dabei benimmt sich der Test wie ein *ungeduldiger Betreiber*: Er wartet nicht, bis ein neuer Knoten Voter ist. So überschneiden sich seine Änderungen mit den Beförderungen, die der Leader selbst vornimmt, und genau davor schützt Regel 2. Nur eines verlangt er nie: Solange die Konfiguration des Leaders weniger als zwei Voter hat, entfernt er niemanden. Den letzten Voter zu entfernen lehnt der Leader mit `invalid_change` ab, und der Admin hielte das für einen Fehler im Test.

#auszug(sim-tests-cpp, "// How many voters the leader's configuration has", bis: ("std::size_t leader_voters(", "}"))

Dahin kam der Test in drei Fassungen, und jede lehrt etwas:

+ *Die erste* hielt drei bis fünf Mitglieder und entfernte ohne Rücksicht auf die Voter. Von 1000 Läufen scheiterten zwei. Seed 910 war ein Fehler im Test: Er hatte Voter entfernt, während die neuen Knoten noch Learner waren, weil sie abgestürzt waren oder zurücklagen, bis ein einziger Voter mit drei Learnern übrig war; dessen Entfernung lehnte der Leader zu Recht ab. „ok“ auf `add_member` heißt eben nur: Learner (@kap-mitglieder-admin). Seed 960 war ein Fehler im Kern: Der Lauf blieb am Ende stehen, in der Lage aus Abbildung 4.6 der Dissertation, und Regel 8 behebt ihn (@kap-mitglieder-regel8).
+ *Die zweite* wartete wie ein vorsichtiger Betreiber, bis jeder neue Knoten Voter war. Alle 1000 Läufe bestanden, aber der Test war blind geworden. Ohne Regel 2 schlug er nicht mehr an, weil sich Änderungen und Beförderungen kaum noch überschnitten. Ohne Regel 8 ebenso wenig: Mit drei oder mehr Votern finden die übrigen eine Mehrheit, sobald alle wieder laufen, und der Stillstand aus Abbildung 4.6 hält nie für immer.
+ *Die dritte*, die heutige, wartet nicht, prüft nur die Zahl der Voter und hält einen bis fünf Mitglieder, damit sich auch der Leader von zwei Votern entfernt. Ohne Regel 2 verletzen jetzt 6 von 1000 Läufen die Sicherheit, ohne Regel 8 bleiben 127 stehen (@tab-mutationen).

Das Muster dahinter: Ein Test, der die schwierigen Zustände meidet, kann dort keine Fehler finden. Ob er sie findet, zeigt erst ein Fehler, den man absichtlich einbaut.

Mit den Seeds 1 bis 20 gab es pro Lauf 3 bis 20 Änderungen. In 18 der 20 Läufe wurde mindestens einmal der Leader entfernt, in 7 ein Knoten, der gerade abgestürzt war, und in 13 schrumpfte der Cluster zeitweise auf einen einzigen Server. Dass ein neuer Knoten über einen Snapshot aufholt, prüft ein eigener Test gezielt (@kap-mitglieder-tests).

*Am Ende* hält der Test die entfernten Knoten an, heilt beide Netze und startet die übrigen neu. Dann wartet er, bis Clients und Admin fertig sind, und hält die zuletzt entfernten an. Schließlich verlangt er `configured`: Alle haben aufgeholt, und die Konfiguration des Leaders ist genau `voters(members)`. Jedes verlangte Mitglied ist also da, kein anderes, und jeder neue Knoten wurde befördert. Dazu prüft er gleiche Zustandsmaschinen, die Linearisierbarkeit und dass mindestens so viele Konfigurationen committed wurden, wie er Änderungen verlangt hat.

#achtung[In der ersten Fassung scheiterte dieser Test bei der Hälfte der Seeds mit `invalid_change`. Diese Seeds setzen `max_append_bytes` auf 100, damit Snapshots in vielen Stücken reisen. Ein Konfigurationseintrag muss aber in eine einzige Nachricht passen, sonst lehnt `propose_configuration` ihn ab (@kap-mitglieder-aendern). Jedes Mitglied kostet 13 Byte plus seine beiden Adressen, fünf Mitglieder mit Adressen wie `n12` samt Kopf des Eintrags also 112 Byte. Der Test hebt die Grenze deshalb auf mindestens 150 Byte; Snapshots gehen dann immer noch in mehreren Stücken. Mit den 1300 Byte des Servers und Adressen wie `127.0.0.1:7001` passen gut 30 Mitglieder in einen Eintrag (@kap-grenzen).]

=== Seeds und Wiederholung

Jeder Chaos-Test läuft standardmäßig mit den Seeds 1 bis 20 oder 1 bis 50. Zwei Umgebungsvariablen ändern das:

```sh
# einen Seed wiederholen, etwa nach einem Fehlschlag
HAMMURABI_SEED=17 ./build/Debug/tests/sim/sim_tests "[chaos]"
# viele Seeds: der lange Lauf aus Schritt 9.3
HAMMURABI_SEEDS=1000 ./build/Debug/tests/sim/sim_tests "[chaos]"
```

Schlägt ein Lauf fehl, nennt Catch2 den Seed und die Einstellungen, die aus ihm folgen (`CAPTURE`), dazu Rolle und Term jedes Knotens und die letzten 200 Ereignisse. Derselbe Seed wiederholt den Fehler genau, auch im Debugger. Der lange Lauf mit 1000 Seeds für jeden der vier Chaos-Tests, also 4000 Läufen, besteht in einem Debug-Build in gut neun Minuten.

Der Zufallsgenerator für das Chaos wird mit `seed ^ 0x9E3779B97F4A7C15` gestartet, nicht mit dem Seed selbst. Der Cluster leitet seine eigenen Generatoren schon aus dem Seed ab; mit demselben Startwert lieferte der Chaos-Generator dieselbe Zahlenfolge, und Fehler und Wahl-Timeouts hingen auf unerwünschte Weise zusammen. Die Einstellungen für Snapshots kommen aus einem dritten Generator. So behielt jeder Seed seine Fehler, als sie in Schritt 10.4 dazukamen.

=== Finden die Tests wirklich Fehler?

Ein Test, der nie fehlschlägt, beweist nichts; vielleicht prüft er nichts. Deshalb wurden sechs Fehler absichtlich eingebaut, und jeder fiel auf:

- *Vergessene Stimme* (@kap-sicherheit): Ein Knoten startet mit leerer Platte und stimmt im selben Term ein zweites Mal ab. Der Invariantenprüfer meldet zwei Leader in Term 5. Dieser Fall ist als Test dauerhaft im Repository.
- *Lesen ohne ReadIndex* (@kap-clients-readindex): Der Leader beantwortet `get` sofort aus seinem Zustand. Bei 2 von 40 Seeds liefert ein abgeschnittener alter Leader einen veralteten Wert, und der Linearisierbarkeitsprüfer schlägt an.
- *Ein Snapshot, den niemand einspielt* (@kap-snapshots-sim): Ignoriert die Replica `restore`, schlagen die beiden gezielten Snapshot-Tests bei jedem Seed fehl. Der Linearisierbarkeits-Test schlägt bei 5 von 20 Seeds an: Meist bekommt ein Client `malformed`, weil die Sessions der Server auseinanderlaufen, einmal ist die Historie nicht linearisierbar.
- *Ein Snapshot mit dem falschen Zustand*: Bekommt `compact` den Zustand von vor den eben angewendeten Einträgen, fallen dieselben beiden Tests bei jedem Seed durch und der Linearisierbarkeits-Test bei 6 von 20.
- *Ein Kompaktieren, das nach einem Absturz niemand beendet* (@kap-snapshots-platte): Ersetzt `load` das Log nicht selbst, wenn es nach einem Absturz zwischen den beiden Schritten von `save_snapshot` zu früh beginnt, verliert der Storage-Test für diesen Absturz den ersten Eintrag nach dem Neustart.
- *Ein Fehler im Decoder*: Der Fuzzer findet ihn in etwa einer Sekunde (siehe unten).

Für die Mitglieder wurde jede Regel einzeln abgeschaltet, mit `false &&` vor ihrer Bedingung. Geprüft haben die Unit-Tests und die gezielten Simulationstests mit dem Tag `[membership]` und 1000 Seeds des Chaos-Tests:

#figure(
  table(
    columns: (2.2fr, 0.9fr, 2fr, 2.4fr),
    table.header[Regel abgeschaltet][Unit-Tests][Simulation, gezielt][Chaos, 1000 Seeds],
    [2: eine Änderung auf einmal], [3 rot], [–], [7 rot: 6 verletzen die Sicherheit (State Machine Safety, Leader Completeness), 1 `invalid_change`],
    [3: erst ein Eintrag des eigenen Terms], [2 rot], [–], [–],
    [5: ein Leader führt bis zum Commit], [3 rot], [`a removed leader steps down …`], [–],
    [6: RequestVote ignorieren], [2 rot], [`a removed node that missed its removal …`], [–],
    [8: ein früherer Voter wirbt], [2 rot], [–], [127 stehen still, darunter die Seeds 8, 14 und 20],
  ),
  caption: [Welche Tests eine fehlende Regel finden. „–“ heißt: alles grün.],
) <tab-mutationen>

Jede Regel fällt also mindestens einem Test auf; der Chaos-Test allein fände zwei. Regel 3 verlangt eine genaue Folge von Ereignissen über zwei Leader hinweg, die der Zufall in 1000 Läufen nicht trifft; der Unit-Test stellt sie Nachricht für Nachricht nach (@kap-mitglieder-2015). Die Regeln 5 und 6 betreffen die Verfügbarkeit, und der Chaos-Test hält entfernte Knoten bei der nächsten Epoche ohnehin an. Bei Regel 2 schlägt übrigens nicht die Prüfung „ein Voter pro Änderung“ an: Jeder Schritt im Log unterscheidet sich weiterhin um einen Voter. Die Gefahr liegt in zwei offenen Schritten, die verschiedene Server verschieden weit mitgemacht haben, und sie zeigt sich erst an ihren Folgen.

== Integration

Die Integrationstests verwenden echte Sockets auf `localhost`. `test_cluster` startet mehrere echte Hosts mit je eigenem Datenverzeichnis, alle im selben `io_context` auf dem Thread des Tests. `run(io, task, timeout)` lässt eine Koroutine laufen, bis sie fertig ist, aber höchstens `timeout` lang; ein verlorenes Datagramm kann den Testlauf so nicht aufhängen. Beispiele:

- Drei Hosts wählen über UDP einen Leader; hält er an, übernimmt ein anderer.
- Ein Frame, der ein Gigabyte ankündigt, wird abgewiesen, bevor Speicher reserviert wird.
- Ein falscher Server beantwortet die Anmeldung mit Client-ID 7 und verschluckt alles andere. Der Client muss dann für ein `put` `outcome_unknown` melden und für ein `get` `unavailable` (@tab-client-fehler).
- Ein vierter Host ohne `--bootstrap` tritt einem laufenden Cluster bei, holt auf und wird Voter; danach wird Host 1 entfernt (@kap-mitglieder-tests). `add_host` legt einen solchen Host an.

== Fuzzing

Die Decoder sind der einzige Code, der Bytes von außen liest: Datagramme anderer Server, Frames von Clients, Einträge aus der Log-Datei. Ein *Fuzzer* füttert sie mit Millionen von Eingaben. Nur `decode_hard_state` fehlt: 22 Byte fester Länge mit CRC, die nur der Server selbst schreibt. libFuzzer misst dabei, welche Zweige eine Eingabe erreicht, und verändert bevorzugt die Eingaben, die neuen Code erreicht haben. So arbeitet er sich in die Tiefe der Decoder vor.

#auszug("fuzz/decode_fuzzer.cpp", "template<typename Decode, typename Encode>", bis: ("extern \"C\" int LLVMFuzzerTestOneInput(", "}"))

Zwei Dinge machen aus einer Eingabe einen Fund. Erstens die Sanitizer: AddressSanitizer bricht bei jedem Zugriff außerhalb eines Puffers ab, UndefinedBehaviorSanitizer bei undefiniertem Verhalten wie dem Überlauf einer vorzeichenbehafteten Zahl. Zweitens die Probe in `check_round_trip`: Was sich dekodieren lässt, muss beim Kodieren wieder genau dieselben Bytes ergeben. Sonst nähme der Decoder zwei Schreibweisen derselben Nachricht an oder überginge Bytes.

- Die Startmenge an Eingaben erzeugt `make_corpus`: eine gültige Kodierung jeder Nachrichtenart und zwei Snapshots der Zustandsmaschine, 27 Dateien.
- Mit `HAMMURABI_FUZZ` bekommen auch die Bibliotheken `-fsanitize=fuzzer-no-link`. Sonst sähe libFuzzer nur die Zweige der kleinen Fuzzer-Datei, nicht die in den Decodern, und könnte nicht steuern.
- 60 Sekunden ergaben lokal 2,7 Millionen Eingaben, etwa 45 000 pro Sekunde, ohne Absturz.
- Als Gegenprobe wurde ein Fehler eingebaut: Ein Wahrheitswert-Byte ungleich 1 galt als `false`. Nach etwa einer Sekunde fand der Fuzzer die vier Bytes `01 01 02 02`. Darin steht eine 2 für ein optionales Feld; sie wird zu „fehlt“ dekodiert und als 0 zurückkodiert, und die Probe schlägt fehl.

libFuzzer gibt es nur mit LLVM-Clang; GCC hat ihn nicht, und Apple-Clang liefert ihn nicht mit. Der Fuzzer läuft deshalb in einem eigenen CI-Job unter Linux.

== Werkzeuge und CI <kap-tests-ci>

- *Sanitizer.* Mit `-DHAMMURABI_SANITIZERS=address,undefined` laufen alle Tests und der Smoke-Test unter ASan und UBSan. `UBSAN_OPTIONS=halt_on_error=1` macht aus jedem Befund einen Fehlschlag.
- *clang-tidy* prüft beim Bauen, Warnungen gelten als Fehler. Jede Ausnahme (`NOLINT`) nennt ihren Grund.
- *clang-format* legt das Format fest; `scripts/check.sh` prüft es und baut und testet dann, alles in einem Befehl.

#figure(
  table(
    columns: (2.6fr, 3fr),
    table.header[Job][Besonderheit],
    [Ubuntu 24.04, GCC 14], [],
    [Ubuntu 24.04, Clang 19], [],
    [macOS, Apple-Clang], [],
    [Ubuntu 24.04, GCC 14], [ASan und UBSan],
    [Ubuntu 24.04, Clang 19], [clang-tidy],
    [Ubuntu 24.04, Clang 19, libFuzzer], [60 Sekunden Fuzzing; ein Fund wird als Artefakt gespeichert],
    [Ubuntu 24.04, Format], [clang-format über alle `.cpp`- und `.h`-Dateien],
  ),
  caption: [Die CI-Jobs in `.github/workflows/ci.yml`. Jeder der ersten fünf baut mit Warnungen als Fehlern, führt alle `ctest`-Tests aus und danach den Smoke-Test.],
) <tab-ci>

Zwei Betriebssysteme in der CI sind kein Selbstzweck. Ein Test von `frame_stream` hing nur unter Linux: Asio liest dort mit epoll, unter macOS mit kqueue, und nach dem Ende eines TCP-Stroms verhalten sich die beiden verschieden (@kap-netz). Zwei Compiler ebenso wenig: Ein Integrationstest der Mitglieder scheiterte nur mit GCC 14. GCC führte in `serve_client` ein `co_await` aus, dessen Zweig die Bedingung gar nicht gewählt hatte (@kap-netz-host).

#fragen(
  [Warum entscheidet das simulierte Netz alle Fehler beim Senden? Was wäre anders, wenn es eine Teilung erst beim Zustellen prüfte?],
  [Warum genügt es, Log Matching bis zum Anker zu prüfen?],
  [Warum darf G2 in @abb-suche nicht als erste Operation eingeordnet werden?],
  [Warum darf der Linearisierbarkeitsprüfer eine Operation mit unbekanntem Ausgang weglassen, eine mit bekanntem Ergebnis aber nicht?],
  [Was speichert das Gedächtnis der Suche, und warum reicht dieser Zustand aus?],
  [Ein Chaos-Test schlägt mit Seed 1234 fehl. Wie wiederholst du den Lauf, und was siehst du dir an?],
  [Warum prüft der Fuzzer, dass Dekodieren und erneutes Kodieren dieselben Bytes ergeben?],
  [Warum vergleicht der Invariantenprüfer die erste Konfiguration eines beigetretenen Knotens mit nichts? Und warum merkt er sie sich nicht als geprüft?],
  [Der simulierte Admin gibt nie auf, der echte Client schon. Warum darf der Admin das, und warum braucht der Chaos-Test es?],
  [Warum wartet der Chaos-Test nicht, bis ein neuer Knoten Voter ist, wie es ein vorsichtiger Betreiber täte? Was verlangt er trotzdem nie, und warum lässt er den Cluster bis auf einen Server schrumpfen?],
)
