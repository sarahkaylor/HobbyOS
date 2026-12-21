#!/usr/bin/env python3
"""Progress-board helper for `games_progress.md` (T1.8 / F7).

Implements the claim/update protocol from `games_plan.md` §7.5 under an
exclusive file lock (`<board>.lock`), doing read-modify-write and appending to
the §5 Event Log.  `games_progress.md` stays plain readable markdown.

Usage
-----
  python3 tools/games/progress.py claim  --id 1169040 --owner L5-N2
  python3 tools/games/progress.py start  --id 1169040 --owner L5-N2
  python3 tools/games/progress.py update --id 1169040 --owner L5-N2 \
      --status IN_PROGRESS --evidence evidence/games/1169040/20261219T230000Z
  python3 tools/games/progress.py phase  --id 1169040 --owner L5-N2 \
      --name launch --status PASS
  python3 tools/games/progress.py block  --id 1169040 --owner L5-N2 \
      --note "missing libGL symbol foo"
  python3 tools/games/progress.py done   --id 1169040 --owner L5-N2 \
      --evidence evidence/games/1169040/20261219T230000Z --verdict PASS
  python3 tools/games/progress.py note   --id 1169040 --owner L5-N2 --text "..."
  python3 tools/games/progress.py event  --owner L5-N2 --text "..."
  python3 tools/games/progress.py show   --id 1169040
  python3 tools/games/progress.py list

Options: --board PATH (default: <repo>/games_progress.md), --force to edit a
row owned by another agent (discouraged; protocol requires a handoff note).
"""
import argparse
import datetime
import fcntl
import json
import os
import re
import sys
import tempfile

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
DEFAULT_BOARD = os.path.join(REPO, "games_progress.md")
STATUSES = ("TODO", "CLAIMED", "IN_PROGRESS", "BLOCKED", "IN_REVIEW", "DONE")
EMPTY_OWNERS = ("", "—", "-", "–", "none", "None")
GAME_PHASES = ("install", "launch", "visible", "interactive", "save", "audio", "perf")


def utc_now():
    return datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def _id_match(cell, ident):
    ident = str(ident).strip()
    return cell.strip() == ident


def _cells(line):
    stripped = line.strip()
    if not stripped.startswith("|"):
        return None
    inner = stripped[1:]
    if inner.endswith("|"):
        inner = inner[:-1]
    return [c.strip() for c in inner.split("|")]


def _rebuild(cells):
    return "| " + " | ".join(cells) + " |\n"


class Board:
    def __init__(self, path):
        self.path = os.path.abspath(path)
        self.lock_path = self.path + ".lock"
        self.lines = []
        self.row_index = None
        self.cells = None
        self.kind = None

    # -- locking -----------------------------------------------------------
    def __enter__(self):
        # Keep the lock file in the same directory (default repo root:
        # games_progress.lock next to games_progress.md).
        self._lock_fd = os.open(self.lock_path, os.O_CREAT | os.O_RDWR, 0o644)
        fcntl.flock(self._lock_fd, fcntl.LOCK_EX)
        with open(self.path, "r", encoding="utf-8") as f:
            self.lines = f.readlines()
        return self

    def __exit__(self, exc_type, exc, tb):
        try:
            fcntl.flock(self._lock_fd, fcntl.LOCK_UN)
        finally:
            os.close(self._lock_fd)
        return False

    def save(self):
        mode = 0o644
        try:
            mode = os.stat(self.path).st_mode & 0o777
        except OSError:
            pass
        d = os.path.dirname(self.path)
        fd, tmp = tempfile.mkstemp(prefix=".progress-", dir=d)
        try:
            with os.fdopen(fd, "w", encoding="utf-8") as f:
                f.writelines(self.lines)
            os.chmod(tmp, mode)
            os.replace(tmp, self.path)
        except Exception:
            try:
                os.unlink(tmp)
            except OSError:
                pass
            raise

    # -- row lookup / parse ------------------------------------------------
    def find_row(self, ident):
        for i, line in enumerate(self.lines):
            cells = _cells(line)
            if not cells or len(cells) < 5:
                continue
            if _id_match(cells[0], ident):
                self.row_index = i
                self.cells = cells
                self.kind = "game" if len(cells) == 15 else "task"
                return True
        return False

    def owner(self):
        if self.kind == "game":
            return self.cells[4]
        return self.cells[2]

    def status(self):
        if self.kind == "game":
            return self.cells[5]
        return self.cells[3]

    def set_owner(self, owner):
        if self.kind == "game":
            self.cells[4] = owner
        else:
            self.cells[2] = owner

    def set_status(self, status):
        if self.kind == "game":
            self.cells[5] = status
        else:
            self.cells[3] = status

    def set_evidence(self, path):
        if self.kind == "game":
            self.cells[13] = path
        else:
            # task row: column 4 holds "Evidence / notes"
            old = self.cells[4]
            if old in EMPTY_OWNERS:
                self.cells[4] = path
            elif path and path not in old:
                self.cells[4] = path + ("; " + old if old else "")

    def append_note(self, text, replace=False):
        if not text:
            return
        if self.kind == "game":
            idx = 14
        else:
            idx = 4
            if self.cells[4].startswith("Evidence:") or "evidence/" in self.cells[4]:
                # keep existing evidence path; append note after it
                pass
        old = self.cells[idx]
        if replace or old in EMPTY_OWNERS:
            self.cells[idx] = text
        elif text in old:
            pass
        else:
            if self.kind == "game":
                self.cells[idx] = (old + "; " + text).strip("; ")
            else:
                self.cells[idx] = old + " | " + text

    def set_phase(self, name, status):
        if self.kind != "game":
            raise SystemExit("progress: phase columns exist only on game rows")
        idx = 6 + GAME_PHASES.index(name)
        self.cells[idx] = status

    def update_line(self):
        self.lines[self.row_index] = _rebuild(self.cells)

    def guard_owner(self, owner, force=False):
        cur = self.owner()
        if not force and cur not in EMPTY_OWNERS and cur != owner:
            raise SystemExit(
                "progress: row is owned by %r (owner %r requested); use --force or a handoff note" % (cur, owner))

    # -- event log ---------------------------------------------------------
    def append_event(self, line):
        # Insert before the closing fence of the §5 Event Log code block.
        start = None
        for i, ln in enumerate(self.lines):
            if ln.startswith("## 5."):
                start = i
                break
        if start is None:
            raise SystemExit("progress: §5 Event Log section not found in %s" % self.path)
        fence = None
        seen_open = False
        for i in range(start + 1, len(self.lines)):
            if self.lines[i].startswith("## 6."):
                break
            if self.lines[i].strip().startswith("```"):
                if not seen_open:
                    seen_open = True
                else:
                    fence = i
                    break
        if fence is None:
            raise SystemExit("progress: Event Log code fence not found")
        entry = line if line.endswith("\n") else line + "\n"
        self.lines.insert(fence, entry)


