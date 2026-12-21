#!/usr/bin/env python3
"""Fixture tests for tools/games/gate_all.sh (24-row matrix validation)."""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fixtures as F  # noqa: E402

TOOL_APPIDS = [1493710, 1070560, 1391110, 1628350, 4183110, 228980]
GAME_APPIDS = list(range(5000, 5024))
TS = "20261219T230000Z"


def pass_verdict(appid):
    return {
        "schema": "hobbyos-games-verdict-v1",
        "appid": appid, "title": "Game %d" % appid, "track": "windows",
        "verdict": "PASS", "blockers": [], "audio": {"disposition": "SILENT (test)"},
        "phases": {
            "install": {"status": "PASS", "detail": "ok", "checks": {}},
            "launch": {"status": "PASS", "detail": "ok", "checks": {
                "screenshot_nonblack": True, "process_alive": True, "serial_clean": True}},
            "play": {"status": "PASS", "detail": "ok", "checks": {
                "two_distinct_screenshots": True, "duration_actual_s": 300.0,
                "short_play": False, "process_alive_end": True, "serial_clean": True}},
            "save": {"status": "PASS", "detail": "ok", "checks": {
                "save_persistence": {"all_present": True},
                "e2fsck": {"ok": True, "rc": 0},
                "relaunch_screenshot_nonblack": True, "content_intact": True,
                "serial_clean": True}},
        },
    }


def write_pass_bundle(evroot, appid):
    d = os.path.join(evroot, str(appid), TS)
    os.makedirs(d, exist_ok=True)
    files = {
        "verdict.json": json.dumps(pass_verdict(appid)),
        "serial.log": "boot\n",
        "commands.log": "[ts] cmd=x\n",
        "replay.jsonl": "{}\n",
        "manifest.json": json.dumps({"schema": "hobbyos-games-manifest-v1", "appid": appid}),
        "screenshots.md": "## 00_launch.png\n- not_black: true\n",
        "audio.txt": "disposition: SILENT (test)\n",
        "perf.json": json.dumps({"launch_to_first_frame_s": 1.0}),
        "e2fsck.txt": "exit_code: 0\nFSCK_RC=0\n",
        "00_launch.png": b"\x89PNG\r\n\x1a\nfake",
    }
    for fn, content in files.items():
        mode = "wb" if isinstance(content, bytes) else "w"
        with open(os.path.join(d, fn), mode) as f:
            f.write(content)


def write_blocked_bundle(evroot, appid):
    d = os.path.join(evroot, str(appid), TS)
    os.makedirs(d, exist_ok=True)
    v = {
        "schema": "hobbyos-games-verdict-v1",
        "appid": appid, "title": "Game %d" % appid, "track": "windows",
        "verdict": "BLOCKED (external)",
        "blockers": [{
            "type": "external", "reason": "EasyAntiCheat refuses environment",
            "evidence": "blocker-eac.txt", "retest_trigger": "vendor enables Linux/Wine support",
        }],
        "phases": {"install": {"status": "PASS", "checks": {}},
                   "launch": {"status": "FAIL", "detail": "anti-cheat dialog"}},
    }
    open(os.path.join(d, "verdict.json"), "w").write(json.dumps(v))
    open(os.path.join(d, "serial.log"), "w").write("boot\n")
    open(os.path.join(d, "screenshots.md"), "w").write("## 00_blocked.png\n- not_black: true\n")
    open(os.path.join(d, "blocker-eac.txt"), "w").write("EAC error: ...\n")
    open(os.path.join(d, "00_blocked.png"), "wb").write(b"\x89PNG\r\n\x1a\nfake")


