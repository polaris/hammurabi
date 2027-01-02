#import "../vorlage.typ": *
#let host-cpp = "src/net/host.cpp"

= Netz, Host und Programme <kap-netz>

Dieses Kapitel beschreibt die äußere Schale: wie Server sich über UDP Nachrichten schicken, wie Clients über TCP mit ihnen sprechen, wie der Host alles auf einem Thread zusammenhält, wie der Client den Leader findet und Fehler meldet, und wie man das Ganze mit den beiden Programmen und den Skripten bedient. Alles hier steckt in `hammurabi_net`, der einzigen Bibliothek, die Asio kennt.

== Asio in Kürze

Asio ist eine Bibliothek für asynchrone Ein- und Ausgabe. Wer ihre Grundbegriffe kennt, kann den Code dieses Kapitels lesen:

- *`io_context`* ist die Ereignisschleife. `io_context::run()` läuft, bis keine Arbeit mehr da ist, und ruft dabei die Handler fertiger Operationen auf.
- *Asynchrone Operationen* wie `async_receive_from` oder `async_read` kehren sofort zurück. Ist die Operation fertig, ruft Asio einen *Completion Handler*. Was der Handler ist, bestimmt ein *Completion Token*.
- *Koroutinen.* Mit dem Token `asio::use_awaitable` wird aus der Operation etwas, worauf man mit `co_await` warten kann. Der Code liest sich dann wie gewöhnlicher, sequentieller Code, obwohl der Thread während des Wartens anderes erledigt.
- *`asio::as_tuple(use_awaitable)`* liefert Fehler als Wert, `auto [error, n] = co_await …`, statt sie als Exception zu werfen.
- *`co_spawn`* startet eine Koroutine; ihr Completion Handler erfährt, ob sie mit einer Exception endete.

== UDP zwischen den Servern

#entscheidung(
  [UDP für Raft, TCP für Clients],
  lage: [Server tauschen viele kleine Nachrichten aus; ein Client schickt eine Anfrage und wartet auf genau eine Antwort.],
  optionen: [Überall TCP; überall UDP mit eigener Zuverlässigkeit; UDP zwischen Servern, TCP für Clients.],
  wahl: [UDP zwischen Servern, TCP mit Längenpräfix für Clients.],
  grund: [Raft ist für ein Netz gebaut, das Nachrichten verliert, verdoppelt, verzögert und vertauscht (@tab-netzfehler). Eine eigene Zuverlässigkeitsschicht wäre überflüssig, und UDP braucht keine Verbindungen: ein Socket für alles. Clients dagegen wollen eine geordnete, zuverlässige Verbindung, und Werte könnten größer sein als ein Datagramm.],
  preis: [Ein Datagramm über der Paketgröße des Netzes wird fragmentiert und geht ganz verloren, wenn ein Fragment fehlt. Daher die Grenzen von 1400 Byte pro Datagramm und 1 KiB pro Befehl (@kap-log). Und UDP prüft keine Absender; hammurabi vergleicht nur die Adresse.],
)

`udp_transport` hat drei Aufgaben: senden, empfangen und schließen. Beim Senden muss der Puffer leben, bis die Operation fertig ist, also länger als die Funktion. Ein `shared_ptr` im Handler hält ihn so lange fest:

#auszug("src/net/udp_transport.cpp", "void udp_transport::send(const raft::envelope& env, const asio::ip::udp::endpoint& to) {")

Ein Sendefehler wird nur protokolliert. Für Raft ist er dasselbe wie eine verlorene Nachricht, und die wiederholt der nächste Heartbeat.

#auszug("src/net/udp_transport.cpp", "asio::awaitable<std::pair<raft::envelope, asio::ip::udp::endpoint>> udp_transport::receive() {")

Der Puffer fasst 65 507 Byte, die größte mögliche UDP-Nutzlast. So schneidet er nie ein Datagramm ab, und eines, das sich nicht dekodieren lässt, ist wirklich kaputt; es wird verworfen. Manche Fehler eines UDP-Sockets betreffen nur ein einzelnes früheres Paket, etwa eine ICMP-Meldung „Port nicht erreichbar“, weil ein anderer Server gerade nicht läuft. Diese überspringt `receive`. Jeder andere Fehler heißt, dass der Socket selbst kaputt ist; er wird geworfen und beendet den Server (@kap-architektur).

