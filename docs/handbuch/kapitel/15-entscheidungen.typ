#import "../vorlage.typ": *

= Entscheidungen auf einen Blick <kap-entscheidungen>

Die Kapitel davor begründen jede Entscheidung dort, wo sie wirkt. Dieses Kapitel stellt sie nebeneinander, damit man sie in einem Gespräch schnell parat hat. Danach folgen die C++-Mittel, die hammurabi verwendet und bewusst nicht verwendet, und die Fehler des alten Codes von 2019, die der neue Entwurf ausschließt.

== Die Entscheidungen

#let gruppe(titel, spalten: 4) = table.cell(colspan: spalten, fill: hell(farbe.akzent), text(weight: "bold", titel))

#figure(
  table(
    columns: (2fr, 1.5fr, 3.4fr, 1.2fr),
    table.header[Frage][Gewählt][Weil][Mehr in],
    gruppe[Algorithmus],
    [Welcher Konsens-Algorithmus?], [Raft], [verständlich, vollständig beschrieben (Abbildung 2 des Papers) und erprobt], [@kap-grundlagen],
    [Wie misst der Kern Zeit?], [Ticks], [deterministisch, testbar; die echte Länge eines Ticks wählt der Host], [@kap-wahl],
    [Wie findet der Leader schnell die passende Stelle im Log?], [Hinweis in der Antwort], [ein Sprung bis hinter das Ende eines zu kurzen Follower-Logs statt eines Schritts pro fehlendem Eintrag], [@kap-log],
    [Wie kommen alte Einträge zum Commit?], [No-op zu Beginn jedes Terms], [Abbildung 8: Einträge alter Terms werden nur indirekt committet], [@kap-log],
    [Wie viel schickt eine AppendEntries-Nachricht?], [bis 1300 Byte Einträge], [passt in ein Datagramm ohne Fragmentierung], [@kap-log],
    [Wie werden Wiederholungen sicher?], [Sessions, angemeldet über das Log], [jede Nummer wirkt höchstens einmal; die Client-ID ist eindeutig, ohne Zufall], [@kap-clients],
    [Wie wird linearisierbar gelesen?], [ReadIndex], [kein Eintrag im Log, keine Annahme über Uhren], [@kap-clients-readindex],
    [Wer entscheidet, wann kompaktiert wird?], [die Replica, alle `snapshot_every` Einträge], [nur sie kennt den Zustand; der Kern bekommt ihn als Bytes und bleibt ohne Abhängigkeit von `kv`], [@kap-snapshots],
    [Wie kommt ein Snapshot zum Follower?], [in Stücken, im Raft-Kern über UDP], [die Simulation prüft verlorene, doppelte und vertauschte Stücke wie jede andere Nachricht], [@kap-snapshots-senden],
    [Woher kennt ein Server die Mitglieder?], [aus einer Konfiguration im Log, gültig ab dem Anhängen], [nach Neustart und Leaderwechsel gilt dieselbe Liste; ein abgeschnittener Eintrag nimmt seine Konfiguration mit], [@kap-mitglieder-idee],
    [Wie beginnt ein neuer Cluster?], [ausdrücklich mit `--bootstrap`, als Snapshot bei Index 0], [ein Server, der später dazukommt, denkt sich keine eigene Konfiguration aus; kein neues Dateiformat nötig], [@kap-mitglieder-start],
    [Wie ändern sich die Mitglieder?], [um einen Voter auf einmal, ohne Joint Consensus], [alte und neue Mehrheiten überschneiden sich von selbst; jede Änderung ist ein gewöhnlicher Eintrag], [@kap-mitglieder-aendern],
    [Wie kommt ein neuer Server dazu?], [als Learner; der Leader befördert ihn, sobald er aufgeholt hat], [ein leerer Voter hielte Commits auf], [@kap-mitglieder-befoerdern],
    [Was hält entfernte Server ab?], [RequestVote ignorieren, solange ein Leader lebt], [eine Bedingung an einer Stelle; der Leader schickt ihnen nichts mehr], [@kap-mitglieder-regel6],
    [Wer darf um Stimmen werben?], [jeder Voter, und ein früherer Voter, bis seine Entfernung committed ist], [vielleicht kann nur er gewählt werden; einen früheren Learner braucht keine Mehrheit], [@kap-mitglieder-regel8],
    [Wie ändert ein Betreiber die Mitglieder?], [Admin-Anfragen im Client-Protokoll, ohne Session], [jede nennt den Zustand, den sie will, also ändert eine Wiederholung nichts; Leader-Suche und Wiederholen kommen vom Client], [@kap-mitglieder-admin],
    [Wann ist eine Änderung fertig?], [wenn ihr Eintrag committed ist], [wie bei einem Befehl; Voter wird ein neuer Server danach von selbst], [@kap-mitglieder-replica],
    [Was fehlt bewusst?], [Joint Consensus, PreVote, Leadership Transfer], [für das Ziel nicht nötig; jedes wäre ein eigenes Projekt], [@kap-grenzen],
    gruppe[Architektur],
    [Wo steckt die Raft-Logik?], [Kern ohne I/O], [derselbe Code läuft im Host, im Unit-Test und in der Simulation], [@kap-architektur],
    [Wie werden Rollen dargestellt?], [`std::variant`], [jede Rolle hat genau ihre Daten; ein Wechsel ist eine Zuweisung, kein Objekt löscht sich selbst], [@kap-wahl],
    [Wie viele Threads?], [einer pro Server], [keine Locks, keine Data Races; die Last ist klein], [@kap-architektur],
    [Wie sind die Bibliotheken geschnitten?], [sechs Schichten], [nur `hammurabi_net` kennt Asio; jede Schicht hat ihre Tests], [@kap-architektur],
    [Wie werden Fehler gemeldet?], [`std::expected` und Exceptions], [erwartbare Fehler als Wert, nicht behebbare als Exception bis `main`], [@kap-architektur],
    gruppe[Daten und Netz],
    [Welches Format auf der Leitung?], [eigenes Binärformat], [klein, ohne Abhängigkeit, jedes Byte dokumentiert und gefuzzt], [@kap-replica],
    [Welche Transporte?], [UDP zwischen Servern, TCP für Clients], [Raft verträgt Verlust; Clients wollen eine geordnete Verbindung], [@kap-netz],
    [Woher kennt der Host die Adressen?], [aus der Konfiguration, als Text], [der Kern bleibt ohne Netzbegriffe; ein neuer Server bringt seine Adressen selbst mit], [@kap-mitglieder-host],
    [Wie hört ein neuer Server den Leader?], [der Host nimmt Datagramme von Fremden an und antwortet an ihre Absenderadresse], [dieselbe Regel wie im Kern; eine Liste auf der Kommandozeile wäre nach der nächsten Änderung veraltet], [@kap-mitglieder-fremde],
    [Wie wird der Zustand gespeichert?], [`hard_state` und `snapshot` atomar ersetzen, Log anhängen mit CRC], [ein Absturz hinterlässt nie einen halben Zustand; ein abgerissenes Ende wird erkannt], [@kap-persistenz],
    [Wie passt das Log nach einem Snapshot zur Platte?], [neue Log-Datei, die im Kopf ihren ersten Index nennt], [ein Absturz zwischen Snapshot und Log hinterlässt eine Überlappung, nie eine Lücke; `load` räumt sie auf], [@kap-snapshots-platte],
    [Was tun bei einem Plattenfehler?], [anhalten], [ein Knoten, der Geschriebenes vergessen haben könnte, gefährdet die Sicherheit], [@kap-persistenz],
    gruppe[Tests],
    [Wie werden seltene Abläufe getestet?], [deterministische Simulation], [jeder Lauf wiederholbar aus einem Seed], [@kap-tests],
    [Woran erkennt der Test Fehler?], [Invarianten und Linearisierbarkeit], [prüft die Eigenschaften selbst, nicht einzelne Abläufe], [@kap-tests],
    [Wie wird Eingabe von außen geprüft?], [libFuzzer mit Sanitizern], [findet Abstürze und mehrdeutige Kodierungen in Sekunden], [@kap-tests],
    [Wie prüft der Test Änderungen der Mitglieder?], [in jedem Log: aufeinanderfolgende Konfigurationen um höchstens einen Voter verschieden], [eine Konfiguration gilt ab dem Anhängen, also schon vor dem Commit; geprüfte Einträge merkt sich der Prüfer nach Index und Term], [@kap-tests],
    [Wann gibt der simulierte Admin auf?], [nie], [Admin-Anfragen sind idempotent, und der Chaos-Test braucht ein festes Ende, um die Konfiguration zu vergleichen], [@kap-tests-mitglieder],
    [Wie ändert der Chaos-Test die Mitglieder?], [wie ein ungeduldiger Betreiber: eins bis fünf Mitglieder, ohne auf Beförderungen zu warten, aber nie den letzten Voter], [Änderungen überschneiden sich mit Beförderungen (Regel 2), und mit zwei Votern fällt das Fehlen von Regel 8 auf], [@kap-tests-chaos-mitglieder],
  ),
  caption: [Die wichtigsten Entscheidungen. Die Begründungen in voller Länge stehen in den genannten Kapiteln, meist in einem Kasten „Entscheidung“.],
) <tab-entscheidungen>

