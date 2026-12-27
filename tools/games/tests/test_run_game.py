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

    def test_click_steam_ui_play_library_title_and_pre_ppm(self):
        from unittest import mock

        ev = os.path.join(self.tmp, "ev")
        scratch = os.path.join(self.tmp, "scratch")
        os.makedirs(ev)
        os.makedirs(scratch)
        pre_ppm = os.path.join(scratch, "pre.ppm")
        write_ppm(pre_ppm, 16, 12, (1, 1, 1))

        # Sequence: shot 1 shows LIBRARY tab; shot 2 shows title "Starfield";
        # shot 3 (after clicking title) shows PLAY button.
        shot_rgb = [(10, 10, 10), (20, 20, 20), (30, 40, 50)]
        clicks = []
        shot_n = [0]

        class StubPlatform:
            def shot(self, out_path):
                idx = min(shot_n[0], len(shot_rgb) - 1)
                write_ppm(out_path, 16, 12, shot_rgb[idx])
                shot_n[0] += 1

            def click(self, x, y, settle=0.35):
                clicks.append((x, y))

        def fake_ocr(_png, patterns):
            step = shot_n[0]
            joined = " ".join(patterns)
            if step == 1 and "library" in joined:
                return {"word": "LIBRARY", "x": 120, "y": 40, "conf": 95.0}
            if step == 2 and "Starfield" in joined:
                return {"word": "Starfield", "x": 90, "y": 300, "conf": 92.0}
            if step >= 3 and "play" in joined:
                return {"word": "PLAY", "x": 420, "y": 510, "conf": 98.0}
            return None

        app = {"appid": 1716740, "name": "Starfield", "installdir": "Starfield"}
        with mock.patch.object(rg, "ocr_find_word", side_effect=fake_ocr), \
             mock.patch.object(rg.time, "sleep", return_value=None):
            hit = rg.click_steam_ui_play(
                StubPlatform(), app, ev, scratch, "save",
                wait_s=0.0, poll_s=0.0, pre_ppm_out=pre_ppm)
        self.assertIsNotNone(hit)
        self.assertEqual(hit["word"], "PLAY")
        self.assertEqual(clicks, [(120, 40), (90, 300), (420, 510)])
        # pre_ppm was refreshed to the painted Steam UI frame (shot 3)
        self.assertEqual(rg.parse_ppm(pre_ppm)["data"][:3], bytes((30, 40, 50)))

        # Failure path returns None cleanly when nothing matches.
        with mock.patch.object(rg, "ocr_find_word", return_value=None), \
             mock.patch.object(rg.time, "sleep", return_value=None):
            miss = rg.click_steam_ui_play(
                StubPlatform(), app, ev, scratch, "save", wait_s=0.0, poll_s=0.0)
        self.assertIsNone(miss)

    def test_find_steam_play_button_and_badge_filter(self):
        from unittest import mock

        ev = os.path.join(self.tmp, "ev-green")
        scratch = os.path.join(self.tmp, "scratch-green")
        os.makedirs(ev)
        os.makedirs(scratch)
        w, h = 1280, 720
        buf = bytearray((30, 35, 45)) * (w * h)

        def fill_rect(x0, y0, x1, y1, rgb):
            r, g, b = rgb
            for yy in range(y0, y1):
                base = yy * w * 3
                for xx in range(x0, x1):
                    idx = base + xx * 3
                    buf[idx] = r
                    buf[idx + 1] = g
                    buf[idx + 2] = b

        # Distractor 1: small green notification bell in top bar (y < 200, small).
        fill_rect(1050, 80, 1094, 104, (60, 195, 55))
        # Distractor 2: huge solid green banner without white text (> 320 wide).
        fill_rect(600, 220, 1020, 340, (55, 190, 60))
        # Distractor 3: wide green artwork on the exact same row band as Play.
        fill_rect(800, 420, 1220, 466, (55, 190, 60))
        # True Steam green PLAY button at (500..664, 420..466) with white glyph strokes.
        fill_rect(500, 420, 664, 466, (50, 190, 60))
        for gx in (540, 562, 584, 606):
            fill_rect(gx, 434, gx + 10, 452, (245, 245, 245))

        ppm_path = os.path.join(scratch, "steam_ui.ppm")
        with open(ppm_path, "wb") as f:
            f.write(("P6\n%d %d\n255\n" % (w, h)).encode("ascii") + bytes(buf))

        hit = rg.find_steam_play_button(ppm_path)
        self.assertIsNotNone(hit)
        self.assertEqual(hit["method"], "green-button")
        self.assertAlmostEqual(hit["x"], 582, delta=2)
        self.assertAlmostEqual(hit["y"], 443, delta=2)

        # click_steam_ui_play prefers the green button over a bogus 9 px
        # "READY TO PLAY" OCR badge in the top-right header.
        clicks = []

        class GreenPlatform:
            def shot(self, out_path):
                with open(ppm_path, "rb") as src, open(out_path, "wb") as dst:
                    dst.write(src.read())

            def click(self, x, y, settle=0.35):
                clicks.append((x, y))

        bogus_badge = {"word": "PLAY", "x": 1200, "y": 185,
                       "box": [1188, 181, 25, 9], "conf": 93.6}
        badge_only_ocr = lambda _png, pats: (
            bogus_badge if any("play" in p for p in pats) else None
        )
        app = {"appid": 1716740, "name": "Starfield", "installdir": "Starfield"}
        with mock.patch.object(rg, "ocr_find_word", side_effect=badge_only_ocr), \
             mock.patch.object(rg.time, "sleep", return_value=None):
            res = rg.click_steam_ui_play(
                GreenPlatform(), app, ev, scratch, "launch", wait_s=0.0, poll_s=0.0)
        self.assertIsNotNone(res)
        self.assertEqual(res["method"], "green-button")
        self.assertEqual(clicks, [(res["x"], res["y"])])

        # Without a green button, the tiny 9 px "READY TO PLAY" header badge
        # must be rejected rather than falsely clicked.
        class BlankPlatform:
            def shot(self, out_path):
                write_ppm(out_path, 16, 12, (20, 20, 20))

            def click(self, x, y, settle=0.35):
                clicks.append((x, y))

        clicks.clear()
        with mock.patch.object(rg, "ocr_find_word", side_effect=badge_only_ocr), \
             mock.patch.object(rg.time, "sleep", return_value=None):
            miss = rg.click_steam_ui_play(
                BlankPlatform(), app, ev, scratch, "launch", wait_s=0.0, poll_s=0.0)
        self.assertIsNone(miss)
        self.assertEqual(clicks, [])

        # On Steam Library Home (no green button yet), "Play Next" shelf OCR
        # must be rejected AND the game title in the sidebar clicked first.
        play_next_words = [
            {"text": "Play", "conf": 56.0, "left": 942, "top": 506, "width": 28, "height": 29, "line": "1"},
            {"text": "Next", "conf": 96.9, "left": 977, "top": 506, "width": 33, "height": 25, "line": "1"},
        ]
        play_next_hit = {"word": "Play", "x": 956, "y": 520,
                         "box": [942, 506, 28, 29], "conf": 56.0}
        self.assertTrue(rg._is_false_play_ocr_phrase(play_next_words, play_next_hit["box"]))
        self.assertTrue(rg._is_false_play_ocr_phrase(
            [{"text": "Ready", "conf": 96.0, "left": 944, "top": 607, "width": 36, "height": 13},
             {"text": "to", "conf": 96.0, "left": 985, "top": 608, "width": 11, "height": 9}],
            [1002, 607, 24, 15],
        ))
        self.assertFalse(rg._is_false_play_ocr_phrase(
            [{"text": "PLAY", "conf": 95.0, "left": 980, "top": 505, "width": 52, "height": 22}],
            [980, 505, 52, 22],
        ))

        clicks.clear()
        shot_idx = [0]

        class LibHomeToGamePlatform:
            def shot(self, out_path):
                if shot_idx[0] == 0:
                    write_ppm(out_path, 16, 12, (20, 20, 20))
                else:
                    with open(ppm_path, "rb") as src, open(out_path, "wb") as dst:
                        dst.write(src.read())
                shot_idx[0] += 1

            def click(self, x, y, settle=0.35):
                clicks.append((x, y))

        def libhome_ocr(_png, pats):
            joined = " ".join(pats)
            if "play" in joined:
                return play_next_hit
            if "Starfield" in joined:
                return {"word": "Starfield", "x": 716, "y": 457,
                        "box": [692, 452, 49, 10], "conf": 88.7}
            return None

        with mock.patch.object(rg, "ocr_find_word", side_effect=libhome_ocr), \
             mock.patch.object(rg, "ocr_words", return_value=play_next_words), \
             mock.patch.object(rg.time, "sleep", return_value=None):
            res2 = rg.click_steam_ui_play(
                LibHomeToGamePlatform(), app, ev, scratch, "launch", wait_s=0.0, poll_s=0.0)
        self.assertIsNotNone(res2)
        self.assertEqual(res2["method"], "green-button")
        self.assertEqual(clicks, [(716, 457), (res2["x"], res2["y"])])

        # Even if title is absent on Library Home, "Play Next" is rejected.
        clicks.clear()
        with mock.patch.object(rg, "ocr_find_word", side_effect=lambda _p, pats: (
                play_next_hit if any("play" in p for p in pats) else None)), \
             mock.patch.object(rg, "ocr_words", return_value=play_next_words), \
             mock.patch.object(rg.time, "sleep", return_value=None):
            miss2 = rg.click_steam_ui_play(
                BlankPlatform(), app, ev, scratch, "launch", wait_s=0.0, poll_s=0.0)
        self.assertIsNone(miss2)
        self.assertEqual(clicks, [])

    def test_phase_save_supports_steam_ui_relaunch(self):
        from unittest import mock

        ev = os.path.join(self.tmp, "ev-save")
        os.makedirs(ev)
        open(os.path.join(ev, "serial.log"), "wb").close()
        app = {"appid": 1716740, "name": "Starfield", "installdir": "Starfield", "exes": []}

        class StubPlatform:
            vm = "2716741"
            cfg = {"clone_dir": None}

            def __init__(self):
                self.serial_stopped = 0

            def serial_start(self, tag, evidence=None):
                return {"connected": True, "offset": 0}

            def serial_stop(self, cap, evidence=None, phase=None):
                self.serial_stopped += 1
                return {"connected": True, "bytes": 42, "offset": 0}

            def scan_serial(self, path, since=0):
                return {"match_count": 0, "lines": [], "bytes": 42}

            def reboot_guest(self, timeout=300, evidence=None):
                return {"method": "qm-reset", "ping_up": {"ok": True},
                        "ping_down_after_s": 1.0, "ping_up_after_s": 5.0, "total_s": 5.0}

            def wait_steam(self, timeout=8):
                return {"ok": False, "after_s": 0.1}

            def host_e2fsck(self, evidence, timeout=1800):
                return {"ok": True, "rc": 0, "disk": "/tmp/fake.qcow2",
                        "method": "host-e2fsck-copy", "ping_up": {"ok": True},
                        "steam_up": {"ok": False}, "duration_s": 2.0}

            def shot(self, out_path):
                write_ppm(out_path, 16, 12, (60, 80, 100))

            def audio_probe(self, evidence, appid):
                return {"disposition": "SILENT", "measured_at": "2026-12-26T00:00:00Z"}

        def make_verdict():
            return {
                "schema": rg.SCHEMA_VERDICT,
                "appid": 1716740,
                "title": "Starfield",
                "track": "windows",
                "phases": {
                    "install": {"status": "PASS"},
                    "launch": {"status": "PASS", "checks": {"method": "steam-ui"}},
                    "play": {"status": "PASS"},
                    "save": {"status": "NOT_RUN"},
                },
                "blockers": [],
            }

        save_snap = {"ok": True, "found": True, "paths": [
            {"path": "/home/hobby/Saves", "reason": "explicit", "exists": True,
             "files": 1, "bytes": 128, "digest": "abc123"}]}
        intact_ok = {k: True for k in (
            "content_digest_match", "content_files_match", "content_bytes_match",
            "acf_stateflags_installed", "acf_buildid_match", "launch_exes_sha256_match")}
        win_ok = {"ok": True, "elapsed_s": 14.5,
                  "stats": {"width": 16, "height": 12, "mean_luma": 80.0,
                            "nonblack_fraction": 1.0, "is_black": False},
                  "diff_vs_pre": {"distinct": True, "changed_fraction": 0.5, "mean_abs_diff": 40.0},
                  "screenshot": {"file": "20_save_relaunch.png"}}
        args = type("A", (), {
            "method": "", "direct": "", "save_path": "/home/hobby/Saves",
            "reboot_timeout": 60, "launch_timeout": 180})()

        # 1) Inherited method="steam-ui" from launch phase succeeds cleanly.
        pl = StubPlatform()
        v = make_verdict()
        ui_hit = {"word": "PLAY", "x": 400, "y": 500, "conf": 99.0}
        with mock.patch.dict(os.environ, {"HGOS_SAVE_SETTLE_S": "0"}), \
             mock.patch.object(rg, "locate_saves", return_value=save_snap), \
             mock.patch.object(rg, "ensure_steam", return_value={"ok": True, "already_running": False}), \
             mock.patch.object(rg, "click_steam_ui_play", return_value=ui_hit) as m_click, \
             mock.patch.object(rg, "wait_for_game_window", return_value=win_ok), \
             mock.patch.object(rg, "find_game_procs", return_value=[{"pid": 77, "cmd": "Starfield.exe"}]), \
             mock.patch.object(rg, "check_install_intact", return_value=intact_ok), \
             mock.patch.object(rg, "ocr_text", return_value=""), \
             mock.patch.object(rg.time, "sleep", return_value=None):
            rc = rg.phase_save(args, pl, app, ev, v)
        self.assertEqual(rc, 0)
        self.assertEqual(v["phases"]["save"]["status"], "PASS")
        self.assertEqual(v["verdict"], "PASS")
        self.assertEqual(v["phases"]["save"]["checks"]["relaunch_method"], "steam-ui")
        self.assertEqual(v["phases"]["save"]["checks"]["relaunch_steam_ui_click"], ui_hit)
        self.assertEqual(m_click.call_count, 1)
        self.assertEqual(m_click.call_args.kwargs["wait_s"], 180.0)
        self.assertTrue(m_click.call_args.kwargs["pre_ppm_out"])
        self.assertEqual(pl.serial_stopped, 1)

        # 2) OCR miss in steam-ui fails cleanly and still stops serial capture.
        pl2 = StubPlatform()
        v2 = make_verdict()
        with mock.patch.dict(os.environ, {"HGOS_SAVE_SETTLE_S": "0"}), \
             mock.patch.object(rg, "locate_saves", return_value=save_snap), \
             mock.patch.object(rg, "ensure_steam", return_value={"ok": True, "already_running": True}), \
             mock.patch.object(rg, "click_steam_ui_play", return_value=None) as m_click2, \
             mock.patch.object(rg, "ocr_text", return_value=""), \
             mock.patch.object(rg.time, "sleep", return_value=None):
            rc2 = rg.phase_save(args, pl2, app, ev, v2)
        self.assertEqual(rc2, 1)
        self.assertEqual(v2["phases"]["save"]["status"], "FAIL")
        self.assertIn("could not locate a Play button", v2["phases"]["save"]["detail"])
        self.assertEqual(m_click2.call_args.kwargs["wait_s"], 15.0)
        self.assertEqual(pl2.serial_stopped, 1)

    def test_ensure_steam_clears_stale_locks_and_skips_bootstrap(self):
        ev = os.path.join(self.tmp, "ev-ensure")
        os.makedirs(ev)
        cmds = []

        class StubGuest:
            def run(self, script, timeout=60):
                cmds.append(script)
                if "hobbyos-session.env" in script:
                    return {"code": 0, "out": "READY\n"}
                return {"code": 0, "out": "started\n"}

        class StubPlatform:
            guest = StubGuest()

            def procs(self):
                return []

            def wait_steam(self, timeout=150):
                return {"ok": True, "after_s": 4.2}

        res = rg.ensure_steam(StubPlatform(), ev, timeout=150)
        self.assertTrue(res["ok"])
        self.assertFalse(res["already_running"])
        start_cmds = [c for c in cmds if "hobbyos-launch-steam" in c]
        self.assertEqual(len(start_cmds), 1)
        cmd = start_cmds[0]
        for tok in ("/home/hobby/.steam/steam.pid", "/home/hobby/.steam/steam.pipe",
                    "/home/hobby/.steam/steam.token", "/home/hobby/.steampid",
                    "-skipinitialbootstrap", "-noverifyfiles"):
            self.assertIn(tok, cmd)


if __name__ == "__main__":
    unittest.main()
