#!/usr/bin/env python3
"""Fixture tests for tools/games/progress.py (locked board updates)."""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fixtures as F  # noqa: E402

BOARD = """# Test board

## 2. Games board

| AppID | Game | Track | Size GB | Owner | Status | Install | Launch | Visible | Interactive | Save/Reboot | Audio | Perf | Evidence | Notes / blocker |
|---:|---|---|---:|---|---|---|---|---|---|---|---|---|---|---|
| 1169040 | Necesse | N | 0.54 | — | TODO | — | — | — | — | — | — | — | — | note |
| 246620 | Plague Inc: Evolved | N | 1.56 | — | TODO | — | — | — | — | — | — | — | — | — |

## 3. Workstreams

| ID | Milestone / workstream | Owner | Status | Evidence / notes |
|---|---|---|---|---|
| T1.2 | `install_game.py` | — | TODO | — |

## 5. Event log (append-only; newest at bottom)

```
2026-12-19T22:00Z initial.
```

## 6. Quick links
"""


class TestProgress(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="hgos-prog-test-")
        self.board = os.path.join(self.tmp, "games_progress.md")
        open(self.board, "w").write(BOARD)
        self.cli = os.path.join(F.GAMES_DIR, "progress.py")

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def run_cli(self, *args, check=True):
        p = subprocess.run([sys.executable, self.cli, "--board", self.board] + list(args),
                           capture_output=True, text=True)
        if check and p.returncode != 0:
            raise AssertionError("progress.py %s failed rc=%s: %s %s" % (
                args, p.returncode, p.stdout, p.stderr))
        return p

    def test_claim_start_phase_done_and_event(self):
        p = self.run_cli("claim", "--id", "1169040", "--owner", "L5-N2")
        row = json.loads(p.stdout)
        self.assertEqual(row["owner"], "L5-N2")
        self.assertEqual(row["status"], "CLAIMED")
        self.run_cli("start", "--id", "1169040", "--owner", "L5-N2",
                     "--evidence", "evidence/games/1169040/20261219T230000Z")
        self.run_cli("phase", "--id", "1169040", "--owner", "L5-N2",
                     "--name", "launch", "--status", "PASS")
        self.run_cli("update", "--id", "1169040", "--owner", "L5-N2",
                     "--status", "IN_PROGRESS", "--note", "testing")
        self.run_cli("done", "--id", "1169040", "--owner", "L5-N2",
                     "--evidence", "evidence/games/1169040/20261219T230000Z",
                     "--verdict", "PASS")
        p = self.run_cli("show", "--id", "1169040")
        row = json.loads(p.stdout)
        self.assertEqual(row["status"], "DONE")
        self.assertEqual(row["phases"]["launch"], "PASS")
        self.assertEqual(row["evidence"], "evidence/games/1169040/20261219T230000Z")
        self.assertIn("verdict=PASS", row["notes"])
        text = open(self.board).read()
        self.assertIn("CLAIM ", text)
        self.assertIn("T1.2", text)  # task row still present
        # event log lines added before closing fence of section 5
        import re
        sec5 = text.split("## 5.")[1].split("## 6.")[0]
        events = [ln for ln in sec5.splitlines() if ln.strip() and not ln.strip().startswith(("```", "##"))]
        self.assertGreaterEqual(len(events), 5)
        self.assertTrue(any("1169040" in ln for ln in events))
        # lock file created next to board
        self.assertTrue(os.path.exists(self.board + ".lock"))

    def test_task_row_claim_block_done(self):
        self.run_cli("claim", "--id", "T1.2", "--owner", "L4-harness")
        self.run_cli("block", "--id", "T1.2", "--owner", "L4-harness", "--note", "disk full")
        row = json.loads(self.run_cli("show", "--id", "T1.2").stdout)
        self.assertEqual(row["kind"], "task")
        self.assertEqual(row["status"], "BLOCKED")
        self.assertIn("disk full", row["evidence_notes"])
        self.run_cli("done", "--id", "T1.2", "--owner", "L4-harness",
                     "--evidence", "evidence/games/m0/harness-notes.md")
        row = json.loads(self.run_cli("show", "--id", "T1.2").stdout)
        self.assertEqual(row["status"], "DONE")
        self.assertIn("evidence/games/m0/harness-notes.md", row["evidence_notes"])

    def test_owner_guard(self):
        self.run_cli("claim", "--id", "246620", "--owner", "L5-N1")
        p = subprocess.run([sys.executable, self.cli, "--board", self.board,
                            "update", "--id", "246620", "--owner", "other",
                            "--status", "IN_PROGRESS"], capture_output=True, text=True)
        self.assertNotEqual(p.returncode, 0)
        self.assertIn("owned by", p.stderr)
        # --force allows it
        p = self.run_cli("update", "--id", "246620", "--owner", "other",
                         "--status", "IN_PROGRESS", "--force")
        self.assertEqual(json.loads(p.stdout)["owner"], "other")

    def test_concurrent_claims_no_lost_update(self):
        procs = []
        for ident, owner in (("1169040", "L5-A"), ("246620", "L5-B")):
            procs.append(subprocess.Popen(
                [sys.executable, self.cli, "--board", self.board, "claim",
                 "--id", ident, "--owner", owner],
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True))
        for p in procs:
            out, err = p.communicate(timeout=20)
            self.assertEqual(p.returncode, 0, err)
        a = json.loads(self.run_cli("show", "--id", "1169040").stdout)
        b = json.loads(self.run_cli("show", "--id", "246620").stdout)
        self.assertEqual(a["owner"], "L5-A")
        self.assertEqual(b["owner"], "L5-B")


if __name__ == "__main__":
    unittest.main()
