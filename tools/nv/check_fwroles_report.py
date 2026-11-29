#!/usr/bin/env python3
"""Mechanically quote-check a FWROLES-style report against its boot logs.

A report that cites `log:line <row>` by hand drifts the moment a log is
re-cut.  This reads the report's citation table -- lines of the form

  | evidence/nv/<log> | <line> | <row text> |

strips the CR the serial capture keeps, and asserts the row text occurs on
that exact line of that file.  It also prints the count per log so a claim of
"one row per card" is checked, not asserted.

Usage: check_fwroles_report.py <report.md> [<report.md> ...]
Exit: 0 every citation matches, 1 a mismatch/missing file, 2 no citations.
"""

import re
import sys

CITE = re.compile(r"^\|\s*`?(evidence/[^`|\s]+)`?\s*\|\s*(\d+)\s*\|\s*`?(.+?)`?\s*\|\s*$")


def main(argv):
    if len(argv) < 2:
        sys.stderr.write("usage: check_fwroles_report.py <report.md> ...\n")
        return 2
    total = 0
    bad = 0
    per_log = {}
    for report in argv[1:]:
        try:
            text = open(report, encoding="utf-8").read().splitlines()
        except OSError as exc:
            sys.stderr.write("cannot read %s: %s\n" % (report, exc))
            return 1
        for lineno, line in enumerate(text, 1):
            m = CITE.match(line.strip())
            if not m:
                continue
            log, want_line, row = m.group(1), int(m.group(2)), m.group(3).strip()
            total += 1
            try:
                with open(log, "rb") as fh:
                    lines = fh.read().decode("utf-8", "replace").splitlines()
            except OSError as exc:
                print("MISSING %s:%d  %s" % (log, want_line, exc))
                bad += 1
                continue
            per_log[log] = per_log.get(log, 0) + 1
            if want_line < 1 or want_line > len(lines):
                print("OUT-OF-RANGE %s:%d (file has %d lines)" % (log, want_line, len(lines)))
                bad += 1
                continue
            got = lines[want_line - 1].replace("\r", "")
            if row not in got:
                print("DRIFT %s:%d\n  report: %s\n  log   : %s" % (log, want_line, row, got))
                bad += 1
    for log, n in sorted(per_log.items()):
        print("citations %-46s %3d" % (log, n))
    print("citations total=%d mismatched=%d" % (total, bad))
    if total == 0:
        sys.stderr.write("no citation rows found (expected | log | line | row |)\n")
        return 2
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
