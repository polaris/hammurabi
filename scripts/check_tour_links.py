#!/usr/bin/env python3
"""Checks the links in docs/TOUR.md: every linked file must exist, and every #Lx or #Lx-Ly range must lie inside
it. Prints the first line of each range, so a range that has drifted away from its function is easy to spot.

Usage: python3 scripts/check_tour_links.py [-q]   (-q: print only problems)
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
TOUR = ROOT / "docs" / "TOUR.md"
LINK = re.compile(r"\]\((?!https?:)([^)#\s]+)(?:#L(\d+)(?:-L(\d+))?)?\)")


def main() -> int:
    quiet = "-q" in sys.argv[1:]
    problems = 0
    for number, line in enumerate(TOUR.read_text(encoding="utf-8").splitlines(), start=1):
        for target, first, last in LINK.findall(line):
            path = (TOUR.parent / target).resolve()
            where = f"TOUR.md:{number}: {target}"
            if not path.exists():
                print(f"{where}: missing")
                problems += 1
                continue
            if not first or path.is_dir():
                continue
            lines = path.read_text(encoding="utf-8").splitlines()
            a, b = int(first), int(last or first)
            if not 1 <= a <= b <= len(lines):
                print(f"{where}#L{a}-L{b}: outside the file ({len(lines)} lines)")
                problems += 1
            elif not quiet:
                print(f"{where}#L{a}-L{b}: {lines[a - 1].strip()[:80]}")
    print(f"{problems} problem(s)")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
