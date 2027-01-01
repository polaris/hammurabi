#import "../vorlage.typ": *

= Architektur <kap-architektur>

Die Kapitel bis hier haben das Verfahren beschrieben. Ab hier geht es um den Code. Dieses Kapitel ist die Landkarte: Es zeigt, in welche Teile hammurabi zerfällt, wer wen kennt, wie eine Anfrage durch das System läuft und nach welchen Regeln Fehler, Zeit und Zufall behandelt werden. Die Kapitel 8 bis 11 gehen dann in die einzelnen Teile.

== Schichten

Der Code besteht aus sechs kleinen Bibliotheken und zwei Programmen. Jede Bibliothek ist ein eigenes CMake-Target und linkt nur, was sie benutzen darf (@abb-schichten).

#let schicht(name, was) = box(width: 100%, align(center)[
  #text(weight: "bold", size: 8.5pt, { show raw: set text(size: 8pt); name })\
  #text(size: 7pt, fill: luma(70), { show raw: set text(size: 6.6pt); was })
])

#figure(
  diagram(
    spacing: (6mm, 8mm),
    node-stroke: 0.6pt,
    node-corner-radius: 3pt,
    node((1, 0), schicht[`hammurabi-server`, `hammurabi-cli`][Programme, CLI11], fill: hell(farbe.client), stroke: farbe.client, width: 62mm, name: <apps>),
    node((1, 1), schicht[`hammurabi_net`][Asio: UDP, TCP-Frames, Host, Client], fill: hell(farbe.netz), stroke: farbe.netz, width: 62mm, name: <net>),
    node((0, 2), schicht[`hammurabi_storage`][`file_storage`: Term, Stimme, Snapshot, Log in Dateien], fill: hell(farbe.disk), stroke: farbe.disk, width: 50mm, name: <storage>),
    node((2, 2), schicht[`hammurabi_replica`][Knoten + Zustandsmaschine + wartende Anfragen], fill: hell(farbe.leader), stroke: farbe.leader, width: 50mm, name: <replica>),
    node((0, 3), schicht[`hammurabi_raft`][`raft::node`, Nachrichten, Codec], fill: hell(farbe.candidate), stroke: farbe.candidate, width: 50mm, name: <raft>),
    node((2, 3), schicht[`hammurabi_kv`][Zustandsmaschine, Befehle, Client-Protokoll], fill: hell(farbe.follower), stroke: farbe.follower, width: 50mm, name: <kv>),
    node((1, 4), schicht[`hammurabi_wire`][Bytes ↔ Zahlen und Strings, CRC-32], fill: hell(luma(120)), stroke: luma(120), width: 62mm, name: <wire>),
    edge(<apps>, <net>, "-|>"),
    edge(<net>, <storage>, "-|>"),
    edge(<net>, <replica>, "-|>"),
    edge(<storage>, <raft>, "-|>"),
    edge(<replica>, <raft>, "-|>"),
    edge(<replica>, <kv>, "-|>"),
    edge(<raft>, <wire>, "-|>"),
    edge(<kv>, <wire>, "-|>"),
  ),
  caption: [Die Bibliotheken. Ein Pfeil heißt „benutzt“; `hammurabi_storage` benutzt außerdem `hammurabi_wire` direkt. Unten liegt, was nichts kennt; oben, was alles zusammensteckt. Asio steht nur im Include-Pfad von `hammurabi_net`.],
) <abb-schichten>

#figure(
  table(
    columns: (1.2fr, 1.8fr, 1.8fr),
    table.header[Teil][kennt][kennt nicht],
    [`raft::node`], [Terms, Stimmen, das Log, Mehrheiten], [Sockets, Uhren, Dateien, Schlüssel und Werte],
    [`kv::state_machine`], [Schlüssel, Werte, Sessions], [Raft, das Netz],
    [`replica`], [welcher Client auf welchen Log-Index oder Lesezugriff wartet], [Sockets, Threads],
    [`storage::file_storage`], [Dateien, `fsync`, Prüfsummen], [Raft-Regeln],
    [`net::host`], [Sockets, Timer, Koroutinen], [jede Raft-Regel],
  ),
  caption: [Wer was weiß. Jede Zeile ist eine Grenze, an der sich Tests ansetzen lassen.],
) <tab-wissen>

