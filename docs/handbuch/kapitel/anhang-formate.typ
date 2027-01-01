#import "../vorlage.typ": *

= Alle Formate <anh-formate>

Dieser Anhang beschreibt jedes Byte, das hammurabi verschickt oder speichert. Warum die Formate so aussehen, erklären die Kapitel #knr(<kap-replica>), #knr(<kap-persistenz>), #knr(<kap-snapshots>) und #knr(<kap-mitglieder>); hier steht nur, wie.

== Grundregeln

#figure(
  table(
    columns: (1.4fr, 4fr),
    table.header[Typ][Kodierung],
    [`u8`, `u32`, `u64`], [Ganze Zahlen ohne Vorzeichen mit 1, 4 oder 8 Byte, *big-endian*: das höchstwertige Byte zuerst.],
    [`bool`], [Ein Byte: 0 für falsch, 1 für wahr. Jeder andere Wert ist ein Fehler.],
    [`bytes`, `string`], [Länge als `u32`, dann die Bytes. Ein String ist eine Folge von Bytes; hammurabi prüft keine Zeichenkodierung.],
    [`opt string`], [Ein `bool`, ob ein Wert folgt; wenn ja, ein `string`.],
  ),
  caption: [Die Bausteine aller Formate (`wire::writer`, `wire::reader`). Ein Decoder lehnt eine Eingabe ab, wenn Bytes fehlen, ein Wert ungültig ist oder Bytes übrig bleiben.],
) <tab-bausteine>

== Raft-Nachrichten (UDP)

Jedes Datagramm ist genau eine Nachricht: ein Umschlag von 10 Byte, dann der Inhalt.

#let feldtabelle(..zeilen) = table(
  columns: (0.7fr, 0.7fr, 1.6fr, 3.4fr),
  table.header[Ab Byte][Länge][Feld][Inhalt],
  ..zeilen,
)

#figure(
  feldtabelle(
    [0], [1], [Version], [`u8`, immer 4. Version 2 brachte die Runde in AppendEntries und der Antwort (Schritt 8.1), Version 3 InstallSnapshot und seine Antwort (Schritt 10.3), Version 4 Konfigurationseinträge und die Konfiguration in der Nutzlast eines Snapshots (Schritt 11.1).],
    [1], [1], [Typ], [`u8`: 1 RequestVote, 2 RequestVote-Antwort, 3 AppendEntries, 4 AppendEntries-Antwort, 5 InstallSnapshot, 6 InstallSnapshot-Antwort],
    [2], [4], [`from`], [`u32`, die ID des Absenders],
    [6], [4], [`to`], [`u32`, die ID des Empfängers],
  ),
  caption: [Der Umschlag (`raft::envelope`).],
) <tab-fmt-umschlag>

