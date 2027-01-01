// Layout and helpers of the handbook.
//
// Code excerpts and line numbers are read from the repository itself (see bereich below), so the handbook must be
// compiled with the repository as Typst's root:  typst compile --root . docs/handbuch/handbuch.typ

#import "@preview/fletcher:0.5.8" as fletcher: diagram, node, edge
#import "@preview/cetz:0.4.2"

// One colour per role or kind of thing, used in all diagrams.
#let farbe = (
  leader: rgb("#c05621"),    // the leader and everything it sends
  follower: rgb("#2b6cb0"),  // followers
  candidate: rgb("#805ad5"), // candidates and elections
  disk: rgb("#2f855a"),      // storage, fsync, files
  netz: rgb("#718096"),      // network, datagrams
  client: rgb("#b7791f"),    // clients and their requests
  fehler: rgb("#c53030"),    // violations, stale reads
  akzent: rgb("#1a365d"),    // headings
  hinter: rgb("#f4f6f8"),    // background of code and boxes
)

// Light fills for diagram nodes.
#let hell(c) = c.lighten(85%)

#let schrift-titel = ("Source Sans 3", "Helvetica Neue")

#let handbuch(titel: "", untertitel: "", autor: "", datum: "", body) = {
  set document(title: titel, author: autor)
  set text(font: "Libertinus Serif", size: 11pt, lang: "de", region: "DE")
  set par(justify: true, leading: 0.62em, spacing: 1.0em)
  set heading(numbering: "1.1")
  // References to chapters read "Kapitel 3", to sections "Abschnitt 3.2".
  show heading.where(level: 1): set heading(supplement: [Kapitel])

  show heading: set text(font: schrift-titel, fill: farbe.akzent, weight: "semibold")
  show heading.where(level: 1): it => {
    pagebreak(weak: true)
    v(1.3cm)
    if it.numbering != none {
      text(size: 13pt, fill: farbe.akzent.lighten(30%))[#it.supplement #counter(heading).display()]
      v(0.2cm)
    }
    text(size: 24pt, it.body)
    v(0.8cm)
  }
  show heading.where(level: 2): set text(size: 14pt)
  show heading.where(level: 2): set block(above: 1.6em, below: 0.8em)
  show heading.where(level: 3): set text(size: 11.5pt)

  show raw: set text(font: "DejaVu Sans Mono", size: 8.5pt)
  show raw.where(block: true): set text(size: 7.8pt)
  show raw.where(block: true): block.with(fill: farbe.hinter, inset: 7pt, radius: 3pt, width: 100%)

  set table(stroke: 0.5pt + luma(190), inset: (x: 6pt, y: 5pt), align: left)
  show table: set par(justify: false)
  show table: set text(size: 9.5pt)
  show table.cell.where(y: 0): set text(weight: "bold")
  show figure.caption: set text(size: 9.5pt)
  show figure: set block(breakable: false)
  // A long table may continue on the next page (its header row repeats there) instead of leaving a page empty.
  show figure.where(kind: table): set block(breakable: true)
  show figure: set par(justify: false)
  show link: set text(fill: farbe.follower.darken(20%))

  // Title page.
  set page(paper: "a4", margin: (x: 2.1cm, y: 2.5cm))
  align(center + horizon)[
    #text(font: schrift-titel, size: 34pt, fill: farbe.akzent, weight: "semibold", titel)
    #v(0.4cm)
    #text(font: schrift-titel, size: 15pt, fill: farbe.akzent.lighten(25%), untertitel)
    #v(2cm)
    #text(size: 12pt)[#autor \ #datum]
  ]
  pagebreak()

  set page(
    numbering: "1",
    header: context {
      let here-page = here().page()
      let starts = query(heading.where(level: 1)).filter(h => h.location().page() == here-page)
      if starts.len() == 0 {
        let before = query(heading.where(level: 1).before(here()))
        if before.len() > 0 {
          set text(size: 9pt, fill: luma(110), font: schrift-titel)
          [#titel #h(1fr) #before.last().body]
          v(-0.5em)
          line(length: 100%, stroke: 0.4pt + luma(190))
        }
      }
    },
  )
  counter(page).update(1)
  outline(title: [Inhalt], depth: 2, indent: auto)
  body
}

// Key point, highlighted.
#let merke(body) = block(
  fill: hell(farbe.follower),
  stroke: (left: 3pt + farbe.follower),
  inset: (x: 10pt, y: 8pt),
  width: 100%,
  breakable: false,
)[*Merke:* #body]

// A pitfall: something that looks right and is wrong.
#let achtung(body) = block(
  fill: hell(farbe.fehler),
  stroke: (left: 3pt + farbe.fehler),
  inset: (x: 10pt, y: 8pt),
  width: 100%,
  breakable: false,
)[*Vorsicht:* #body]

// Where a statement comes from: file, function, paper.
#let quelle(body) = block(above: 0.4em)[#text(size: 9pt, fill: luma(80))[Quelle: #body]]

// A design decision with its reasons and its price.
#let entscheidung(titel, lage: none, optionen: none, wahl: none, grund: none, preis: none) = {
  let zeilen = ()
  for (name, inhalt) in (
    ([Ausgangslage], lage),
    ([Möglichkeiten], optionen),
    ([Wahl], wahl),
    ([Begründung], grund),
    ([Preis], preis),
  ) {
    if inhalt != none {
      zeilen.push(strong(name))
      zeilen.push(inhalt)
    }
  }
  block(
    stroke: 0.6pt + farbe.akzent.lighten(40%),
    radius: 3pt,
    inset: 9pt,
    width: 100%,
    breakable: false,
  )[
    #text(font: schrift-titel, weight: "semibold", fill: farbe.akzent)[Entscheidung: #titel]
    #set text(size: 10pt)
    #set par(justify: false)
    #grid(columns: (2.6cm, 1fr), row-gutter: 0.6em, column-gutter: 0.6em, ..zeilen)
  ]
}

