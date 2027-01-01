#import "../vorlage.typ": *

= Überblick <kap-ueberblick>

hammurabi ist ein verteilter Schlüssel-Wert-Speicher. Drei oder fünf Server halten dieselben Daten, und ein Client kann jeden von ihnen ansprechen. Fällt ein Server aus oder gehen Nachrichten verloren, arbeiten die übrigen weiter, und kein bestätigter Schreibzugriff geht verloren. Damit sich die Server über die Daten einig bleiben, nutzt hammurabi den Konsensalgorithmus Raft @ongaro2014. Alles ist in C++23 geschrieben, ohne fremde Raft-Bibliothek: Algorithmus, Dateiformat, Netzprotokoll und Tests gehören zu diesem Repository.

Dieses Handbuch beschreibt das System so, dass man es vollständig erklären kann: den Algorithmus, das Design, die Architektur und den Code, und zu jeder wichtigen Entscheidung die Gründe. Es ist nach Themen gegliedert. Der Plan `docs/PLAN.md` folgt dagegen den Schritten, in denen das System entstanden ist, und hält fest, was sich beim Bauen geändert hat. Die geführte Tour `docs/TOUR.md` ist ein Lesepfad durch die Dateien. Man liest sie am besten im Editor neben dem Code.

== Was hammurabi kann

Eine kurze Sitzung zeigt das Versprechen. Drei Server starten, ein Wert wird geschrieben und per Compare-and-Swap geändert. Dann wird der Leader hart beendet, und der Wert ist trotzdem da:

```text
$ scripts/cluster.sh start 3
$ hammurabi-cli put city Babylon
ok
$ hammurabi-cli cas city --expect Babylon Ur
ok
$ scripts/cluster.sh kill 2          # angenommen, Knoten 2 war der Leader
$ hammurabi-cli get city             # nach wenigen hundert Millisekunden gibt es einen neuen
Ur
```

Das Versprechen heißt *Linearisierbarkeit*: Jede Operation wirkt so, als geschähe sie in einem Augenblick zwischen ihrem Start und ihrem Ende, auf einer einzigen Kopie der Daten. Hat ein Schreibzugriff einmal „ok“ geantwortet, sieht ihn jeder spätere Lesezugriff, gleich welche Server abstürzen und welche Nachrichten verloren gehen. Das gilt, solange eine Mehrheit der Server läuft und sich gegenseitig erreicht. Ohne Mehrheit antwortet hammurabi nicht mehr, gibt aber nie eine falsche Antwort.

=== Funktionen

- *Leader-Wahl und Log-Replikation* nach Raft @ongaro2014[§5]: zufällige Election Timeouts, ein leerer Eintrag (No-op) zu Beginn jeder Amtszeit, Bündelung von Einträgen unter einer Datagrammgrenze und schnelles Zurückgehen im Log.
- *Persistenz:* Term, Stimme, Snapshot und Log liegen mit `fsync` auf der Platte (unter macOS mit `F_FULLFSYNC`). Term, Stimme und Snapshot werden atomar ersetzt, jeder Log-Eintrag trägt eine CRC-32, halb geschriebene Einträge werden erkannt, und eine Sperrdatei verhindert zwei Server auf einem Verzeichnis.
- *Snapshots* nach dem Raft-Paper @ongaro2014[§7]: Jeder Server kompaktiert sein Log von Zeit zu Zeit. Einem Follower, der zu weit zurückliegt, schickt der Leader seinen Snapshot, in Stücken über UDP.
- *Client-Sessions* nach Ongaros Dissertation @ongaro2014diss[§6.3]: Jeder Schreibzugriff wird höchstens einmal ausgeführt, auch wenn der Client nach einer verlorenen Antwort wiederholt.
- *Linearisierbares Lesen mit ReadIndex* @ongaro2014diss[§6.4]: Ein Lesezugriff kostet eine Heartbeat-Runde, keinen Log-Eintrag.
- *Echtes Netz:* UDP zwischen den Servern, TCP mit Längenpräfix für Clients, Asio-Coroutinen auf einem Thread.
- *Ein ehrlicher Client:* Er findet den Leader, wiederholt sicher und meldet „Ausgang unbekannt“, statt zu raten, wenn die Antwort auf einen Schreibzugriff verloren geht.
- *Tests:* Unit-Tests, eine deterministische Simulation mit Fehlerinjektion und laufend geprüften Invarianten, ein Prüfer für Linearisierbarkeit, Integrationstests über echte Sockets, ein Smoke-Test mit echten Prozessen und ein Fuzzer für die Decoder der Nachrichten, Log-Einträge, Konfigurationen und Snapshots.

=== Umfang

#figure(
  table(
    columns: (1fr, 1fr),
    table.header[Enthalten][Nicht enthalten],
    [Leader-Wahl, Log-Replikation, Commit-Regeln], [Änderung der Mitglieder zur Laufzeit],
    [Persistenz von Term, Stimme, Snapshot und Log], [Pre-Vote, Check-Quorum, Leader-Leases],
    [Snapshots und InstallSnapshot in Stücken], [Authentifizierung, Verschlüsselung],
    [`get`, `put`, `delete`, `cas`], [Windows],
    [Sessions: jeder Schreibzugriff höchstens einmal], [],
    [Lesen mit ReadIndex], [],
  ),
  caption: [Was hammurabi umsetzt und was nicht. Die Grenzen und ihre Folgen beschreibt @kap-grenzen.],
) <tab-umfang>