Viele dieser Entscheidungen hängen zusammen. Der Kern ohne I/O ist nur nützlich, weil er Zeit in Ticks misst und seinen Zufall aus einem Seed zieht; erst zusammen ergeben sie die deterministische Simulation. Diese wiederum macht es bezahlbar, auf seltene Fehler zu testen, und erst das macht die Sicherheitsargumente aus @kap-sicherheit für den Code glaubwürdig, nicht nur für den Algorithmus.

== C++: was verwendet wird, und wo

hammurabi ist in C++23 geschrieben. Die Mittel unten sind die, die man im Code wirklich findet.

#figure(
  table(
    columns: (1.9fr, 2fr, 3.1fr),
    table.header[Mittel][Wo][Wozu],
    gruppe(spalten: 3)[C++23],
    [`std::expected<T, E>`], [Decoder, `propose`, `request_read`, Optionen, Frames], [Wert oder Fehler als Rückgabe; der Aufrufer muss nachsehen, und die Signatur zeigt, dass etwas schiefgehen kann.],
    [`std::byteswap`], [`wire::writer`, `wire::reader`], [Byte-Reihenfolge umdrehen, ohne Schieben von Hand.],
    [`std::to_underlying`], [Typ-Bytes der Nachrichten], [`enum class` in seine Zahl verwandeln, ohne `static_cast`, das bei einem geänderten Typ still falsch würde.],
    [`std::print`, `std::println`], [Log, Kommandozeile], [typsicheres Formatieren, zur Übersetzungszeit geprüft.],
    [`std::ranges::to`], [Commit-Berechnung, Stapel für AppendEntries, Mitgliederliste], [eine Range-Pipeline in einem Ausdruck in einen `std::vector` verwandeln.],
    [`std::views::zip`], [`node::take_output`], [Indizes und Einträge im Gleichschritt durchlaufen, ohne Zähler.],
    [`std::optional::and_then`], [`replica::to_response`], [aus dem Leader-Hinweis die Client-Adresse machen, ohne verschachteltes `if`; fehlt der Leader in der Konfiguration, bleibt sie leer.],
    [`std::unreachable`], [nur in Tests], [das Ende eines `switch` markieren, der jeden Fall behandelt.],
    gruppe(spalten: 3)[C++20],
    [Koroutinen], [`hammurabi_net`], [asynchroner Code, der sich sequentiell liest (@kap-netz).],
    [Konzepte], [`std::unsigned_integral` im Codec, `routable` in der Simulation], [Anforderungen an Vorlagen benennen; Fehlermeldungen werden lesbar.],
    [`std::span`, `std::bit_cast`, `std::endian`], [Codec, Dateien, UDP], [Sicht auf Bytes ohne Besitz; Bitmuster ohne undefiniertes Verhalten umdeuten.],
    [Designated Initializers], [überall], [`request_vote{.term = 3, .last_log_index = 7, …}`: Man sieht, welche Zahl welche ist.],
    [`operator==` mit `= default`], [Nachrichten, Zustandsmaschine], [Vergleich aller Felder, ohne ihn von Hand zu schreiben; die Tests vergleichen ganze Strukturen.],
    [`std::format`, `std::formatter`], [Ausgabe aller Typen], [Nachrichten und Einträge lesbar ausgeben, in Logs und Testmeldungen.],
    gruppe(spalten: 3)[C++17],
    [`std::variant`, `std::visit`], [Rollen, Nachrichten, Befehle, Antworten], [ein Wert aus einer festen Menge von Typen; der Compiler prüft, dass jeder Fall behandelt ist.],
    [`std::optional`], [`voted_for`, Leader-Hinweis, Werte], [„vielleicht ein Wert“ im Typ statt eines magischen Werts wie 0.],
    [`[[nodiscard]]`], [`propose`, Decoder, `take_output`], [ein ignoriertes Ergebnis wird zur Warnung.],
  ),
  caption: [C++-Mittel in hammurabi.],
) <tab-cpp>