Die `receive_loop` des Hosts nimmt nur Datagramme an, die an diesen Knoten gerichtet sind. Ein Mitglied muss von der Adresse senden, die die Konfiguration für es nennt; die Adressen liest der Host aus der Konfiguration des Knotens, nicht von der Kommandozeile (@kap-mitglieder-host). Ein Server außerhalb der Konfiguration darf von überall senden, und der Host antwortet an seine Absenderadresse (`accept_from`, @kap-mitglieder-fremde). Das schützt vor falsch eingerichteten Mitgliedern, etwa einem Server aus einem anderen Cluster unter einer Id, die es hier auch gibt, nicht vor Angreifern.

== TCP für Clients: Frames

TCP liefert einen Strom von Bytes, keine Nachrichten. `frame_stream` setzt die Grenzen wieder ein: Jede Nachricht ist ein *Frame* aus einer `u32`-Länge und den Bytes.

#figure(
  feldbild((([Länge], 4), ([Anfrage oder Antwort], "n"))),
  caption: [Ein Frame. Die Länge ist höchstens 64 KiB.],
) <abb-frame>

#auszug("src/net/frame_stream.cpp", "asio::awaitable<std::expected<std::vector<std::byte>, frame_error>> frame_stream::read() {")

Die Länge wird geprüft, *bevor* Speicher reserviert wird: Ein Kopf, der ein Gigabyte ankündigt, kostet nichts. `async_read` ist erst fertig, wenn der Puffer voll ist oder ein Fehler auftritt; halbe Frames gibt es also nicht. Fehler kommen als Wert zurück (`frame_error::closed` oder `too_large`), denn ein Client, der auflegt, ist Alltag. `write` schickt Kopf und Nutzlast mit einem einzigen Aufruf, ohne sie erst in einen gemeinsamen Puffer zu kopieren.