#figure(
  feldtabelle(
    table.cell(colspan: 4, fill: hell(farbe.candidate))[*RequestVote* (Typ 1), 34 Byte],
    [10], [8], [`term`], [`u64`, der Term des Candidates],
    [18], [8], [`last_log_index`], [`u64`, Index seines letzten Eintrags],
    [26], [8], [`last_log_term`], [`u64`, Term seines letzten Eintrags],
    table.cell(colspan: 4, fill: hell(farbe.candidate))[*RequestVote-Antwort* (Typ 2), 19 Byte],
    [10], [8], [`term`], [`u64`],
    [18], [1], [`granted`], [`bool`],
    table.cell(colspan: 4, fill: hell(farbe.leader))[*AppendEntries* (Typ 3), 54 Byte plus Einträge],
    [10], [8], [`term`], [`u64`, der Term des Leaders],
    [18], [8], [`prev_log_index`], [`u64`],
    [26], [8], [`prev_log_term`], [`u64`],
    [34], [4], [Anzahl], [`u32`, Zahl der folgenden Einträge],
    [38], [–], [Einträge], [so viele Log-Einträge wie angekündigt (@tab-fmt-eintrag), zusammen höchstens 1300 Byte],
    [–], [8], [`leader_commit`], [`u64`],
    [–], [8], [`round`], [`u64`, die Heartbeat-Runde für ReadIndex],
    table.cell(colspan: 4, fill: hell(farbe.follower))[*AppendEntries-Antwort* (Typ 4), 43 Byte],
    [10], [8], [`term`], [`u64`],
    [18], [1], [`success`], [`bool`],
    [19], [8], [`match_index`], [`u64`, bei Erfolg: bis hierhin stimmt das Log überein],
    [27], [8], [`last_log_index`], [`u64`, letzter Index des Followers, für das schnelle Zurückgehen],
    [35], [8], [`round`], [`u64`, Echo der Runde aus der Anfrage],
    table.cell(colspan: 4, fill: hell(farbe.disk))[*InstallSnapshot* (Typ 5), 59 Byte plus ein Stück],
    [10], [8], [`term`], [`u64`, der Term des Leaders],
    [18], [8], [`last_index`], [`u64`, der Index des Snapshots],
    [26], [8], [`last_term`], [`u64`, der Term des Eintrags dort],
    [34], [8], [`offset`], [`u64`, wo das Stück in der Nutzlast beginnt],
    [42], [4 + n], [`data`], [`bytes`, das Stück der Nutzlast (@tab-fmt-snapshot-nutzlast), höchstens 1300 Byte],
    [–], [1], [`done`], [`bool`, das letzte Stück],
    [–], [4], [`crc`], [`u32`, CRC-32 der ganzen Nutzlast],
    [–], [8], [`round`], [`u64`, die Heartbeat-Runde für ReadIndex],
    table.cell(colspan: 4, fill: hell(farbe.follower))[*InstallSnapshot-Antwort* (Typ 6), 43 Byte],
    [10], [8], [`term`], [`u64`],
    [18], [8], [`last_index`], [`u64`, der Snapshot, den sie beantwortet],
    [26], [8], [`offset`], [`u64`, so viele Bytes hat der Follower; dort beginnt das nächste Stück],
    [34], [1], [`done`], [`bool`, installiert, oder nicht nötig],
    [35], [8], [`round`], [`u64`, Echo der Runde aus der Anfrage],
  ),
  caption: [Die sechs Raft-Nachrichten. Die Abstände zählen ab dem Anfang des Datagramms. Das größte Datagramm hat 59 + 1300 = 1359 Byte.],
) <tab-fmt-raft>

*Beispiel.* Knoten 1 bittet Knoten 2 in Term 3 um seine Stimme; sein letzter Eintrag hat Index 7 und Term 2. Das sind 34 Byte:

```
04 01 00 00 00 01 00 00 00 02    Version 4, Typ 1, from 1, to 2
00 00 00 00 00 00 00 03          term 3
00 00 00 00 00 00 00 07          last_log_index 7
00 00 00 00 00 00 00 02          last_log_term 2
```

== Log-Einträge und Befehle

#figure(
  feldtabelle(
    [0], [8], [`term`], [`u64`],
    [8], [1], [Art], [`u8`: 1 No-op, 2 Befehl, 3 Konfiguration],
    [9], [4 + n], [Daten], [`bytes`: bei einem Befehl seine Kodierung (@tab-fmt-befehl), bei einer Konfiguration deren Kodierung (@tab-fmt-konfiguration), bei einem No-op leer],
  ),
  caption: [Ein Log-Eintrag (`raft::log_entry`), mindestens 13 Byte. Weil ein Eintrag allein in ein AppendEntries passen muss, sind die Daten höchstens 1300 − 13 = 1287 Byte lang.],
) <tab-fmt-eintrag>

#figure(
  feldtabelle(
    [0], [8], [`client_id`], [`u64`, die Session; 0 ohne Session],
    [8], [8], [`sequence`], [`u64`, die Nummer in der Session; 0 ohne Session],
    [16], [–], [Operation], [siehe @tab-fmt-op],
  ),
  caption: [Ein Befehl im Log (`kv::command`). Er hat keine eigene Version; er ändert sich nur zusammen mit dem Server.],
) <tab-fmt-befehl>