#figure(
  table(
    columns: (2fr, 4fr),
    table.header[Nicht verwendet][Warum nicht],
    [Module, `import std;`], [Apple-Clang kann `import std;` nicht, und die Unterstützung in CMake ist noch experimentell.],
    [`std::generator`], [fehlt in libc++.],
    [`std::flat_map`], [braucht GCC 15; bei den Größen hier genügt `std::map`.],
    [`std::move_only_function`], [fehlt in der libc++ von Apple-Clang 17; wo ein nur verschiebbarer Rückruf nötig ist, nimmt der Host `asio::any_completion_handler`.],
    [Deducing `this`], [keine Stelle, an der es den Code einfacher machte.],
    [Eigene Typen für Term und Index], [erwogen; Aliase für `std::uint64_t` zusammen mit Designated Initializers verhindern die meisten Verwechslungen ohne zusätzliche Vorlagen.],
    [`std::uniform_int_distribution`], [liefert je nach Standardbibliothek andere Zahlen für denselben Seed; das bräche die Wiederholbarkeit (@kap-tests).],
    [`std::unordered_map` beim Durchlaufen], [die Reihenfolge hängt von der Standardbibliothek ab; `std::map` und `std::set` sind geordnet.],
  ),
  caption: [Bewusst nicht verwendet. Die ersten vier scheitern an den Mindestversionen der Compiler (GCC 14, Clang 19, Apple-Clang 17), die nächsten beiden am fehlenden Nutzen, die letzten beiden an den Regeln für Determinismus.],
) <tab-cpp-nicht>