Nach dem ersten Fehler fasst `read` den Socket nicht mehr an und liefert sofort `closed` (Zeilen #zeilen("src/net/frame_stream.cpp", "if (failed_) {")); die Lambda `fail` merkt sich den Fehler in `failed_`. Nach `too_large` steht der Rest des Frames noch im Strom, und ein weiteres Lesen hielte Nutzlast für einen Kopf. Nach dem Ende des Stroms käme ein zweites Lesen unter Linux nie zurück:

#achtung[Unter Linux benutzt Asio epoll _flankengesteuert_: Der Kernel meldet nur Änderungen, etwa „jetzt sind Daten da“. Liefert ein Lesen 0 Bytes, schließt Asio daraus, dass nichts mehr da ist, und versucht das nächste Lesen erst nach der nächsten Meldung. Hat die Gegenseite aufgelegt, kommt keine mehr. Unter macOS mit kqueue versucht Asio jedes Lesen zuerst sofort und bekommt wieder das Ende des Stroms. Aufgefallen ist das erst im ersten CI-Lauf unter Linux: Ein Test las nach einem abgeschnittenen Frame ein zweites Mal und hing dort. `serve_client` und der Client lesen nach einem Fehler nie weiter; im Betrieb hing also nichts.]

== Der Host im Detail <kap-netz-host>

@kap-architektur hat den Host als Ganzes gezeigt (@abb-host). Hier folgen die Einzelheiten.

=== Aufbau und Reihenfolge der Member

#auszug("include/hammurabi/net/host.h", "// Declared in this order on purpose", zeilen: 4)

C++ baut Member in der Reihenfolge ihrer Deklaration und zerstört sie in umgekehrter Reihenfolge. Die Replica hält einen Zeiger auf den Speicher; der Speicher muss also vor ihr entstehen und nach ihr verschwinden. Der Konstruktor lädt über die Replica Term, Stimme und Log und meldet, wenn `load` ein abgerissenes Ende abgeschnitten hat.

=== Der Takt

#auszug("src/net/host.cpp", "asio::awaitable<void> host::tick_loop() {")

`next += tick_duration` hält einen festen Takt: Ein Tick, der zu spät kommt, verschiebt nicht alle folgenden. Nach einer langen Pause aber, etwa einem Laptop im Ruhezustand, würde der Takt alle verpassten Ticks auf einmal nachholen. Für den Knoten sähe das aus wie eine lange Stille des Leaders, und er würde eine Wahl beginnen. Zeile #zeile(host-cpp, "next = std::max(next,") lässt deshalb verpasste Ticks fallen.

=== Eine eigene asynchrone Operation

`serve_client` muss auf die Antwort der Replica warten, die vielleicht viele Ticks später kommt. Dafür baut der Host mit `asio::async_initiate` eine eigene asynchrone Operation:

#auszug("src/net/host.cpp", "template<typename CompletionToken>", nach: "void host::spawn")

Die Lambda startet die Operation: Sie gibt der Anfrage eine `request_id`, übergibt sie der Replica und legt den Handler in `waiting_` ab. `std::visit` wählt dabei das passende `submit`, für eine Anfrage an den Speicher oder für eine Admin-Anfrage. `asio::any_completion_handler` verpackt den Handler typgelöscht, damit Handler verschiedener Herkunft in derselben `std::map` liegen können. Zuerst kommt `submit`, dann das Ablegen: Wirft `submit` wegen eines Plattenfehlers, bleibt kein Handler zurück, der nie aufgerufen würde. Das abschließende `flush()` liefert Antworten, die sofort feststehen, etwa „nicht Leader“.

#auszug("src/net/host.cpp", "asio::awaitable<void> host::serve_client(asio::ip::tcp::socket socket) {")

- *Zeilen #zeilen(host-cpp, "if (stopped_) {", nach: "asio::awaitable<void> host::serve_client("):* Nach jedem `co_await` prüft die Koroutine `stopped_`. Ein angehaltener Server antwortet nicht mehr, wie ein abgestürzter.
- *Zeilen #zeilen(host-cpp, "if (!frame) {"):* Ein zu großer Frame bekommt `too_large`, dann wird aufgelegt: Der Rest des Frames steht noch im Strom, und niemand liest ihn.
- *Zeilen #zeilen(host-cpp, "const auto request = kv::decode_request(*frame);", bis: ("} else {", "}")):* Eine Anfrage, die sich nicht dekodieren lässt, bekommt `malformed`, aber die Verbindung bleibt offen, denn der Frame drumherum war gültig. Eine Admin-Anfrage, die einen Server mit Adressen aufnehmen soll, die der Host nicht in seiner Schreibweise lesen kann, bekommt `invalid_change` (@kap-mitglieder-fremde). Alles andere geht an die Replica.

#achtung[Die Antwort wählen einfache `if`. Bis nach Schritt 11.4 stand dort ein verschachteltes `?:`, mit `co_await async_submit(…)` im letzten Zweig. GCC 14 führt dieses `co_await` aus, sobald die äußere Bedingung den inneren Ausdruck wählt, auch wenn der dann `invalid_change` wählt. So erreichte ein Mitglied mit Adressen, die der Host nicht lesen kann, doch die Replica und wurde committed, während der Client `invalid_change` hörte. Clang übersetzt den Ausdruck richtig; aufgefallen ist es erst in den GCC-Jobs der CI (@kap-tests-ci). Ein kleines Programm ohne Asio zeigt, wann GCC so handelt: nur bei der verschachtelten Form mit Klassentypen als Ergebnis, nicht bei einem einfachen `?:` und nicht bei `int`. Seitdem steht kein `co_await` in einem `?:`.]

=== `flush` und die Reentranz

#auszug("src/net/host.cpp", "void host::flush() {")

Vor dem Senden gleicht `follow_configuration` die Adressen mit der Konfiguration des Knotens ab (@kap-mitglieder-host); eine Nachricht an einen Server ohne Adresse fällt weg. Der wichtigste Satz dieser Funktion steht in Zeile #zeile(host-cpp, "asio::post(executor_,"): Der Handler wird *gepostet*, nicht aufgerufen. Riefe `flush` ihn direkt auf, liefe die Koroutine des Clients sofort weiter, mitten in der Schleife über `out.responses`. Sie schriebe die Antwort, läse den nächsten Frame und könnte über `async_submit` erneut `flush` aufrufen, während das äußere `flush` noch über `waiting_` läuft. `asio::post` stellt den Handler stattdessen in die Warteschlange des `io_context`; er läuft, nachdem `flush` fertig ist.

#figure(
  sequenz(
    (([`flush`], farbe.follower), ([Handler], farbe.client), ([`serve_client`], farbe.candidate)),
    (
      (bei: 0, text: [Schleife über die Antworten], farbe: farbe.follower),
      (von: 0, nach: 1, text: [direkt aufgerufen], farbe: farbe.fehler),
      (von: 1, nach: 2, text: [Koroutine läuft weiter], farbe: farbe.fehler),
      (bei: 2, text: [schreibt, liest nächsten Frame, `async_submit`], farbe: farbe.candidate),
      (von: 2, nach: 0, text: [`flush()` noch einmal], farbe: farbe.fehler),
      (bei: 0, text: [`waiting_` ändert sich unter der äußeren Schleife], farbe: farbe.fehler),
    ),
    breite: 3.6,
  ),
  caption: [Was passierte, wenn `flush` Handler direkt aufriefe. Mit `asio::post` läuft der Handler erst nach dem Ende von `flush`.],
) <abb-reentranz>