def _print_row(row):
    print(json.dumps(row, indent=2, sort_keys=True))


def _row_dict(board, ident):
    if board.kind == "game":
        return {
            "id": board.cells[0],
            "kind": "game",
            "name": board.cells[1],
            "track": board.cells[2],
            "size_gb": board.cells[3],
            "owner": board.cells[4],
            "status": board.cells[5],
            "phases": {p: board.cells[6 + i] for i, p in enumerate(GAME_PHASES)},
            "evidence": board.cells[13],
            "notes": board.cells[14],
        }
    return {
        "id": board.cells[0],
        "kind": "task",
        "name": board.cells[1],
        "owner": board.cells[2],
        "status": board.cells[3],
        "evidence_notes": board.cells[4],
    }


def cmd_claim(board, args):
    if not board.find_row(args.id):
        raise SystemExit("progress: id %s not found" % args.id)
    board.guard_owner(args.owner, args.force)
    if board.status() not in ("TODO", "CLAIMED", "BLOCKED", "IN_PROGRESS") and not args.force:
        raise SystemExit("progress: id %s has status %s; use --force to re-claim" % (args.id, board.status()))
    board.set_owner(args.owner)
    board.set_status("CLAIMED")
    if args.note:
        board.append_note(args.note)
    board.update_line()
    board.append_event("CLAIM %s %s %s%s" % (utc_now(), args.id, args.owner,
                                              (" " + args.note) if args.note else ""))
    board.save()
    _print_row(_row_dict(board, args.id))


def cmd_start(board, args):
    _require_owned(board, args)
    board.set_status("IN_PROGRESS")
    if args.evidence:
        board.set_evidence(args.evidence)
    if args.note:
        board.append_note(args.note)
    board.update_line()
    board.append_event("START %s %s %s%s" % (utc_now(), args.id, args.owner,
                                              (" " + args.evidence) if args.evidence else ""))
    board.save()
    _print_row(_row_dict(board, args.id))


def cmd_update(board, args):
    _require_owned(board, args)
    if args.status:
        if args.status not in STATUSES:
            raise SystemExit("progress: bad status %r (allowed: %s)" % (args.status, ", ".join(STATUSES)))
        board.set_status(args.status)
    if args.evidence:
        board.set_evidence(args.evidence)
    if args.verdict:
        board.append_note("verdict=%s" % args.verdict, replace=False)
    if args.note:
        board.append_note(args.note)
    if args.notes is not None:
        board.append_note(args.notes, replace=True)
    board.update_line()
    detail = []
    if args.status:
        detail.append("status=%s" % args.status)
    if args.evidence:
        detail.append("evidence=%s" % args.evidence)
    board.append_event("UPDATE %s %s %s %s" % (utc_now(), args.id, args.owner, " ".join(detail)))
    board.save()
    _print_row(_row_dict(board, args.id))