// Questions at the end of a chapter, with a pointer to the answers: the section <antworten-LABEL> in the chapter
// with the answers, where LABEL is this chapter's label. Labels, not numbers: a new chapter moves the numbers.
#let fragen(..items) = {
  heading(level: 2, numbering: none, outlined: false)[Verständnisfragen]
  enum(..items)
  context {
    let kapitel = query(selector(heading.where(level: 1)).before(here())).last()
    let ziel = label("antworten-" + str(kapitel.label))
    if query(ziel).len() > 0 {
      block(above: 0.8em, text(size: 9pt, fill: luma(80))[Antworten in #ref(ziel).])
    }
  }
}

// The number of the chapter with this label, for tables that point to chapters: #knr(<kap-wahl>) gives 3.
#let knr(ziel) = context str(counter(heading).at(query(ziel).first().location()).first())

// Small label inside diagrams.
#let klein(body) = text(size: 8pt, body)

// A path in the repository.
#let datei(pfad) = raw(pfad)

// The lines of a file of the repository.
#let lies(pfad) = read("/" + pfad).split("\n")

// Finds lines in a file of the repository by their text, not by their number, so excerpts and line references
// follow the code when it changes. Returns (lines, i, j): all lines of the file and the first and the last line
// found, as indices counted from 0.
//
//   von:    text in the first line (its first occurrence, after `nach` if given)
//   bis:    text in the last line, searched from the first line on; without it the range ends at the closing brace
//           on the indentation of the first line ("}" or "};"), so a function, struct or class comes out whole.
//           An array of markers is searched one after the other, each after the previous one; the marker "}" is the
//           closing brace of the block that starts on the previous one's line. ("struct b {", "}") ends a range
//           of several structs with the whole of struct b.
//   zeilen: alternatively, the number of lines
//
// A marker that is not found stops the build: the handbook never points to code that no longer exists.
#let bereich(pfad, von, bis: none, zeilen: none, nach: none) = {
  let alle = lies(pfad)
  let ab = 0
  if nach != none {
    let n = alle.position(z => z.contains(nach))
    assert(n != none, message: pfad + ": marker not found: " + nach)
    ab = n
  }
  let rest = alle.slice(ab)
  let i = rest.position(z => z.contains(von))
  assert(i != none, message: pfad + ": start not found: " + von)
  i += ab
  let j = i
  if zeilen != none {
    j = i + zeilen - 1
  } else if bis != none {
    let marken = if type(bis) == array { bis } else { (bis,) }
    let k = none
    for m in marken {
      if k != none and m == "}" {
        let einzug = alle.at(k).len() - alle.at(k).trim(at: start).len()
        let schluss = alle.at(k).slice(0, einzug)
        let d = alle.slice(k + 1).position(z => z == schluss + "}" or z == schluss + "};")
        assert(d != none, message: pfad + ": closing brace not found after: " + alle.at(k))
        k = k + 1 + d
      } else {
        let ab2 = if k == none { i } else { k + 1 }
        let d = alle.slice(ab2).position(z => z.contains(m))
        assert(d != none, message: pfad + ": end not found: " + m)
        k = ab2 + d
      }
    }
    j = k
  } else {
    let einzug = alle.at(i).len() - alle.at(i).trim(at: start).len()
    let schluss = alle.at(i).slice(0, einzug)
    let k = alle.slice(i + 1).position(z => z == schluss + "}" or z == schluss + "};")
    assert(k != none, message: pfad + ": closing brace not found after: " + von)
    j = i + 1 + k
  }
  (alle, i, j)
}

