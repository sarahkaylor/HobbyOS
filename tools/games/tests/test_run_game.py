#!/usr/bin/env python3
"""Fixture tests for run_game.py pure/offline helpers (no VM access)."""
import os
import shutil
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fixtures as F  # noqa: E402

sys.path.insert(0, F.GAMES_DIR)
import run_game as rg  # noqa: E402
import install_game as ig  # noqa: E402


def write_ppm(path, w, h, rgb):
    with open(path, "wb") as f:
        f.write(b"P6\n%d %d\n255\n" % (w, h))
        f.write(bytes(rgb) * (w * h))


class TestRunGameHelpers(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="hgos-rungame-test-")

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_image_stats_black_and_bright(self):
        black = os.path.join(self.tmp, "black.ppm")
        write_ppm(black, 80, 60, (0, 0, 0))
        st = rg.image_stats(black)
        self.assertTrue(st["is_black"])
        self.assertEqual(st["nonblack_fraction"], 0.0)
        bright = os.path.join(self.tmp, "bright.ppm")
        write_ppm(bright, 80, 60, (200, 180, 160))
        st2 = rg.image_stats(bright)
        self.assertFalse(st2["is_black"])
        self.assertGreater(st2["mean_luma"], 100)
        self.assertGreater(st2["nonblack_fraction"], 0.99)

    def test_frame_diff_distinct_and_identical(self):
        a = os.path.join(self.tmp, "a.ppm")
        b = os.path.join(self.tmp, "b.ppm")
        c = os.path.join(self.tmp, "c.ppm")
        write_ppm(a, 80, 60, (10, 10, 10))
        write_ppm(b, 80, 60, (10, 10, 10))
        write_ppm(c, 80, 60, (200, 100, 50))
        d_same = rg.frame_diff(a, b)
        self.assertFalse(d_same["distinct"])
        d_diff = rg.frame_diff(a, c)
        self.assertTrue(d_diff["distinct"])
        self.assertGreater(d_diff["changed_fraction"], 0.9)

    def test_ppm_to_png(self):
        ppm = os.path.join(self.tmp, "x.ppm")
        png = os.path.join(self.tmp, "x.png")
        write_ppm(ppm, 16, 12, (1, 2, 3))
        rg.ppm_to_png(ppm, png)
        self.assertTrue(os.path.isfile(png))
        self.assertTrue(open(png, "rb").read().startswith(b"\x89PNG"))

    def test_finalize_verdict(self):
        v = {"phases": {p: {"status": "PASS"} for p in rg.PHASES}, "blockers": []}
        self.assertEqual(rg.finalize_verdict(v), "PASS")
        v = {"phases": {"install": {"status": "PASS"}, "launch": {"status": "FAIL"},
                        "play": {"status": "NOT_RUN"}, "save": {"status": "NOT_RUN"}},
             "blockers": []}
        self.assertEqual(rg.finalize_verdict(v), "PARTIAL")
        v = {"phases": {"install": {"status": "PASS"}, "launch": {"status": "FAIL"},
                        "play": {"status": "NOT_RUN"}, "save": {"status": "NOT_RUN"}},
             "blockers": [{"type": "external", "reason": "x", "evidence": "e.txt",
                           "retest_trigger": "y"}]}
        self.assertEqual(rg.finalize_verdict(v), "BLOCKED (external)")
        # incomplete blocker is not accepted
        v["blockers"][0].pop("retest_trigger")
        self.assertEqual(rg.finalize_verdict(v), "PARTIAL")
        v = {"phases": {p: {"status": "NOT_RUN"} for p in rg.PHASES}, "blockers": []}
        self.assertEqual(rg.finalize_verdict(v), "INCOMPLETE")

    def test_compare_save_snapshots(self):
        pre = {"paths": [{"path": "/a", "digest": "d1", "exists": True},
                         {"path": "/b", "digest": "d2", "exists": True}]}
        post = {"paths": [{"path": "/a", "digest": "d1", "exists": True},
                          {"path": "/b", "digest": "d3", "exists": True}]}
        cmp = rg.compare_save_snapshots(pre, post)
        self.assertTrue(cmp["all_present"])
        self.assertEqual(cmp["digest_same"], ["/a"])
        self.assertEqual(cmp["digest_changed"], ["/b"])
        post2 = {"paths": [{"path": "/a", "digest": "d1", "exists": True}]}
        cmp2 = rg.compare_save_snapshots(pre, post2)
        self.assertFalse(cmp2["all_present"])
        self.assertEqual(cmp2["missing"], ["/b"])
        self.assertFalse(rg.compare_save_snapshots({"paths": []}, {"paths": []})["all_present"])

    def test_play_schedule(self):
        sched = rg.make_play_schedule(300)
        self.assertTrue(sched)
        self.assertTrue(all(isinstance(a.get("at"), float) for a in sched))
        self.assertLess(max(a["at"] for a in sched), 300)
        self.assertGreater(len([a for a in sched if a["at"] > 50]), 3)
        custom = os.path.join(self.tmp, "inputs.json")
        open(custom, "w").write('[{"at": 1, "type": "key", "keys": ["ret"]}]')
        s2 = rg.make_play_schedule(300, custom)
        self.assertEqual(len(s2), 1)
        self.assertEqual(s2[0]["type"], "key")

    def test_launch_script_steam_and_direct(self):
        app = {"appid": 1169040, "installdir": "Necesse", "name": "Necesse", "exes": []}
        s = rg.launch_script(app, "steam", "")
        self.assertIn("/usr/bin/steam -applaunch 1169040", s)
        self.assertIn("DISPLAY=:0", s)
        d = rg.launch_script(app, "direct", "echo hi")
        self.assertIn("exec bash -lc", d)
        self.assertIn("/common/Necesse", d)

    def test_clone_descriptor(self):
        task = {"cmd": "phase-launch"}
        clone = os.path.join(self.tmp, "clone314")
        os.makedirs(clone)
        # missing clone.json is a hard error
        with self.assertRaises(SystemExit):
            rg.make_platform(type("A", (), {"vm": "214", "clone": clone, "c2_host": "", "guest_url": ""})())
        open(os.path.join(clone, "clone.json"), "w").write(
            '{"vm":"314","guest_url":"http://10.0.0.5:9999"}')
        pl = rg.make_platform(type("A", (), {"vm": "214", "clone": clone, "c2_host": "", "guest_url": ""})())
        self.assertEqual(pl.vm, "314")
        self.assertEqual(pl.guest.base_url, "http://10.0.0.5:9999")
        self.assertEqual(pl.qmp_socket_path, "/var/run/qemu-server/314.qmp")
        self.assertEqual(pl.cfg["clone_dir"], clone)

    def test_transform_acf_only_for_6_and_38(self):
        base = '"AppState"\n{\n\t"StateFlags"\t\t"6"\n\t"buildid"\t\t"123"\n}\n'
        out, st = ig.transform_acf(base, "6")
        self.assertEqual(st, "4")
        self.assertIn('"StateFlags"\t\t"4"', out)
        self.assertIn('"buildid"\t\t"123"', out)
        out38, st38 = ig.transform_acf(base.replace('"6"', '"38"'), "38")
        self.assertEqual(st38, "4")
        self.assertIn('"StateFlags"\t\t"4"', out38)
        out4, st4 = ig.transform_acf(base.replace('"6"', '"4"'), "4")
        self.assertEqual(st4, "4")
        self.assertEqual(out4, base.replace('"6"', '"4"'))

    def test_scan_serial_since_ignores_stale_capture_faults(self):
        # serial.log is appended across captures/runs.  A fault line left by an
        # earlier capture must not fail a later phase whose own capture is clean:
        # scan_serial(since=<this capture's offset>) judges only that capture.
        p = os.path.join(self.tmp, "serial.log")
        fault = "[KERNEL] User process fault! Vector: 13 RIP: 0x10801af1fa\n"
        with open(p, "wb") as f:
            f.write(fault.encode("utf-8") * 2)
        whole = rg.Platform.scan_serial(p)
        self.assertEqual(whole["match_count"], 2)          # stale rows still visible whole-file
        offset = os.path.getsize(p)
        with open(p, "ab") as f:
            f.write(b"[THRW] pid=25 ticks=3000 run=0.01 python3\r\n")
        fresh = rg.Platform.scan_serial(p, since=offset)
        self.assertEqual(fresh["match_count"], 0)
        self.assertEqual(fresh["lines"], [])
        self.assertEqual(fresh["bytes"], len(b"[THRW] pid=25 ticks=3000 run=0.01 python3\r\n"))
        # A new fault in THIS capture is still caught.
        with open(p, "ab") as f:
            f.write(b"[KERNEL] User process fault! Vector: 13 RIP: 0x412345\r\n")
        again = rg.Platform.scan_serial(p, since=offset)
        self.assertEqual(again["match_count"], 1)
        self.assertTrue(any("0x412345" in ln for ln in again["lines"]))


if __name__ == "__main__":
    unittest.main()
