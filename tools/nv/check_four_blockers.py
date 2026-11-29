#!/usr/bin/env python3
"""Expand and quote-check docs/nv-gb202-four-blockers.md (card t_cbef8cb8).

    tools/nv/check_four_blockers.py expand   # fill {{ROW:<log>:<line>}} in place
    tools/nv/check_four_blockers.py check    # every quoted [NV...] row is in a log

Expansion is by line number on purpose: a row is byte-exact by construction, and a
missing or moved line fails loudly instead of producing a plausible-looking quote.
`check` then treats every line that starts with "[NV" in the document as a quote and
asserts it occurs verbatim in one of the four committed logs.
"""
import glob
import os
import re
import sys

DOC = os.path.join("docs", "nv-gb202-four-blockers.md")
LOGS = sorted(glob.glob(os.path.join("evidence", "nv", "fwroles-four5090*.log")))
PAT = re.compile(r"\{\{ROW:([A-Za-z0-9._-]+):(\d+)\}\}")


def read_lines(path):
    with open(path, "r", errors="replace") as fh:
        return [ln.rstrip("\r\n") for ln in fh]


def expand():
    text = open(DOC).read()
    missing = []

    def sub(m):
        name, num = m.group(1), int(m.group(2))
        path = os.path.join("evidence", "nv", name)
        if not os.path.exists(path):
            missing.append("%s (no such log)" % name)
            return m.group(0)
        lines = read_lines(path)
        if num < 1 or num > len(lines):
            missing.append("%s:%d (log has %d lines)" % (name, num, len(lines)))
            return m.group(0)
        row = lines[num - 1]
        if not (row.startswith("[") or row.startswith("PROV")):
            missing.append("%s:%d does not start with a row marker: %r"
                           % (name, num, row[:60]))
            return m.group(0)
        return row

    out = PAT.sub(sub, text)
    if missing:
        print("FAIL: %d placeholder(s) not resolvable" % len(missing))
        for m in missing:
            print("  " + m)
        return 1
    open(DOC, "w").write(out)
    print("expanded %d rows" % len(PAT.findall(text)))
    return 0


def check():
    quotes = [ln.strip() for ln in open(DOC).read().splitlines()
              if ln.strip().startswith("[NV")]
    if len(LOGS) < 4:
        print("FAIL: expected four evidence logs, found %d" % len(LOGS))
        return 1
    hay = {}
    for path in LOGS:
        with open(path, "r", errors="replace") as fh:
            hay[path] = set(ln.rstrip("\r\n") for ln in fh)
    bad = [q for q in quotes if not any(q in rows for rows in hay.values())]
    print("quote-check: %d rows quoted, %d found verbatim in %d logs"
          % (len(quotes), len(quotes) - len(bad), len(LOGS)))
    for q in bad:
        print("  NOT FOUND: " + q[:120])
    return 0 if not bad else 1


if __name__ == "__main__":
    what = sys.argv[1] if len(sys.argv) > 1 else "check"
    sys.exit(expand() if what == "expand" else check())
