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
    [Das Log wächst ohne Ende und liegt ganz im Speicher.], [Speicherbedarf und Startzeit wachsen mit jeder Operation; jeder Start liest die ganze Datei.], [Snapshots],
    [Die Mitglieder stehen beim Start fest.], [Ein Server lässt sich nur ersetzen, indem man den Cluster anhält und neu konfiguriert.], [Mitgliedschafts-änderungen],
    [Höchstens 10 000 Sessions.], [Der Client mit der am längsten unbenutzten Session bekommt `session_expired`, also `outcome_unknown`.], [größere Grenze],
    [Höchstens 1 KiB pro Anfrage.], [Größere Werte werden abgewiesen, weil ein Eintrag in ein Datagramm passen muss.], [Raft über TCP],
    gruppe[Verfügbarkeit],
    [Ein zurückkehrender Server stört.], [Sein höherer Term setzt den Leader ab; eine unnötige Wahl folgt (@abb-stoerer).], [PreVote],
    [Ein isolierter Leader merkt nichts.], [Er nimmt weiter Anfragen an, die nie committet werden; ein Client merkt es erst, wenn sein Versuch abläuft.], [CheckQuorum],
    gruppe[Leistung],
    [Ein `fsync` pro Vorschlag.], [Der Leader schreibt jeden Befehl einzeln fest; die Platte begrenzt den Durchsatz.], [Group Commit],
    [Kein Pipelining.], [Jede AppendEntries beginnt bei `next_index`. Bis eine Antwort kommt, tragen alle Nachrichten an einen Follower dieselben Einträge: höchstens etwa 1300 Byte Neues pro Hin und Zurück.], [Pipelining],
    [Lesen braucht eine Bestätigung der Mehrheit.], [Jedes `get` wartet auf eine Nachrichtenrunde zu einer Mehrheit.], [Leases],
    gruppe[Sicherheit gegen Angriffe],
    [Keine Authentifizierung, keine Verschlüsselung.], [Wer Datagramme mit gefälschter Absenderadresse schicken kann, kann sich als Server ausgeben. Jeder Client darf alles lesen und schreiben.], [TLS, signierte Nachrichten],
    gruppe[Platte],
    [Bitfäule mitten im Log wird wie ein abgerissenes Ende behandelt.], [Bestätigte Einträge können auf einem Knoten verschwinden; das kann die Garantien verletzen (@kap-persistenz).], [beim Start anhalten],
    [Laufwerke, die bei `fsync` lügen.], [Dagegen hilft keine Software.], [verlässliche Hardware],
    gruppe[Tests],
    [Die Simulation verwendet `memory_storage`.], [Plattenfehler und abgerissene Enden prüfen nur Unit-Tests, nicht der Cluster unter Chaos.], [fehlerhafter Speicher in der Simulation],
    [Cluster mit gerader Knotenzahl.], [Die Simulation prüft 1, 3, 5 und 7 Knoten.], [Tests mit 2, 4 und 6],
    [Keine Messung der Testabdeckung.], [Welche Zweige die Simulation nie erreicht, ist unbekannt.], [`llvm-cov` in CI],
  ),
  caption: [Grenzen von hammurabi, nach Bereichen.],
) <tab-grenzen>

Keine dieser Grenzen ist ein Fehler im Sinne von @kap-sicherheit, bis auf eine: Bitfäule mitten im Log. Ein Knoten, der einen bestätigten Eintrag verliert, kann danach für einen Kandidaten stimmen, dem der Eintrag fehlt. Der Beweis für Leader Completeness setzt aber voraus, dass jeder Server der Commit-Mehrheit den Eintrag behält. hammurabi nimmt dieses Risiko bewusst in Kauf und dokumentiert es; die Abhilfe wäre einfach: beim Start anhalten, wenn mitten im Log ein Datensatz kaputt ist, wie etcd es tut.

== Ausblick

=== Snapshots

Ein *Snapshot* ist der Zustand der Zustandsmaschine nach einem bestimmten Index. Ist er sicher gespeichert, kann jeder Knoten alle Einträge bis zu diesem Index verwerfen @ongaro2014[§7].