// Line numbers for the prose, found by the same markers as in bereich and counted from 1, as in the excerpts.
//
//   zeile:  the first line that contains `von`, such as a statement the text talks about
//   ende:   the last line of the range an excerpt would show, such as the closing brace of a function
//   zeilen: that whole range, as "first–last"
//
// Several functions in a row: #zeile(pfad, "the first one")–#ende(pfad, "the last one").
#let zeile(pfad, von, nach: none) = bereich(pfad, von, zeilen: 1, nach: nach).at(1) + 1

#let ende(pfad, von, bis: none, zeilen: none, nach: none) = {
  bereich(pfad, von, bis: bis, zeilen: zeilen, nach: nach).at(2) + 1
}

#let zeilen(pfad, von, bis: none, zeilen: none, nach: none) = {
  let (_, i, j) = bereich(pfad, von, bis: bis, zeilen: zeilen, nach: nach)
  if j > i { str(i + 1) + "–" + str(j + 1) } else { str(i + 1) }
}

// The number of lines in a file of the repository, as wc -l counts them: the newline at the end of the file does not
// start another line.
#let umfang(pfad) = {
  let alle = lies(pfad)
  if alle.last() == "" { alle.len() - 1 } else { alle.len() }
}

// A verbatim excerpt from a file of the repository, with its real line numbers. It shows the lines bereich finds.
#let auszug(pfad, von, bis: none, zeilen: none, nach: none, lang: "cpp") = {
  let (alle, i, j) = bereich(pfad, von, bis: bis, zeilen: zeilen, nach: nach)
  let erste = i + 1
  block(above: 0.9em, below: 0.25em, sticky: true, text(size: 8pt, fill: luma(90))[
    #raw(pfad), #if j > i [Zeilen #erste–#(j + 1)] else [Zeile #erste]
  ])
  // One grid row per line: number and code side by side, so a long line that wraps stays in the code column.
  // Each line is highlighted on its own, which is fine for code that uses // comments only.
  block(fill: farbe.hinter, inset: 7pt, radius: 3pt, width: 100%, {
    show raw: set text(font: "DejaVu Sans Mono", size: 7.4pt)
    set par(justify: false, leading: 0.45em)
    // A third, empty column holds unbreakable cells that span the first and the last three rows, so a page
    // break never leaves one or two lines of an excerpt on their own. Short excerpts stay together as a whole.
    let n = j - i + 1
    let zellen = ()
    for (k, zeile) in alle.slice(i, j + 1).enumerate() {
      zellen.push(align(right, text(font: "DejaVu Sans Mono", size: 7.4pt, fill: luma(150), str(erste + k))))
      zellen.push(if zeile.trim() == "" { box(height: 0.6em) } else { raw(zeile, lang: lang) })
      if n <= 6 {
        if k == 0 { zellen.push(grid.cell(rowspan: n, breakable: false, [])) }
      } else if k == 0 or k == n - 3 {
        zellen.push(grid.cell(rowspan: 3, breakable: false, []))
      } else if k > 2 and k < n - 3 {
        zellen.push([])
      }
    }
    grid(
      columns: (2.4em, 1fr, 0pt),
      column-gutter: (0.8em, 0pt),
      row-gutter: 0.42em,
      ..zellen,
    )
  })
}

// ---------------------------------------------------------------------------------------------------------------
// Diagram building blocks
// ---------------------------------------------------------------------------------------------------------------