Der Compiler hält einen Teil dieser Ordnung durch: Bindet der Raft-Kern aus Versehen einen Asio-Header ein, bricht der Build ab, denn Asio steht nicht in seinem Include-Pfad. Die eigenen Header aller Bibliotheken liegen dagegen gemeinsam unter `include/hammurabi/`. Dass `raft` nichts aus `kv` einbindet, fällt deshalb erst dem Linker auf, wenn eine Funktion fehlt, oder dem Review. Die Simulation baut ohne Asio und ohne Dateien; schon dass sie kompiliert, zeigt, dass Kern, Zustandsmaschine und Replica keine I/O enthalten.

#figure(
  table(
    columns: (1.6fr, 2.4fr),
    table.header[Verzeichnis][Inhalt],
    [`include/hammurabi/<bibliothek>/`], [öffentliche Header, eine Ebene pro Bibliothek],
    [`src/<bibliothek>/`], [Implementierung, eine `CMakeLists.txt` pro Bibliothek],
    [`apps/server/`, `apps/cli/`], [die beiden Programme, je eine `main.cpp`],
    [`tests/unit/`, `tests/sim/`, `tests/integration/`], [die drei Test-Suiten (@kap-tests)],
    [`fuzz/`], [der Fuzzer für die Decoder der Nachrichten, Log-Einträge und Snapshots],
    [`scripts/`], [`check.sh`, `cluster.sh`, `smoke_test.sh`],
    [`docs/`], [Plan, Architektur, dieses Handbuch, die Tour],
  ),
  caption: [Das Repository. Namespaces folgen den Bibliotheken: `hammurabi::wire`, `hammurabi::raft`, `hammurabi::kv` und so weiter.],
) <tab-verzeichnisse>

== Der Kern reagiert nur: Sans-I/O

Das Herz von hammurabi, `raft::node`, hat keine Sockets, keine Uhr, keine Threads und keine Dateien. Er kennt fünf Eingaben und eine Ausgabe:

#auszug("include/hammurabi/raft/node.h", "class node {", bis: "void compact(log_index up_to, std::vector<std::byte> state);")

Was der Knoten zu sagen hat, sammelt er in einem `output`, den der Aufrufer abholt:

#auszug("include/hammurabi/raft/node.h", "struct output {")

