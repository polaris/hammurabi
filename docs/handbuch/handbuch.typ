// Systemhandbuch: hammurabi, ein Raft-Key-Value-Speicher in C++23.
//
// Build from the repository root (the code excerpts are read from the source files):
//   typst compile --root . docs/handbuch/handbuch.typ
// While writing:
//   typst watch --root . docs/handbuch/handbuch.typ
//
// The guided tour through the code is docs/TOUR.md; the step-by-step plan with all decisions is docs/PLAN.md.

#import "vorlage.typ": *

#show: handbuch.with(
  titel: "hammurabi",
  untertitel: "Ein Raft-Key-Value-Speicher in C++23 · Systemhandbuch",
  autor: "Jan Deinhard",
  datum: "Dezember 2026",
)

#include "kapitel/01-ueberblick.typ"
#include "kapitel/02-grundlagen.typ"
#include "kapitel/03-raft-wahl.typ"
#include "kapitel/04-raft-log.typ"
#include "kapitel/05-raft-sicherheit.typ"
#include "kapitel/06-clients.typ"
#include "kapitel/07-architektur.typ"
#include "kapitel/08-kern.typ"
#include "kapitel/09-replica.typ"
#include "kapitel/10-persistenz.typ"
#include "kapitel/11-netz.typ"
#include "kapitel/12-tests.typ"
#include "kapitel/13-snapshots.typ"
#include "kapitel/14-mitglieder.typ"
#include "kapitel/15-entscheidungen.typ"
#include "kapitel/16-grenzen.typ"
#include "kapitel/17-antworten.typ"

// Appendices: "Anhang A", "A.1", …
#counter(heading).update(0)
#set heading(numbering: "A.1")
#show heading.where(level: 1): set heading(supplement: [Anhang])

#include "kapitel/anhang-formate.typ"
#include "kapitel/anhang-glossar.typ"

#bibliography("literatur.yml", title: [Literatur], style: "ieee")