== Das System im Bild

@abb-system zeigt einen Cluster aus drei Servern. Jeder Server ist ein Prozess `hammurabi-server`. Die Server sprechen über UDP miteinander, Clients über TCP. Das Kommandozeilenprogramm `hammurabi-cli` ist ein solcher Client: Es verbindet sich mit irgendeinem Server, wird bei Bedarf zum Leader weitergeleitet und beendet sich nach einer Operation.

#figure(
  diagram(
    spacing: (9mm, 7mm),
    node-stroke: 0.7pt,
    node-inset: 6pt,
    node-corner-radius: 3pt,
    edge-stroke: 0.8pt,
    node((1, 0), align(center)[*hammurabi-cli* \ #klein[ein Aufruf, eine Operation]], name: <cli>, width: 42mm,
      fill: hell(farbe.client), stroke: 0.7pt + farbe.client),
    node((1, 1.55), align(left)[
      #text(weight: "bold")[hammurabi-server, Knoten 1 (Leader)] \
      #klein[`host`: Asio, Sockets, Timer, Coroutinen] \
      #klein[#h(0.8em)└ `replica`: Raft-Knoten, Zustandsmaschine, wartende Anfragen] \
      #klein[#h(2.2em)├ `raft::node`: reine Logik, kein I/O] \
      #klein[#h(2.2em)└ `kv::state_machine`: die Daten] \
      #klein[`file_storage`: Term, Stimme, Snapshot und Log auf der Platte]
    ], name: <s1>, width: 96mm, fill: hell(farbe.leader), stroke: 0.7pt + farbe.leader),
    node((0, 3.1), align(center)[*Knoten 2* \ #klein[Follower]], name: <s2>, width: 30mm,
      fill: hell(farbe.follower), stroke: 0.7pt + farbe.follower),
    node((2, 3.1), align(center)[*Knoten 3* \ #klein[Follower]], name: <s3>, width: 30mm,
      fill: hell(farbe.follower), stroke: 0.7pt + farbe.follower),
    edge(<cli>, <s1>, "-|>", klein[TCP: Anfrage, Antwort], label-side: left),
    edge(<s1>, <s2>, "<|-|>", klein[UDP: Raft], label-side: right, stroke: 0.8pt + farbe.netz),
    edge(<s1>, <s3>, "<|-|>", klein[UDP: Raft], label-side: left, stroke: 0.8pt + farbe.netz),
    edge(<s2>, <s3>, "<|-|>", klein[UDP], stroke: 0.8pt + farbe.netz),
  ),
  caption: [Ein Cluster aus drei Servern. Jeder Server hat denselben Aufbau; welcher gerade Leader ist, entscheidet Raft.],
) <abb-system>

Innen besteht jeder Server aus Schichten. Ganz unten steht der Raft-Knoten `raft::node`. Er hat keine Sockets, keine Uhr und keine Threads; er bekommt Ereignisse und sagt, was zu tun ist. Darüber verbindet die `replica` den Knoten mit der Zustandsmaschine `kv::state_machine`, die die eigentlichen Daten hält. Der `host` ist die dünne Schale aus Asio, die Datagramme, Timer und TCP-Verbindungen in Aufrufe übersetzt. `file_storage` schreibt den Zustand, den Raft dauerhaft braucht, auf die Platte. @kap-architektur beschreibt diese Schichten und warum sie so geschnitten sind.

=== Ein Schreibzugriff von Anfang bis Ende

`hammurabi-cli put color blue` läuft so ab:

+ Die CLI verbindet sich über TCP mit einem Server und registriert eine Session (@kap-clients).
+ Ist der Server ein Follower, antwortet er „nicht Leader, versuche 127.0.0.1:8002“. Die CLI verbindet sich dorthin.
+ Der Leader hängt den Befehl an sein Log an und schreibt ihn auf die Platte. Dann schickt er den neuen Eintrag über UDP an die Follower.
+ Jeder Follower schreibt den Eintrag auf seine Platte und bestätigt.
+ Sobald eine *Mehrheit* den Eintrag gespeichert hat, der Leader eingeschlossen, ist er *committed*: Er kann nie mehr verloren gehen.
+ Jeder Server wendet committete Einträge in der Reihenfolge des Logs auf seine Daten an. Deshalb bleiben alle Kopien gleich.
+ Der Leader antwortet der CLI: `ok`.

Ein Lesezugriff braucht keinen Log-Eintrag. Der Leader vergewissert sich mit einer Heartbeat-Runde, dass er noch Leader ist, und antwortet aus seinen eigenen Daten (@kap-clients-readindex).

== Das Repository

#figure(
  table(
    columns: (auto, 1fr, auto),
    table.header[Verzeichnis][Inhalt][Zeilen],
    [`include/hammurabi/`, `src/`], [Die Bibliotheken, je ein Unterverzeichnis: `wire` (Bytes), `raft` (Kern), `kv` (Daten und Protokoll), `replica`, `storage` (Dateien), `net` (Asio)], [5267],
    [`apps/`], [Die Programme `hammurabi-server` und `hammurabi-cli`], [385],
    [`tests/unit/`], [Unit-Tests: 239 Testfälle], [6172],
    [`tests/sim/`], [Deterministische Simulation, Invarianten, Linearisierbarkeit, Mitgliederwechsel: 78 Testfälle], [3719],
    [`tests/integration/`], [Echte Sockets auf localhost: 18 Testfälle], [814],
    [`fuzz/`], [libFuzzer für die Decoder der Nachrichten, Log-Einträge, Konfigurationen und Snapshots], [215],
    [`scripts/`], [`check.sh` (Standardprüfung), `cluster.sh` (Cluster starten), `smoke_test.sh`], [],
    [`docs/`], [`PLAN.md` (Plan und Entscheidungen), `ARCHITECTURE.md`, `TOUR.md`, dieses Handbuch], [],
  ),
  caption: [Aufbau des Repositorys. Die Zeilen zählen Header und Quelltext, Stand Januar 2027.],
) <tab-repo>

Der Produktionscode umfasst damit gut 5600 Zeilen, die Tests sind mit knapp 11 000 Zeilen fast doppelt so groß. Das ist Absicht: Ein verteilter Algorithmus, der nur in den glücklichen Fällen getestet ist, ist nicht getestet (@kap-tests).

Gebaut wird mit CMake und Conan, getestet mit Catch2. `scripts/check.sh` prüft die Formatierung, baut alles und lässt alle 335 Tests laufen. Die README beschreibt die Befehle im Einzelnen.

== Wie dieses Handbuch aufgebaut ist

#figure(
  table(
    columns: (auto, 1fr),
    table.header[Kapitel][Inhalt],
    [#knr(<kap-grundlagen>)], [Das Problem: Replikation, Konsens, Mehrheiten, das Fehlermodell],
    [#knr(<kap-wahl>)–#knr(<kap-sicherheit>)], [Raft im Detail: Wahl, Log-Replikation, Sicherheit und Persistenz],
    [#knr(<kap-clients>)], [Clients: Sessions gegen doppelte Ausführung, linearisierbares Lesen],
    [#knr(<kap-architektur>)], [Architektur: Schichten, Sans-I/O, ein Thread, Fehlerbehandlung],
    [#knr(<kap-kern>)–#knr(<kap-netz>)], [Der Code: Raft-Kern, Replica und Formate, Persistenz, Netz und Programme],
    [#knr(<kap-tests>)], [Wie das alles getestet ist],
    [#knr(<kap-snapshots>)], [Snapshots: das Log begrenzen und Snapshots verschicken],
    [#knr(<kap-mitglieder>)], [Mitglieder: wer zum Cluster gehört, die Konfiguration im Log],
    [#knr(<kap-entscheidungen>)–#knr(<kap-grenzen>)], [Alle Entscheidungen auf einen Blick; Grenzen und Ausblick],
    [#knr(<kap-antworten>)], [Antworten auf die Verständnisfragen der Kapitel],
    [A–B], [Alle Formate byte-genau; Glossar],
  ),
  caption: [Lesepfad. Wer Raft schon kennt, kann nach @kap-grundlagen direkt mit @kap-clients weitermachen.],
)

Einige Konventionen gelten im ganzen Buch:

- *Code-Auszüge* sind nicht abgeschrieben. Das Handbuch liest sie beim Übersetzen aus den Quelldateien und zeigt die echten Zeilennummern. Was hier steht, steht so im Code.
- *Entscheidungen* stehen in Kästen mit Ausgangslage, Möglichkeiten, Wahl, Begründung und Preis. Jede Entscheidung hat einen Preis; er gehört dazu.
- *Abschnittsangaben* wie „§5.4.1“ beziehen sich auf die erweiterte Fassung des Raft-Papiers @ongaro2014, „Dissertation §6.4“ auf Ongaros Dissertation @ongaro2014diss. Abschnitte wie „section 5.7“ in Code-Kommentaren meinen `docs/PLAN.md`.
- Am Ende jedes Kapitels stehen *Verständnisfragen*. Die Antworten stehen in @kap-antworten. Wer mit den Fragen lernen will, versucht es am besten zuerst selbst.

#fragen(
  [Was genau verspricht hammurabi einem Client, und unter welcher Bedingung gilt das Versprechen?],
  [Warum antwortet ein Cluster, in dem nur noch einer von drei Servern läuft, gar nicht mehr, statt mit den Daten zu antworten, die dieser Server hat?],
  [Welche Schichten hat ein Server, und welche davon macht Ein- und Ausgabe?],
  [Ab wann ist ein Schreibzugriff „committed“, und warum darf der Leader erst dann „ok“ antworten?],
)