class TestGateAll(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="hgos-gateall-test-")
        self.nas = os.path.join(self.tmp, "nas")
        apps = [{"appid": a, "name": "Game %d" % a, "installdir": "Game %d" % a,
                 "stateflags": 4, "buildid": "1", "files": {"game.bin": b"data"}}
                for a in GAME_APPIDS]
        apps += [{"appid": a, "name": "Tool %d" % a, "installdir": "Tool %d" % a,
                  "stateflags": 4, "buildid": "1", "files": {"tool.bin": b"data"}}
                 for a in TOOL_APPIDS]
        F.build_fixture_nas(self.nas, apps=apps)
        self.inv = os.path.join(self.tmp, "inventory.json")
        F.run_inventory(self.nas, self.inv)
        self.evroot = os.path.join(self.tmp, "evidence")
        os.makedirs(self.evroot)
        self.cli = os.path.join(F.GAMES_DIR, "gate_all.sh")

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def run_gate_all(self):
        out = os.path.join(self.tmp, "acceptance.json")
        p = subprocess.run(["bash", self.cli, "--nas", self.nas, "--out", out,
                            "--inventory", self.inv, "--evidence-root", self.evroot],
                           capture_output=True, text=True)
        doc = json.load(open(out)) if os.path.isfile(out) else None
        return p, doc, out

    def test_empty_evidence_fails_with_24_incomplete(self):
        p, doc, out = self.run_gate_all()
        self.assertNotEqual(p.returncode, 0)
        self.assertIsNotNone(doc)
        self.assertEqual(doc["counts"]["total"], 24)
        self.assertEqual(doc["counts"]["incomplete"], 24)
        self.assertFalse(doc["ok"])
        self.assertEqual(len(doc["rows"]), 24)
        self.assertTrue(os.path.isfile(os.path.splitext(out)[0] + ".md"))

    def test_pass_and_blocked_and_invalid_validation(self):
        write_pass_bundle(self.evroot, 5000)
        write_blocked_bundle(self.evroot, 5001)
        # invalid PASS: missing e2fsck.txt
        write_pass_bundle(self.evroot, 5002)
        os.unlink(os.path.join(self.evroot, "5002", TS, "e2fsck.txt"))
        p, doc, _ = self.run_gate_all()
        self.assertNotEqual(p.returncode, 0)
        self.assertEqual(doc["counts"]["pass"], 1)
        self.assertEqual(doc["counts"]["blocked_external"], 1)
        self.assertEqual(doc["counts"]["invalid"], 1)
        self.assertEqual(doc["counts"]["incomplete"], 21)
        rows = {r["appid"]: r for r in doc["rows"]}
        self.assertEqual(rows[5000]["verdict"], "PASS")
        self.assertEqual(rows[5000]["visible"], "PASS")
        self.assertEqual(rows[5001]["verdict"], "BLOCKED (external)")
        self.assertEqual(rows[5002]["verdict"], "INVALID")
        self.assertTrue(any("e2fsck.txt" in i for i in rows[5002]["issues"]))

    def test_all_accepted_exits_zero(self):
        for a in GAME_APPIDS[:-1]:
            write_pass_bundle(self.evroot, a)
        write_blocked_bundle(self.evroot, GAME_APPIDS[-1])
        p, doc, _ = self.run_gate_all()
        self.assertEqual(p.returncode, 0, p.stdout[-2000:] + p.stderr[-1000:])
        self.assertTrue(doc["ok"])
        self.assertEqual(doc["counts"]["pass"], 23)
        self.assertEqual(doc["counts"]["blocked_external"], 1)
        self.assertEqual(doc["counts"]["accepted"], 24)

    def test_nas_manifest_mismatch_fails(self):
        for a in GAME_APPIDS:
            write_pass_bundle(self.evroot, a)
        # corrupt one NAS manifest after inventory
        mp = os.path.join(self.nas, "steamapps", "appmanifest_5000.acf")
        open(mp, "a").write("\n")
        p, doc, _ = self.run_gate_all()
        self.assertNotEqual(p.returncode, 0)
        self.assertFalse(doc["nas_check"]["ok"])
        self.assertTrue(any("5000" in e for e in doc["nas_check"]["errors"]))


if __name__ == "__main__":
    unittest.main()