#figure(
  table(
    columns: (0.6fr, 1.4fr, 4fr),
    table.header[Typ][Operation][Felder nach dem Typ-Byte],
    [1], [`get`], [`string` Schlüssel],
    [2], [`put`], [`string` Schlüssel, `string` Wert],
    [3], [`delete`], [`string` Schlüssel],
    [4], [`cas`], [`string` Schlüssel, `opt string` erwarteter Wert (fehlt: Schlüssel muss fehlen), `string` neuer Wert],
    [5], [`register`], [keine],
  ),
  caption: [Operationen: ein `u8` für den Typ, dann die Felder. Schlüssel und Werte einer Anfrage dürfen zusammen höchstens 1024 Byte haben.],
) <tab-fmt-op>

== Konfigurationen

#figure(
  feldtabelle(
    [0], [4], [Anzahl], [`u32`, Zahl der Mitglieder],
    [4], [–], [Mitglieder], [je `u32` Id (nicht 0), `string` Raft-Adresse, `string` Client-Adresse und `bool` Voter; aufsteigend nach Id, jede Id einmal],
  ),
  caption: [Eine Konfiguration (`raft::configuration`): 4 Byte und mindestens 13 je Mitglied. Sie sind die Daten eines Konfigurationseintrags und der Anfang der Nutzlast eines Snapshots. Zu jeder Konfiguration gibt es genau eine Kodierung (@kap-mitglieder-kern). Die Adressen haben die Form `HOST:PORT`; nur der Host liest sie.],
) <tab-fmt-konfiguration>

#figure(
  feldtabelle(
    [0], [$k$], [Konfiguration], [die Konfiguration am Index des Snapshots (@tab-fmt-konfiguration)],
    [$k$], [$n$], [Zustand], [der Zustand (@tab-fmt-zustand): alle Bytes danach],
  ),
  caption: [Die Nutzlast eines Snapshots, wie InstallSnapshot sie in Stücken überträgt. Die CRC-32 in jedem Stück gilt für die ganze Nutzlast (@kap-mitglieder-snapshots).],
) <tab-fmt-snapshot-nutzlast>

== Der Zustand der Zustandsmaschine

#figure(
  feldtabelle(
    [0], [1], [Version], [`u8`, immer 1],
    [1], [4], [Anzahl], [`u32`, Zahl der Schlüssel],
    [5], [–], [Schlüssel], [so viele Paare aus `string` Schlüssel und `string` Wert wie angekündigt, aufsteigend nach Schlüssel, jeder Schlüssel einmal],
    [–], [4], [Anzahl], [`u32`, Zahl der Sessions, höchstens `max_sessions`],
    [–], [–], [Sessions], [je `u64` Client-Id (nicht 0), `u64` letzte Nummer, `u64` letzte Nutzung (ein Log-Index), `u8` Status und `opt string` Wert der letzten Antwort; aufsteigend nach Client-Id],
  ),
  caption: [Der Zustand, den `state_machine::snapshot()` schreibt: die Daten eines Snapshots. Zu jedem Zustand gibt es genau eine Kodierung (@kap-snapshots-zustand).],
) <tab-fmt-zustand>

== Client-Protokoll (TCP)

Auf der TCP-Verbindung steht vor jeder Nachricht ihre Länge als `u32`, höchstens 65 536. Danach folgt eine Anfrage oder eine Antwort.