*Stilregeln.* Namen sind `snake_case` wie in der Standardbibliothek, Member enden auf `_`. Es gilt die Rule of Zero: Außerhalb der Tests schreibt nur `storage::file`, das einen Dateideskriptor besitzt, Destruktor und Verschiebe-Operationen selbst (@kap-persistenz). `host` und `sim::cluster` verbieten Kopieren und Verschieben, weil ihre Replicas auf ihre Speicher zeigen, und die abstrakte Klasse `storage` hat einen virtuellen Destruktor. Das Format bestimmt clang-format, und CI lehnt unformatierten Code ab.

== Was der alte Code lehrt

hammurabi gab es schon 2019, und der damalige Stand ist als Tag `legacy-2019` erhalten. Von ihm blieben nur Werkzeuge: CMake-Optionen, Conan, clang-format, clang-tidy und CI. Der Code selbst wurde neu geschrieben, aber er ist wertvoll als Liste von Fehlern, die der neue Entwurf unmöglich machen soll:

#figure(
  table(
    columns: (3fr, 3fr),
    table.header[Fehler im Code von 2019][Wie der neue Entwurf ihn verhindert],
    [`set_state<follower>()` zerstört das aktuelle Rollenobjekt und liest danach dessen Member `server_`: Zugriff auf freigegebenen Speicher (`raft.cpp`, Zeile 282).], [Rollen sind Werte in einem `std::variant`, das dem Knoten gehört. Ein Wechsel weist einen neuen Wert zu; kein Objekt löscht sich selbst (@kap-wahl).],
    [Stimmen aus älteren Terms zählen mit, eine doppelte Antwort zählt doppelt (Zeile 310).], [Stimmen sind ein `std::set<node_id>`, und Antworten aus einem anderen Term werden übergangen.],
    [Die Mehrheit wird aus `peers_.size()` berechnet und ist bei gerader Clustergröße falsch (Zeile 328).], [Eine Funktion, `majority()` gleich Stimmberechtigte durch 2 plus 1, für jede Mehrheitsentscheidung. Die Simulation wählt Leader in Clustern mit 1, 3, 5 und 7 Knoten.],
    [Stimmen werden vergeben, ohne zu prüfen, ob das Log des Kandidaten aktuell genug ist.], [Die Regel aus Abschnitt 5.4.1 des Papers steht ausdrücklich im Code, mit tabellengetriebenen Tests (@kap-wahl).],
    [Die Index-Rechnung mischt einen Platzhalter an Index 0 mit Indizes ab 1; es wird außerhalb des Puffers gelesen.], [Eine Konvention: Index $i$ liegt in `log_[i - 1]`, und `term_at(0)` ist 0. Kleine Hilfsfunktionen erledigen die Rechnung (@kap-log).],
    [Antworten nennen keinen Absender; der Leader kann seine Follower nicht verfolgen.], [Jede Nachricht reist in einem Umschlag mit `from` und `to`.],
    [Raft-Logik ist mit Asio, echter Zeit, Zufallsgeräten, Dateien und `std::cout` verwoben.], [Der Kern ohne I/O ist ohne all das testbar (@kap-architektur).],
    [`connector::send` kopiert höchstens 1024 Byte, sendet aber `length` Byte: Lesen über das Pufferende hinaus.], [Der Codec baut Puffer genau passender Größe; Größen werden auf beiden Seiten geprüft; die Decoder werden gefuzzt.],
    [Die Zustandsdatei wird an Ort und Stelle überschrieben, Fehler werden verschluckt.], [Atomares Ersetzen über eine temporäre Datei, `fsync` und `rename`; ein I/O-Fehler hält den Server an (@kap-persistenz).],
    [Der Schlüssel-Wert-Speicher hält `std::any`, das sich nicht kodieren und darum nicht replizieren lässt.], [Schlüssel und Werte sind Strings; Befehle haben ein eigenes Format (@kap-replica).],
  ),
  caption: [Fehler des alten Codes und ihre Gegenmittel. Mit `git show legacy-2019:hammurabi/raft.cpp` lässt sich der alte Code ansehen.],
) <tab-alt>

Die meisten dieser Fehler haben eine gemeinsame Ursache: Der alte Code ließ sich nur als Ganzes ausführen, mit echtem Netz und echter Zeit. Fehler, die nur in seltenen Abläufen auftreten, blieben deshalb unentdeckt. Der neue Entwurf beginnt beim Gegenteil: zuerst testbar, dann vernetzt.

#fragen(
  [Welche drei Entscheidungen zusammen machen die deterministische Simulation möglich? Welche Regeln muss der Code dafür zusätzlich einhalten?],
  [Warum meldet hammurabi einen kaputten Frame als `std::expected`, einen Plattenfehler aber als Exception?],
  [Wie verhindert die Darstellung der Rollen als `std::variant` den Fehler aus Zeile 282 des alten Codes?],
  [Warum wäre `std::uniform_int_distribution` in der Simulation ein Fehler, obwohl es korrekte Zufallszahlen liefert?],
)