#figure(
  {
  show raw: set text(size: 7.4pt)
  diagram(
    spacing: (8mm, 4mm),
    node-stroke: 0.6pt,
    node-corner-radius: 3pt,
    node((0, 0), [`tick()`], fill: hell(farbe.netz), stroke: farbe.netz, width: 38mm, name: <t>),
    node((0, 1), [`receive(envelope)`], fill: hell(farbe.netz), stroke: farbe.netz, width: 38mm, name: <r>),
    node((0, 2), [`compact(index, bytes)`], fill: hell(farbe.disk), stroke: farbe.disk, width: 38mm, name: <c>),
    node((0, 3), [`propose(bytes)`], fill: hell(farbe.client), stroke: farbe.client, width: 38mm, name: <p>),
    node((0, 4), [`request_read(id)`], fill: hell(farbe.client), stroke: farbe.client, width: 38mm, name: <q>),
    node((1, 2), align(center)[*`raft::node`*\ #text(size: 7.5pt)[Terms, Stimmen, Log,\ Snapshot, Commit,\ Lese-Runden]], fill: hell(farbe.candidate), stroke: farbe.candidate, width: 34mm, height: 24mm, name: <n>),
    node((2, 2), align(left)[*`take_output()`*\ #text(size: 7.5pt)[`messages`: zu senden\ `restore`: neu aufsetzen\ `committed`: anzuwenden\ `reads_ready`: zu beantworten\ `reads_failed`: weiterzuleiten]], fill: hell(farbe.follower), stroke: farbe.follower, width: 42mm, name: <o>),
    node((1, 5.3), [`storage`: `save_hard_state`, `append`, `truncate`, `save_snapshot`], fill: hell(farbe.disk), stroke: farbe.disk, width: 70mm, name: <s>),
    edge(<t>, <n>, "-|>"),
    edge(<r>, <n>, "-|>"),
    edge(<p>, <n>, "-|>"),
    edge(<q>, <n>, "-|>"),
    edge(<c>, <n>, "-|>"),
    edge(<n>, <o>, "-|>"),
    edge(<n>, <s>, "-|>", [synchron, vor jeder Antwort], label-side: left),
  )
  },
  caption: [Der Sans-I/O-Kern. Eingaben kommen als Funktionsaufrufe, Ergebnisse gehen als Daten hinaus. Die einzige Wirkung nach außen, die der Knoten selbst ausführt, ist das Schreiben über die Speicherschnittstelle.],
) <abb-sansio>

Wer den Knoten antreibt, ist ihm gleich. Es gibt drei Treiber: die Unit-Tests, die jedes Ereignis einzeln aufrufen; die Simulation, die einen ganzen Cluster (meist drei oder fünf Knoten) mit einem erfundenen Netz und einer erfundenen Uhr verbindet; und den Host, der echte Sockets und einen echten Timer anschließt. Alle drei treiben denselben, unveränderten Kern.

#entscheidung(
  [Ein Raft-Kern ohne I/O],
  lage: [Der Code von 2019 verflocht Raft-Regeln, Threads, Sockets und Zeit. Für Raft gab es keinen einzigen Test. Jeder hätte echte Sockets öffnen und echte Zeit abwarten müssen, und sein Ausgang hätte vom Scheduling der Threads abgehangen.],
  optionen: [Ein Knoten mit eigenen Threads und Sockets; ein Knoten, dem man Schnittstellen für Netz und Uhr hereinreicht; ein Knoten, der nur auf Aufrufe reagiert und Ergebnisse als Daten zurückgibt.],
  wahl: [Der Knoten reagiert nur. Eingaben sind `tick`, `receive`, `propose`, `request_read` und `compact`, die Ausgabe holt `take_output` ab.],
  grund: [Ein Test bestimmt jedes einzelne Ereignis und seine Reihenfolge. Es gibt kein Schlafen, keine Ports und keine Zufälle durch Scheduling. Erst das macht die deterministische Simulation möglich: Tausende Fehlerfälle pro Sekunde, jeder aus einem Seed wiederholbar. etcd/raft und TigerBeetle sind genauso gebaut @etcdraft.],
  preis: [Jemand muss den Knoten antreiben. Der Host übernimmt das, und er muss die Ausgabe nach jedem Ereignis abholen. Vergisst er es, bleiben Nachrichten liegen.],
)

== Die Replica: Raft und Zustandsmaschine

Über dem Kern liegt die `replica`. Sie verbindet einen `raft::node` mit einer `kv::state_machine` und merkt sich, welcher Client auf welchen Log-Index (`pending_`) oder auf welchen Lesezugriff (`reads_`) wartet. Auch sie ist sans-I/O: Sie bekommt `tick`, `receive` und `submit(request_id, request)` und gibt über `take_output` Nachrichten, Antworten an Clients und die angewendeten Einträge zurück. Die `request_id` vergibt der Host; die Replica weiß nicht, dass dahinter eine TCP-Verbindung steht. Einzelheiten stehen in @kap-replica.

== Der Host: die I/O-Schale

Der Host (`net::host`) ist die dünne Schale um eine Replica. Er enthält keine einzige Raft-Regel, nur Leitungen:

- Ein Timer wird zu `tick()`, alle 10 ms.
- Ein UDP-Datagramm wird zu `receive()`.
- Ein TCP-Frame eines Clients wird zu `submit()`.
- Die Ausgabe wird zu UDP-Datagrammen und zu Antworten an wartende Clients.

Alles läuft auf einem Thread in einem `asio::io_context`, verteilt auf Koroutinen (@abb-host).

#figure(
  {
  show raw: set text(size: 7.4pt)
  diagram(
    spacing: (9mm, 5mm),
    node-stroke: 0.6pt,
    node-corner-radius: 3pt,
    node((0, 0), [Timer, 10 ms], fill: hell(farbe.netz), stroke: farbe.netz, width: 28mm, name: <timer>),
    node((0, 1), [UDP-Socket], fill: hell(farbe.netz), stroke: farbe.netz, width: 28mm, name: <udp>),
    node((0, 2), [TCP-Acceptor], fill: hell(farbe.netz), stroke: farbe.netz, width: 28mm, name: <tcp>),
    node((1, 0), [`tick_loop`], fill: hell(farbe.candidate), stroke: farbe.candidate, width: 26mm, name: <tl>),
    node((1, 1), [`receive_loop`], fill: hell(farbe.candidate), stroke: farbe.candidate, width: 26mm, name: <rl>),
    node((1, 2), [`accept_loop`], fill: hell(farbe.candidate), stroke: farbe.candidate, width: 26mm, name: <al>),
    node((1, 3), [`serve_client`, je Verbindung], fill: hell(farbe.candidate), stroke: farbe.candidate, width: 44mm, name: <sc>),
    node((2, 1.5), align(center)[*`replica`*\ #text(size: 7.5pt)[`tick`, `receive`, `submit`]], fill: hell(farbe.leader), stroke: farbe.leader, width: 28mm, height: 16mm, name: <rep>),
    node((3, 1.5), align(center)[*`flush()`*\ #text(size: 7.5pt)[`take_output()`]], fill: hell(farbe.follower), stroke: farbe.follower, width: 28mm, name: <fl>),
    node((3, 0), [UDP senden], fill: hell(farbe.netz), stroke: farbe.netz, width: 28mm, name: <send>),
    node((3, 3), [Handler posten], fill: hell(farbe.client), stroke: farbe.client, width: 28mm, name: <post>),
    edge(<timer>, <tl>, "-|>"),
    edge(<udp>, <rl>, "-|>"),
    edge(<tcp>, <al>, "-|>"),
    edge(<al>, <sc>, "-|>", [startet]),
    edge(<tl>, <rep>, "-|>"),
    edge(<rl>, <rep>, "-|>"),
    edge(<sc>, <rep>, "-|>", [`async_submit`], label-side: right),
    edge(<rep>, <fl>, "-|>"),
    edge(<fl>, <send>, "-|>"),
    edge(<fl>, <post>, "-|>"),
    edge(<post>, <sc>, "-|>", [Antwort], bend: 25deg),
  )
  },
  caption: [Die Koroutinen des Hosts. Nach jedem Ereignis ruft der Host `flush()`: Er holt die Ausgabe der Replica ab, schickt Datagramme und weckt wartende Clients.],
) <abb-host>

#entscheidung(
  [Ein Thread pro Server],
  lage: [Ein Server hat mehrere Dinge gleichzeitig zu tun: Timer, Datagramme, viele Client-Verbindungen.],
  optionen: [Ein Thread pro Aufgabe oder Verbindung mit Sperren um den gemeinsamen Zustand; ein Thread mit Koroutinen.],
  wahl: [Ein Thread, ein `asio::io_context`, Koroutinen für jede Aufgabe.],
  grund: [Es gibt keine Sperren und keine Data Races. Raft rechnet pro Nachricht sehr wenig; die Grenze ist die Platte (`fsync`), nicht die CPU.],
  preis: [Während eine Koroutine bei `co_await` wartet, läuft anderer Code und kann Zustand ändern, etwa die Rolle des Knotens. Nach jedem `co_await` muss der Code prüfen, ob das, was er vorher gelesen hat, noch gilt. ThreadSanitizer hätte nichts zu finden; die CI nutzt AddressSanitizer und UBSan.],
)

== Das Leben eines Schreibzugriffs

Was passiert bei `hammurabi-cli put color blue` in einem Cluster aus drei Servern? @abb-leben-schreiben zeigt den Ablauf; die Schritte danach nennen die Funktionen.

#figure(
  sequenz(
    (([CLI], farbe.client), ([Leader], farbe.leader), ([Follower 1], farbe.follower), ([Follower 2], farbe.follower)),
    (
      (von: 0, nach: 1, text: [`register`], farbe: farbe.client),
      (bei: 1, bis: 3, text: [wie unten: Eintrag 41 wird committed], farbe: farbe.netz),
      (von: 1, nach: 0, text: [Client-Id 41]),
      (von: 0, nach: 1, text: [(41, 1) `put color blue`], farbe: farbe.client),
      (bei: 1, text: [Eintrag 42, `fsync`], farbe: farbe.disk),
      (von: 1, nach: 2, text: [AppendEntries(42)], farbe: farbe.leader),
      (von: 1, nach: 3, text: [AppendEntries(42)], farbe: farbe.leader),
      (bei: 2, text: [`fsync`], farbe: farbe.disk),
      (von: 2, nach: 1, text: [ok bis 42]),
      (bei: 1, text: [Mehrheit: committed, angewendet], farbe: farbe.disk),
      (von: 1, nach: 0, text: [ok]),
      (von: 3, nach: 1, text: [ok bis 42]),
      (bei: 2, bis: 3, text: [nächstes AppendEntries: Commit-Index 42, anwenden], farbe: farbe.follower),
    ),
    breite: 3.1,
  ),
  caption: [Ein Schreibzugriff. Der Leader antwortet, sobald er und Follower 1 den Eintrag gespeichert haben; Follower 2 kommt später nach.],
) <abb-leben-schreiben>

+ *Client.* `net::client::execute` meldet zuerst eine Session an: eine `register`-Anfrage durch das Log, deren Antwort die Client-Id ist (@kap-clients). Dann schickt er `(client_id, 1, put color blue)` als TCP-Frame an irgendeinen Server.
+ *Umleitung.* Ist dieser Server Follower, antwortet die Replica `not_leader` mit der Client-Adresse des Leaders, und der Client geht sofort dorthin.
+ *Host.* `host::serve_client` liest den Frame und ruft `async_submit`. Das übergibt die Anfrage der Replica und hält die Koroutine an, bis die Antwort da ist.
+ *Replica und Knoten.* `replica::submit` prüft die Session-Regeln und die Größe, kodiert einen `kv::command` und ruft `node.propose`. Der Knoten hängt den Eintrag an, `file_storage` schreibt ihn und ruft `fsync`, dann gehen AppendEntries an die Follower.
+ *Follower.* Jeder Follower prüft in `handle(append_entries)`, ob sein Log bei `prev_log_index` passt, hängt an, ruft `fsync` und antwortet mit dem Index, bis zu dem er jetzt übereinstimmt.
+ *Commit.* Hat eine Mehrheit, der Leader eingeschlossen, einen Eintrag des aktuellen Terms, rückt der Commit-Index vor (`maybe_advance_commit`). `take_output()` gibt den Eintrag heraus; die Replica wendet ihn auf die Zustandsmaschine an, und die prüft die Session.
+ *Antwort.* Die Replica erzeugt `(request_id, Ergebnis)`. `host::flush` findet den wartenden Handler und *postet* ihn: Die Koroutine des Clients läuft erst weiter, wenn `flush()` fertig ist, nie mitten darin. Sie schreibt den Antwort-Frame.
+ *Follower wenden an*, sobald das nächste AppendEntries ihnen den neuen Commit-Index bringt.

Stürzt der Leader nach dem Commit, aber vor der Antwort ab, wartet der Client vergeblich und wiederholt `(client_id, sequence)` beim neuen Leader. Der Eintrag steht in dessen Log (Leader Completeness), also beantwortet die Session die Wiederholung, statt den Befehl noch einmal auszuführen.

== Das Leben eines Lesezugriffs

`hammurabi-cli get color` schickt ein `get` ohne Session. `replica::submit` ruft `node.request_read(id)` statt `propose`; geschrieben wird nichts. Der Leader bestätigt mit einer Heartbeat-Runde, dass er noch Leader ist, wartet, bis seine Zustandsmaschine den Read-Index erreicht hat, und `take_output` meldet den Lesezugriff in `reads_ready`. Die Replica antwortet aus `state_machine::read`. Der genaue Ablauf und seine Begründung stehen in @kap-clients-readindex, das Bild in @abb-readindex.

== Fehler

hammurabi unterscheidet vier Arten von Fehlern und behandelt jede mit einem eigenen Mittel:

#figure(
  table(
    columns: (1.6fr, 1.2fr, 2.2fr),
    table.header[Art][Mittel][Beispiele],
    [Erwarteter Fehler, den der Aufrufer behandeln muss], [`std::expected<T, E>`], [Bytes aus dem Netz dekodieren; `propose` auf einem Follower oder mit zu großem Befehl; `--node`-Optionen parsen],
    [Wert, der fehlen darf], [`std::optional<T>`], [`voted_for`, der Hinweis auf den Leader],
    [Nicht behebbarer Fehler], [Exception, gefangen in `main`, das sie ausgibt und den Server beendet], [Lese- oder Schreibfehler der Platte, fehlgeschlagenes `fsync`, ein Port, der schon belegt ist],
    [Programmierfehler, eine verletzte Invariante], [`assert`, aktiv in Debug-Builds, mit denen alle Tests laufen], [zwei Leader im selben Term in einem Knoten],
  ),
  caption: [Fehlerbehandlung. Was normal ist, steht in der Signatur; was das Weiterlaufen unsicher macht, beendet den Server.],
) <tab-fehler>

Eine Regel verdient besondere Aufmerksamkeit: *Fehler von Client-Verbindungen sind Werte, Plattenfehler sind Exceptions.* Ein Client, der auflegt, ist Alltag; `frame_stream` meldet das als `std::expected` oder `bool`, und `serve_client` beendet nur diese eine Verbindung. Ein fehlgeschlagenes `fsync` dagegen heißt: Niemand weiß, was auf der Platte steht. Weiterzumachen könnte die Versprechen aus @kap-sicherheit brechen. Deshalb fängt keine Koroutine Exceptions. `host::spawn` startet jede mit einem Handler, der sie weiterwirft; die Exception verlässt `io_context::run()`, und `main` beendet den Server:

#auszug("src/net/host.cpp", "void host::spawn(asio::awaitable<void> loop) {")

Würde man beides verwechseln, könnte ein auflegender Client den Server beenden oder, schlimmer, ein Plattenfehler wie ein auflegender Client übergangen werden. Dieselbe Strenge gilt für den UDP-Socket: Vorübergehende Fehler einzelner Datagramme überspringt `udp_transport`, ein kaputter Socket dagegen beendet den Server (@kap-netz).

== Zeit und Zufall

Damit die Simulation mit demselben Seed überall dasselbe tut, gelten drei Regeln:

- *Keine Verteilungen der Standardbibliothek.* `std::uniform_int_distribution` liefert in libstdc++ und libc++ für denselben Seed verschiedene Zahlen. Ein `lo + rng() % (hi - lo)` genügt; seine winzige Schiefe spielt keine Rolle.
- *Keine ungeordneten Container durchlaufen.* Die Reihenfolge von `std::unordered_map` hängt von der Bibliothek ab. hammurabi nutzt `std::map`, `std::set` und `std::vector`.
- *Keine echte Zeit und kein `std::random_device`* in `raft`, `kv`, `replica` und in der Simulation. Zeit kommt als `tick()`, Zufall aus einem `std::mt19937_64`, dessen Seed in der Konfiguration steht. Nur der Host liest `std::random_device`, einmal beim Start.

#fragen(
  [Welche Teile von hammurabi kennen Asio? Woran merkt man, wenn der Raft-Kern versehentlich einen Asio-Header einbindet?],
  [Nenne die vier Eingaben und die vier Teile der Ausgabe von `raft::node`. Welche Wirkung nach außen hat der Knoten selbst?],
  [Warum postet `host::flush` die Handler wartender Clients, statt sie direkt aufzurufen?],
  [Ein Client legt mitten in einer Anfrage auf. Ein anderes Mal schlägt `fsync` fehl. Was passiert jeweils, und warum werden die beiden Fälle so verschieden behandelt?],
  [Was muss Code nach einem `co_await` beachten, obwohl alles auf einem einzigen Thread läuft?],
  [Warum darf die Simulation keine `std::uniform_int_distribution` benutzen?],
)