#figure(
  feldtabelle(
    table.cell(colspan: 4, fill: hell(farbe.client))[*Anfrage an den Speicher* (`kv::request`)],
    [0], [1], [Version], [`u8`, immer 2. Version 2 brachte die Art und die Admin-Anfragen (Schritt 11.3).],
    [1], [1], [Art], [`u8`, 1: Key-Value],
    [2], [8], [`client_id`], [`u64`, 0 ohne Session],
    [10], [8], [`sequence`], [`u64`, 0 ohne Session],
    [18], [–], [Operation], [siehe @tab-fmt-op],
    table.cell(colspan: 4, fill: hell(farbe.client))[*Admin-Anfrage* (`kv::admin_request`)],
    [0], [1], [Version], [`u8`, immer 2],
    [1], [1], [Art], [`u8`, 2: Admin],
    [2], [1], [Typ], [`u8`: 1 `add_member`, 2 `remove_member`, 3 `get_members`],
    [3], [–], [Felder], [`add_member`: `u32` Id, `string` Raft-Adresse, `string` Client-Adresse, beide `HOST:PORT` in der Schreibweise des Hosts (@kap-mitglieder-fremde). `remove_member`: `u32` Id. `get_members`: keine.],
    table.cell(colspan: 4, fill: hell(farbe.client))[*Antwort* (`kv::response`)],
    [0], [1], [Version], [`u8`, immer 2],
    [1], [1], [Art], [`u8`: 1 Ergebnis, 2 nicht Leader, 3 Ablehnung, 4 angemeldet, 5 Mitglieder],
    [2], [–], [Inhalt], [Ergebnis: `u8` Status (1 ok, 2 nicht gefunden, 3 `cas` gescheitert), dann `opt string` Wert. Nicht Leader: `opt string` Client-Adresse des Leaders. Ablehnung: `u8` Grund (1 zu groß, 2 fehlerhaft, 3 Session abgelaufen, 4 Änderung läuft, 5 ungültige Änderung). Angemeldet: `u64` Client-ID. Mitglieder: `u32` Anzahl, je Mitglied `u32` Id, `string` Raft-Adresse, `string` Client-Adresse und `bool` Voter, aufsteigend nach Id; zuletzt `bool`, ob der Eintrag der Konfiguration noch nicht committed ist.],
  ),
  caption: [Anfragen und Antworten. Ein gescheitertes `cas` liefert im Wert, was tatsächlich unter dem Schlüssel steht. Die Anzahl der Mitglieder prüft der Decoder gegen die Bytes, die folgen, bevor er Speicher reserviert: Jedes Mitglied braucht mindestens 13.],
) <tab-fmt-client>

*Beispiel.* Client 7 schickt als dritten Schreibzugriff seiner Session `put k v`. Auf der Leitung stehen 4 + 29 Byte:

```
00 00 00 1d                      Länge des Frames: 29
02                               Version 2
01                               Art: Key-Value
00 00 00 00 00 00 00 07          client_id 7
00 00 00 00 00 00 00 03          sequence 3
02                               put
00 00 00 01 6b                   Schlüssel "k"
00 00 00 01 76                   Wert "v"
```

Im Log steht derselbe Befehl ohne Version und Art, also mit 27 Byte, als Daten eines Eintrags der Art 2. Die Antwort „ok“ ohne Wert ist `02 01 01 00`: Version, Ergebnis, Status ok, kein Wert.

*Beispiel.* `hammurabi-cli remove-node 1` schickt 4 + 7 Byte, und `members` danach 4 + 3:

```
00 00 00 07  02 02 02  00 00 00 01      Version 2, Admin, remove_member, Id 1
00 00 00 03  02 02 03                   Version 2, Admin, get_members
```

Die Antwort auf `remove_member` ist „ok“ wie oben, `02 01 01 00`. Die Liste mit einem einzigen Mitglied 4, Raft-Adresse „r“ und Client-Adresse „c“, noch Learner und noch nicht committed, wäre `02 05 00 00 00 01 00 00 00 04 00 00 00 01 72 00 00 00 01 63 00 01`.

== Dateien

#figure(
  feldtabelle(
    [0], [4], [Kennung], [`u32` `0x484D4853`, die Buchstaben „HMHS“],
    [4], [1], [Version], [`u8`, immer 1],
    [5], [8], [`term`], [`u64`],
    [13], [1], [hat Stimme], [`bool`],
    [14], [4], [`voted_for`], [`u32`, 0 ohne Stimme],
    [18], [4], [CRC], [`u32`, CRC-32 der Bytes 0 bis 17],
  ),
  caption: [Die Datei `hard_state`, immer 22 Byte. Sie wird über `hard_state.tmp` atomar ersetzt (@kap-persistenz).],
) <tab-fmt-hard>