def cmd_phase(board, args):
    _require_owned(board, args)
    if board.kind != "game":
        raise SystemExit("progress: --phase is only for game rows")
    if args.name not in GAME_PHASES:
        raise SystemExit("progress: phase name must be one of %s" % ", ".join(GAME_PHASES))
    board.set_phase(args.name, args.status)
    if args.evidence:
        board.set_evidence(args.evidence)
    if args.note:
        board.append_note(args.note)
    board.update_line()
    board.append_event("PHASE %s %s %s %s %s" % (utc_now(), args.id, args.owner, args.name, args.status))
    board.save()
    _print_row(_row_dict(board, args.id))


def cmd_block(board, args):
    _require_owned(board, args)
    board.set_status("BLOCKED")
    note = args.note or "(blocked)"
    board.append_note("BLOCKED: " + note)
    if args.evidence:
        board.set_evidence(args.evidence)
    board.update_line()
    board.append_event("BLOCK %s %s %s %s" % (utc_now(), args.id, args.owner, note))
    board.save()
    _print_row(_row_dict(board, args.id))


def cmd_done(board, args):
    _require_owned(board, args)
    board.set_status("DONE")
    if args.evidence:
        board.set_evidence(args.evidence)
    if args.verdict:
        board.append_note("verdict=%s" % args.verdict)
    if args.note:
        board.append_note(args.note)
    board.update_line()
    board.append_event("DONE %s %s %s%s%s" % (
        utc_now(), args.id, args.owner,
        (" verdict=" + args.verdict) if args.verdict else "",
        (" " + args.evidence) if args.evidence else ""))
    board.save()
    _print_row(_row_dict(board, args.id))


def cmd_note(board, args):
    _require_owned(board, args)
    board.append_note(args.text)
    board.update_line()
    board.append_event("NOTE %s %s %s %s" % (utc_now(), args.id, args.owner, args.text))
    board.save()
    _print_row(_row_dict(board, args.id))


def cmd_event(board, args):
    board.append_event("EVENT %s %s %s" % (utc_now(), args.owner, args.text))
    board.save()
    print(json.dumps({"ok": True, "event": args.text, "at": utc_now()}))


def _require_owned(board, args):
    if not board.find_row(args.id):
        raise SystemExit("progress: id %s not found" % args.id)
    board.guard_owner(args.owner, args.force)
    if board.owner() in EMPTY_OWNERS or (args.force and board.owner() != args.owner):
        board.set_owner(args.owner)


def main(argv=None):
    ap = argparse.ArgumentParser(description="games_progress.md helper (locked read-modify-write)")
    ap.add_argument("--board", default=DEFAULT_BOARD)
    sub = ap.add_subparsers(dest="cmd", required=True)

    def common(p, owner=True):
        p.add_argument("--id", required=True)
        if owner:
            p.add_argument("--owner", required=True)
        p.add_argument("--force", action="store_true")
        p.add_argument("--note", default="")

    p = sub.add_parser("claim"); common(p)
    p = sub.add_parser("start"); common(p); p.add_argument("--evidence", default="")
    p = sub.add_parser("update"); common(p)
    p.add_argument("--status", default="")
    p.add_argument("--evidence", default="")
    p.add_argument("--verdict", default="")
    p.add_argument("--notes", default=None)
    p = sub.add_parser("phase"); common(p)
    p.add_argument("--name", required=True)
    p.add_argument("--status", required=True)
    p.add_argument("--evidence", default="")
    p = sub.add_parser("block"); common(p); p.add_argument("--evidence", default="")
    p = sub.add_parser("done"); common(p)
    p.add_argument("--evidence", default="")
    p.add_argument("--verdict", default="")
    p = sub.add_parser("note"); common(p); p.add_argument("--text", required=True)
    p = sub.add_parser("event"); p.add_argument("--owner", required=True); p.add_argument("--text", required=True)
    p = sub.add_parser("show"); p.add_argument("--id", required=True)
    sub.add_parser("list")

    args = ap.parse_args(argv)
    with Board(args.board) as board:
        if args.cmd == "show":
            if not board.find_row(args.id):
                raise SystemExit("progress: id %s not found" % args.id)
            _print_row(_row_dict(board, args.id))
            return 0
        if args.cmd == "list":
            rows = []
            for line in board.lines:
                cells = _cells(line)
                if cells and len(cells) in (5, 15) and cells[0] and not cells[0].startswith("---"):
                    if len(cells) == 15 and cells[0].isdigit():
                        rows.append({"id": cells[0], "kind": "game", "owner": cells[4],
                                     "status": cells[5], "evidence": cells[13]})
                    elif len(cells) == 5 and re.match(r"^[A-Z]+\d", cells[0]):
                        rows.append({"id": cells[0], "kind": "task", "owner": cells[2],
                                     "status": cells[3], "evidence": cells[4]})
            print(json.dumps(rows, indent=2))
            return 0
        if args.cmd == "event":
            cmd_event(board, args)
            return 0
        fn = {
            "claim": cmd_claim, "start": cmd_start, "update": cmd_update,
            "phase": cmd_phase, "block": cmd_block, "done": cmd_done, "note": cmd_note,
        }[args.cmd]
        fn(board, args)
    return 0


if __name__ == "__main__":
    sys.exit(main())