// A sequence diagram: participants as columns with dashed lifelines, steps from top to bottom.
//   teilnehmer: array of content (or (content, colour) pairs)
//   schritte:   array of dictionaries, one per row:
//     (von: 0, nach: 2, text: [...], farbe: c)             a message; verloren: true ends it halfway with a cross
//     (bei: 1, text: [...], farbe: c)                     an action on one lifeline (a box), e.g. fsync
//     (bei: 1, bis: 2, text: [...], farbe: c)              a note spanning lifelines 1 to 2
//     (abstand: 0.5)                                      extra vertical space
#let sequenz(teilnehmer, schritte, breite: 3.0, zeile: 0.62) = cetz.canvas(length: 1cm, {
  import cetz.draw: *
  // Labels: small, and code in them smaller still.
  let lab(t) = text(size: 7.5pt, { show raw: set text(size: 6.8pt); t })
  let x(i) = i * breite
  // Row positions first, so the lifelines know where to end.
  let ys = ()
  let y = -0.15
  for s in schritte {
    y -= s.at("abstand", default: zeile)
    ys.push(y)
  }
  let unten = y - 0.4
  for (i, t) in teilnehmer.enumerate() {
    let (name, c) = if type(t) == array { t } else { (t, luma(90)) }
    line((x(i), 0), (x(i), unten), stroke: (paint: luma(170), dash: "dashed", thickness: 0.6pt))
    content((x(i), 0.12), anchor: "south", box(fill: c.lighten(85%), stroke: 0.6pt + c, inset: (x: 5pt, y: 3pt),
      radius: 2pt, text(size: 8.5pt, name)))
  }
  for (k, s) in schritte.enumerate() {
    let y = ys.at(k)
    let c = s.at("farbe", default: luma(40))
    if "von" in s {
      let (a, b) = (x(s.von), x(s.nach))
      if s.at("verloren", default: false) {
        let mitte = a + (b - a) * 0.55
        line((a, y), (mitte, y), stroke: (paint: c, thickness: 0.8pt, dash: "densely-dashed"))
        content((mitte, y), text(size: 9pt, fill: farbe.fehler, weight: "bold")[×])
        content(((a + mitte) / 2, y + 0.04), anchor: "south", lab(s.text))
      } else {
        line((a, y), (b, y), stroke: 0.8pt + c, mark: (end: ">", fill: c, scale: 0.8))
        content(((a + b) / 2, y + 0.04), anchor: "south", lab(s.text))
      }
    } else if "bis" in s {
      // A note spans the lifelines, and grows wider if its text needs more room.
      let (a, b) = (x(s.bei), x(s.bis))
      content(((a + b) / 2, y), context {
        let w = calc.max(measure(lab(s.text)).width + 10pt, (b - a + 0.7) * 1cm)
        box(width: w, fill: c.lighten(88%), stroke: 0.5pt + c, radius: 2pt, inset: (y: 3pt), align(center, lab(s.text)))
      })
    } else if "bei" in s {
      content((x(s.bei), y), box(fill: c.lighten(85%), stroke: 0.6pt + c, inset: (x: 4pt, y: 2.5pt), radius: 2pt,
        lab(s.text)))
    }
  }
})

// Fills for terms 1, 2, 3, … in log pictures.
#let term-farben = (
  rgb("#bee3f8"), rgb("#c6f6d5"), rgb("#fefcbf"), rgb("#fed7e2"), rgb("#e9d8fd"), rgb("#feebc8"), rgb("#b2f5ea"),
)
#let term-farbe(t) = term-farben.at(calc.rem(t - 1, term-farben.len()))