=== Anhalten

`stop()` schließt alle Sockets und bricht den Timer ab. Asio ruft dabei keinen Handler aus `close()` heraus auf; die wartenden Operationen enden später mit `operation_aborted`. Die Schleifen sehen dann `stopped_` und enden; Exceptions, die dabei entstehen, schluckt der Handler von `spawn`, weil `stopped_` gesetzt ist. Der Speicher bleibt, wie er ist, wie nach einem Absturz. Die Integrationstests nutzen das, um Server anzuhalten und neu zu starten.

== Der Client

`net::client` führt eine Operation aus, findet dabei den Leader und wiederholt, bis er eine Antwort hat oder die Zeit abgelaufen ist. Für die Admin-Anfragen hat er drei weitere Methoden, beschrieben in @kap-mitglieder-werkzeuge.

#auszug("src/net/client.cpp", "asio::awaitable<std::expected<kv::result, client_error>> client::execute(kv::operation op) {")

Ein Schreibzugriff meldet zuerst eine Session an und schickt dann die Anfrage mit Nummer 1, so oft wie nötig mit derselben Nummer. Ein `get` geht ohne Session. Das Ergebnis ist entweder ein `kv::result` oder einer von sechs Fehlern; die letzten beiden kommen nur bei Admin-Anfragen vor:

#figure(
  table(
    columns: (1.3fr, 3fr),
    table.header[Fehler][Bedeutung],
    [`unavailable`], [Kein Server hat rechtzeitig geantwortet, und die Operation hat *sicher nicht* gewirkt: Sie war ein `get`, oder die Anfrage ging nie vollständig hinaus, oder schon die Anmeldung scheiterte.],
    [`outcome_unknown`], [Kein Server hat rechtzeitig geantwortet, aber ein Schreibzugriff *könnte* gewirkt haben. Ebenso nach `session_expired` (@kap-clients).],
    [`too_large`], [Schlüssel und Werte sind zusammen größer als 1 KiB; nichts wurde ausgeführt.],
    [`protocol_error`], [Der Server verstand die Anfrage nicht, oder die Antwort ergab keinen Sinn; vermutlich verschiedene Versionen.],
    [`change_in_progress`], [Bis zum Ende der Frist lief noch eine andere Änderung der Mitglieder; diese wurde nicht ausgeführt.],
    [`invalid_change`], [Der Cluster lehnt die Änderung ab, jetzt und später: Kein Voter bliebe übrig, die Id gehört einem Mitglied mit anderen Adressen, oder eine Adresse ist ungültig.],
  ),
  caption: [Die Fehler des Clients. Der Unterschied zwischen den ersten beiden ist für den Aufrufer entscheidend: Nach `unavailable` darf er dieselbe Operation einfach noch einmal versuchen, nach `outcome_unknown` muss er erst nachsehen.],
) <tab-client-fehler>

Die Schleife über die Server steckt in `send`:

#auszug("src/net/client.cpp", "asio::awaitable<client::send_result> client::send(")

Jeder Versuch läuft als eigene Koroutine, gestartet mit `co_spawn` und dem Token `asio::cancel_after(timeout, …)`. So deckt *eine* Frist von 500 ms den ganzen Versuch ab: Verbindungsaufbau, Schreiben und Warten auf die Antwort. Läuft sie ab, bricht Asio genau die Operation ab, auf die der Versuch gerade wartet. Antwortet ein Follower mit einem Hinweis auf den Leader, geht der Client sofort dorthin; ohne Hinweis, etwa während einer Wahl, wartet er 50 ms und versucht den nächsten Server. Ein Server, der geantwortet hat, wird beim nächsten Mal zuerst gefragt.