#figure(
  cetz.canvas(length: 1cm, {
    import cetz.draw: *
    let b = 0.85
    let terme = (1, 1, 2, 3, 3, 3, 4, 4, 4)
    let zeile(y, ab) = {
      for (k, t) in terme.enumerate() {
        if k + 1 >= ab {
          rect((k * b, y), (k * b + b - 0.08, y + 0.5), fill: term-farbe(t), stroke: 0.5pt + luma(120))
          content((k * b + (b - 0.08) / 2, y + 0.25), text(size: 8pt, str(t)))
          content((k * b + (b - 0.08) / 2, y + 0.55), anchor: "south", text(size: 6.5pt, fill: luma(110), str(k + 1)))
        }
      }
    }
    content((-0.25, 0.25), anchor: "east", text(size: 8pt)[vorher])
    zeile(0, 1)
    content((-0.25, -1.05), anchor: "east", text(size: 8pt)[nachher])
    rect((0, -1.3), (6 * b - 0.08, -0.8), fill: hell(farbe.disk), stroke: 0.6pt + farbe.disk)
    content((3 * b - 0.04, -1.05), text(size: 7.5pt)[Snapshot: Zustand nach Index 6 (Term 3)])
    zeile(-1.3, 7)
  }),
  caption: [Ein Snapshot ersetzt die Einträge 1 bis 6. Er merkt sich Index und Term seines letzten Eintrags, damit die Konsistenzprüfung für Index 7 weiter funktioniert.],
) <abb-snapshot>

Das berührt mehr Stellen, als man denkt:

- *Index-Rechnung.* Heute liegt Index $i$ in `log_[i - 1]`. Mit einem Snapshot bis Index $s$ liegt er in `log_[i - s - 1]`, und `term_at(s)` muss den Term aus dem Snapshot liefern. Die Umrechnung steht an wenigen Stellen in `node.cpp`: in `term_at`, beim Kürzen des Logs und dort, wo Einträge zum Senden oder zum Ausgeben herausgeschnitten werden. Jede davon muss den Versatz kennen.
- *Eine neue Nachricht.* Braucht ein Follower Einträge, die der Leader schon verworfen hat, schickt der Leader `InstallSnapshot` mit dem ganzen Zustand.
- *Ein Format für den Zustand.* `kv::state_machine` muss sich kodieren lassen, die Sessions eingeschlossen; sonst wären Wiederholungen nach dem Laden nicht mehr sicher.
- *Speicher.* `storage` bekommt Funktionen zum Speichern und Laden eines Snapshots. Erst wenn der Snapshot sicher auf der Platte ist, darf `file_storage` den Anfang der Log-Datei verwerfen, etwa durch eine neue Datei und `rename`, wie beim `hard_state`.

=== Mitglieder ändern

Server hinzuzufügen oder zu entfernen ist gefährlich, weil zwei Konfigurationen sich überlappen: Während des Übergangs könnten eine alte und eine neue Mehrheit je einen Leader wählen. Raft löst das entweder mit *Joint Consensus*, bei dem eine Zwischenkonfiguration Mehrheiten in beiden verlangt @ongaro2014[§6], oder einfacher, indem man immer nur *einen* Server auf einmal ändert; dann überlappen sich alte und neue Mehrheit zwangsläufig @ongaro2014diss[§4]. In hammurabi würde die Konfiguration ein eigener Eintragstyp im Log, `majority()` rechnete mit der jeweils gültigen Konfiguration, und ein neuer Server holte erst als stiller Zuhörer auf, bevor er mitzählt.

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
  [Was ändert ein Snapshot an der Index-Rechnung des Logs? Warum muss er sich den Term seines letzten Eintrags merken?],
  [Wie verhindert PreVote die Störung aus @abb-stoerer, und warum ändert es nichts an der Sicherheit?],
  [Warum schickt ein Leader ohne Pipelining einem Follower pro Hin und Zurück höchstens etwa 1300 Byte neue Einträge?],
)