// Logs side by side, one row per node. An entry is a term (int), a dictionary (t: term, c: [command]) or none (a
// gap). commit: draws a line after that index; hervor: (row, index) pairs to outline in red.
#let logbild(zeilen, breite: 0.62, hoehe: 0.5, indizes: true, commit: none, hervor: (), links: 1.4) = cetz.canvas(
  length: 1cm,
  {
    import cetz.draw: *
    let laenge = calc.max(..zeilen.map(z => z.at(1).len()))
    let mit-befehl = zeilen.any(z => z.at(1).any(e => type(e) == dictionary))
    let h = if mit-befehl { hoehe + 0.32 } else { hoehe }
    if indizes {
      for i in range(laenge) {
        content((links + i * breite + breite / 2, 0.28), text(size: 7pt, fill: luma(110), str(i + 1)))
      }
    }
    for (r, (name, eintraege)) in zeilen.enumerate() {
      let y = -r * (h + 0.16)
      content((links - 0.15, y - h / 2), anchor: "east", text(size: 8pt, name))
      for (i, e) in eintraege.enumerate() {
        if e == none {
          // a highlighted gap: an entry that was deleted
          if hervor.contains((r, i + 1)) {
            let x0 = links + i * breite
            rect((x0, y), (x0 + breite, y - h), stroke: (paint: farbe.fehler, thickness: 1pt, dash: "dashed"))
          }
          continue
        }
        let (t, befehl) = if type(e) == dictionary { (e.t, e.at("c", default: none)) } else { (e, none) }
        let x0 = links + i * breite
        let rand = if hervor.contains((r, i + 1)) { 1.3pt + farbe.fehler } else { 0.5pt + luma(120) }
        rect((x0, y), (x0 + breite, y - h), fill: term-farbe(t), stroke: rand)
        if befehl == none {
          content((x0 + breite / 2, y - h / 2), text(size: 7.5pt, str(t)))
        } else {
          content((x0 + breite / 2, y - 0.2), text(size: 7.5pt, weight: "bold", str(t)))
          content((x0 + breite / 2, y - h + 0.2), text(size: 6.5pt, befehl))
        }
      }
    }
    if commit != none {
      let xc = links + commit * breite
      let unten = -(zeilen.len()) * (h + 0.16) + 0.1
      line((xc, 0.15), (xc, unten), stroke: (paint: farbe.disk, thickness: 1pt, dash: "dashed"))
      content((xc, unten - 0.05), anchor: "north", text(size: 7pt, fill: farbe.disk)[committed bis #commit])
    }
  },
)

// A byte layout: one box per field, width by size. felder: array of (name, size) where size is a number of bytes
// or a string for variable-length fields ("n").
#let feldbild(felder, einheit: 0.55cm, variabel: 2.6cm) = {
  let breite(g) = if type(g) == str { variabel } else { calc.max(g * einheit, 1.25cm) }
  box(grid(
    columns: felder.map(f => breite(f.at(1))),
    rows: (auto, 0.75cm),
    row-gutter: 2pt,
    ..felder.map(f => align(center + bottom, text(size: 7pt, fill: luma(90))[#f.at(1) B])),
    ..felder.map(f => box(width: 100%, height: 100%, fill: hell(farbe.netz), stroke: 0.6pt + luma(110),
      align(center + horizon, text(size: 7.5pt, f.at(0))))),
  ))
}

// Operations as time intervals, one row per client: (wer:, von:, bis:, text:, farbe:, punkte:, kreuze:).
#let zeitachse(ende, skala, zeilen, marken: ()) = cetz.canvas(length: 1cm, {
  import cetz.draw: *
  let x(t) = 2.4 + t * skala
  for (r, z) in zeilen.enumerate() {
    let y = -r * 0.75
    content((2.25, y), anchor: "east", text(size: 8pt, z.wer))
    let c = z.at("farbe", default: farbe.client)
    line((x(z.von), y), (x(z.bis), y), stroke: 2.2pt + c.lighten(40%))
    line((x(z.von), y - 0.12), (x(z.von), y + 0.12), stroke: 0.8pt + c)
    line((x(z.bis), y - 0.12), (x(z.bis), y + 0.12), stroke: 0.8pt + c)
    content(((x(z.von) + x(z.bis)) / 2, y + 0.08), anchor: "south",
      text(size: 7.5pt, { show raw: set text(size: 6.8pt); z.text }))
    for p in z.at("punkte", default: ()) {
      circle((x(p), y), radius: 0.07, fill: farbe.akzent, stroke: none)
    }
    for p in z.at("kreuze", default: ()) {
      content((x(p), y), text(size: 9pt, weight: "bold", fill: farbe.fehler)[×])
    }
  }
  let unten = -(zeilen.len() - 1) * 0.75 - 0.55
  line((x(0), unten), (x(ende) + 0.3, unten), stroke: 0.6pt + luma(120), mark: (end: ">", fill: luma(120), scale: 0.6))
  for t in marken {
    line((x(t), unten - 0.06), (x(t), unten + 0.06), stroke: 0.5pt + luma(120))
    content((x(t), unten - 0.1), anchor: "north", text(size: 6.5pt, fill: luma(100), str(t)))
  }
  content((x(ende) + 0.4, unten), anchor: "west", text(size: 7pt, fill: luma(100))[Tick])
})