#figure(
  {
  show raw: set text(size: 7pt)
  set text(size: 8.5pt)
  diagram(
    spacing: (8mm, 7mm),
    node-stroke: 0.6pt,
    node-corner-radius: 3pt,
    node((1, 0), [① nächster Server: der Leader,\ falls bekannt, sonst reihum], fill: hell(farbe.client), stroke: farbe.client, width: 50mm, name: <n>),
    node((0, 0), [Frist von 5 s vorbei:\ `unavailable` oder `outcome_unknown`], fill: hell(farbe.fehler), stroke: farbe.fehler, width: 48mm, name: <f>),
    node((1, 1), [② ein Versuch, höchstens 500 ms], fill: hell(farbe.netz), stroke: farbe.netz, width: 50mm, name: <v>),
    node((0, 2), [Ergebnis: fertig], fill: hell(farbe.disk), stroke: farbe.disk, width: 34mm, name: <a>),
    node((1, 2), [nicht Leader, mit Hinweis:\ sofort dorthin, weiter mit ①], fill: hell(farbe.follower), stroke: farbe.follower, width: 46mm, name: <h>),
    node((2, 2), [keine Antwort, kein Hinweis:\ 50 ms Pause, weiter mit ①], fill: hell(farbe.candidate), stroke: farbe.candidate, width: 46mm, name: <k>),
    edge(<n>, <f>, "-|>"),
    edge(<n>, <v>, "-|>"),
    edge(<v>, <a>, "-|>"),
    edge(<v>, <h>, "-|>"),
    edge(<v>, <k>, "-|>"),
  )
  },
  caption: [Wie der Client den Leader findet. Vor jedem Versuch prüft er, ob die Gesamtfrist abgelaufen ist.],
) <abb-client-ablauf>

`try_server` fängt eine einzige Exception: `operation_aborted`. Sie entsteht, wenn die Frist genau zwischen zwei Operationen abläuft; dann wirft das nächste `co_await`, statt eine Operation zu beginnen. Alle anderen Netzfehler kommen als Wert zurück.

== Die Programme

*`hammurabi-server`* startet einen Knoten. Beim ersten Start eines neuen Clusters bekommt jeder Server mit `--bootstrap` die Liste aller Mitglieder, sich selbst eingeschlossen:

```sh
hammurabi-server --id 1 --data-dir run/data/1 --bootstrap \
  --node 1=127.0.0.1:7001:8001 --node 2=127.0.0.1:7002:8002 --node 3=127.0.0.1:7003:8003
```

Eine `--node`-Angabe hat die Form `ID=HOST:RAFT_PORT:CLIENT_PORT`. Die eigene sagt, wo der Server lauscht; die übrigen zählen nur mit `--bootstrap`. Danach gilt die Konfiguration aus dem Datenverzeichnis, und ein Neustart braucht nur noch den eigenen Eintrag (@kap-mitglieder-start). `--tick-ms` ändert die Länge eines Ticks (Standard 10). `--snapshot-every` sagt, nach wie vielen angewendeten Einträgen der Server den nächsten Snapshot nimmt (Standard 10~000, 0 heißt nie; @kap-snapshots-server). `--verbose` schaltet Debug-Meldungen ein. `SIGINT` und `SIGTERM` halten den Server geordnet an. Jede Exception aus dem Host, etwa ein Plattenfehler oder ein belegter Port, landet in `main`, wird ausgegeben und beendet den Prozess mit Code 1.

*`hammurabi-cli`* führt eine Operation aus: `get KEY`, `put KEY VALUE`, `delete KEY` oder `cas KEY NEW` mit `--expect VALUE` oder `--expect-absent`. Dazu kommen die Admin-Befehle `add-node ID=HOST:RAFT_PORT:CLIENT_PORT`, `remove-node ID` und `members` (@kap-mitglieder-werkzeuge). `--servers` nennt die Client-Adressen (Standard: der Cluster von `cluster.sh`), `--timeout-ms` die Gesamtfrist. Der Exit-Code sagt Skripten, was geschah:

#figure(
  table(
    columns: (0.6fr, 3fr),
    table.header[Code][Bedeutung],
    [0], [ausgeführt; `get` druckt den Wert, `members` die Liste, die anderen „ok“],
    [1], [ausgeführt, aber die Antwort ist „nein“: Schlüssel nicht gefunden, oder `cas` passte nicht],
    [2], [nicht ausgeführt, oder niemand weiß es: kein Server antwortete, oder die Antwort ging verloren],
    [≥ 100], [Fehler in der Bedienung, gemeldet von CLI11, etwa 105 für einen ungültigen Wert (auch für Schlüssel und Werte über 1 KiB, die die Kommandozeile schon vor dem Senden ablehnt) und 106 für eine fehlende Option],
  ),
  caption: [Exit-Codes von `hammurabi-cli`.],
) <tab-exit>

== Skripte

`scripts/cluster.sh` betreibt einen lokalen Cluster, ein Prozess pro Knoten, mit Daten unter `run/data/<id>`. Welche Knoten dazugehören, steht in `run/nodes`:

#figure(
  table(
    columns: (1.4fr, 3fr),
    table.header[Befehl][Wirkung],
    [`start N`], [ein neuer Cluster aus den Knoten 1 bis N; Raft-Ports 7001 …, Client-Ports 8001 …; alle N sind die ersten Mitglieder (`--bootstrap`)],
    [`start`], [die Knoten des bestehenden Clusters wieder starten, auch nach `add` und `remove`],
    [`stop`], [alle Knoten mit `SIGTERM` anhalten],
    [`status`], [welche Knoten laufen, mit ihren Ports],
    [`kill ID`], [einen Knoten mit `SIGKILL` töten: ein Absturz],
    [`restart ID`], [ihn mit demselben Datenverzeichnis neu starten, ohne `--bootstrap`],
    [`add ID`], [Knoten ID ohne `--bootstrap` starten und mit `hammurabi-cli add-node` aufnehmen lassen; darf wiederholt werden],
    [`remove ID`], [Knoten ID mit `hammurabi-cli remove-node` entfernen, dann anhalten; sein Verzeichnis bleibt],
    [`servers`], [der Wert für `--servers` von `hammurabi-cli`],
    [`wipe`], [alles anhalten und `run/` löschen, nur für den ganzen Cluster],
  ),
  caption: [Die Befehle von `cluster.sh`. Das Verzeichnis eines einzelnen Knotens zu löschen, ist nicht vorgesehen: Er käme als neues Mitglied zurück, das seine Stimmen und sein Log vergessen hat.],
) <tab-cluster>

Umgebungsvariablen ändern Verzeichnis, Ports und Programme; `HAMMURABI_SNAPSHOT_EVERY` gibt allen Knoten `--snapshot-every` mit.

`scripts/smoke_test.sh` prüft das Zusammenspiel mit echten Prozessen und Signalen: drei Knoten starten; schreiben, lesen, `cas`; ein fehlender Schlüssel ergibt Code 1; den Leader töten und weiterschreiben; den alten Leader neu starten und einen anderen Knoten töten, sodass jede Mehrheit den neu gestarteten braucht; einen Follower töten und so lange schreiben, bis der Leader über dessen Log hinaus kompaktiert hat, sodass der Follower nach dem Neustart den Snapshot des Leaders braucht; Knoten 4 aufnehmen, der über den Snapshot des Leaders aufholt und Voter wird, und Knoten 1 entfernen; zuletzt den ganzen Cluster anhalten und neu starten, und alle Werte müssen noch da sein. Die Server nehmen dabei alle 5 Einträge einen Snapshot, also läuft der ganze Test mit Snapshots (@kap-snapshots-server).

#fragen(
  [Warum hält `udp_transport::send` die Bytes in einem `shared_ptr`, den der Handler kopiert?],
  [Welche Fehler eines UDP-Sockets überspringt `receive`, welche beenden den Server, und warum?],
  [Warum prüft `frame_stream::read` die Länge, bevor es den Puffer anlegt?],
  [Warum liefert `frame_stream::read` nach dem ersten Fehler sofort `closed`, ohne den Socket noch einmal zu lesen?],
  [Warum muss `storage_` in `host` vor `replica_` deklariert sein?],
  [Was würde passieren, wenn `tick_loop` nach einer Pause von zehn Sekunden alle verpassten Ticks nachholte?],
  [Warum wählt `serve_client` seine Antwort mit einfachen `if` und nicht mit einem verschachtelten `?:`?],
  [Warum postet `flush` die Handler? Beschreibe, was ohne `asio::post` passieren könnte.],
  [Wann meldet der Client `unavailable`, wann `outcome_unknown`? Was darf der Aufrufer jeweils tun?],
)