#figure(
  feldtabelle(
    [0], [4], [Kennung], [`u32` `0x484D534E`, die Buchstaben „HMSN“],
    [4], [1], [Version], [`u8`, immer 2. Version 2 brachte die Konfiguration (Schritt 11.1); Version 1 wird nicht mehr gelesen.],
    [5], [8], [`last_index`], [`u64`, der Index des letzten Eintrags, den der Snapshot ersetzt; 0 nur für die erste Konfiguration],
    [13], [8], [`last_term`], [`u64`, der Term dieses Eintrags; 0 bei Index 0],
    [21], [$k$], [Konfiguration], [die Konfiguration an diesem Index (@tab-fmt-konfiguration)],
    [21 + $k$], [$n$], [Daten], [der Zustand (@tab-fmt-zustand): alle Bytes bis zur Prüfsumme; bei Index 0 leer],
    [21 + $k$ + $n$], [4], [CRC], [`u32`, CRC-32 aller Bytes davor],
  ),
  caption: [Die Datei `snapshot`, 25 Byte plus Konfiguration und Zustand. Sie wird über `snapshot.tmp` atomar ersetzt. Sie fehlt nur bei einem Server, der ohne Bootstrap startet und noch nichts bekommen hat (@kap-snapshots-platte, @kap-mitglieder-start).],
) <tab-fmt-snapshot>

#figure(
  feldtabelle(
    [0], [4], [Kennung], [`u32` `0x484D4C47`, die Buchstaben „HMLG“],
    [4], [1], [Version], [`u8`, immer 1],
    [5], [8], [erster Index], [`u64`, der Index des ersten Datensatzes: 1 ohne Snapshot, sonst der Index hinter dem Snapshot],
    [13], [4], [CRC], [`u32`, CRC-32 der Bytes 0 bis 12],
  ),
  caption: [Der Kopf der Datei `log`, 17 Byte. Ein neuer Kopf entsteht nur mit einer neuen Datei, über `log.tmp`.],
) <tab-fmt-logkopf>

#figure(
  feldtabelle(
    [0], [4], [Länge], [`u32`, Länge des Eintrags],
    [4], [4], [CRC], [`u32`, CRC-32 des Eintrags],
    [8], [Länge], [Eintrag], [ein Log-Eintrag (@tab-fmt-eintrag)],
  ),
  caption: [Ein Datensatz der Datei `log`. Auf den Kopf folgt eine Folge solcher Datensätze; ein unvollständiger oder falscher am Ende wird beim Laden abgeschnitten.],
) <tab-fmt-log>

Die Prüfsumme ist das verbreitete CRC-32 mit dem Polynom `0x04C11DB7` in gespiegelter Form (`0xEDB88320`), Startwert und Abschluss `0xFFFFFFFF`, wie bei Ethernet und zlib. Die Datei `lock` hat keinen Inhalt; sie dient nur der Sperre mit `flock`. Eine übrig gebliebene `.tmp`-Datei stammt von einem Absturz vor ihrem `rename`. `load` beachtet sie nicht, und das nächste Ersetzen überschreibt sie.

== Grenzen

#figure(
  table(
    columns: (2.4fr, 1fr, 3fr),
    table.header[Grenze][Wert][Grund],
    [Einträge pro AppendEntries], [1300 Byte], [ein Datagramm ohne Fragmentierung],
    [größtes Raft-Datagramm], [1359 Byte], [59 Byte Kopf plus ein Stück eines Snapshots],
    [Daten eines Eintrags], [1287 Byte], [ein Eintrag allein muss passen],
    [Schlüssel und Werte einer Anfrage], [1024 Byte], [ein Befehl passt sicher in einen Eintrag],
    [Frame auf TCP], [65 536 Byte], [Schutz vor riesigen Längenangaben],
    [Empfangspuffer für UDP], [65 507 Byte], [die größte mögliche UDP-Nutzlast: nichts wird abgeschnitten],
    [Sessions], [10~000], [danach wird die am längsten unbenutzte verdrängt],
  ),
  caption: [Die festen Grenzen.],
) <tab-fmt-grenzen>
