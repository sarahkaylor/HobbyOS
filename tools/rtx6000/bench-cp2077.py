#!/usr/bin/env python3
"""tools/rtx6000/bench-cp2077.py — Cyberpunk 2077 built-in benchmark automation.

Navigates from PRESS ... TO CONTINUE / Main Menu -> SETTINGS -> GRAPHICS ->
RUN BENCHMARK ('b') -> Confirm ('Return') -> waits for summary.json and asserts
averageFps >= --min-fps (default 60.0).

Supports two backends:
  --mode x11   Drive local/Xorg window on VM 210 using xdotool + scrot/xwd + tesseract
  --mode qmp   Drive HobbyOS QEMU guest on VM 211 using QMP screendump + send-key + tesseract
"""
import argparse
import glob
import json
import os
import re
import socket
import subprocess
import sys
import time

PRESS_CONT_RX = re.compile(r"PRESS\b.{0,24}\bTO\s+CONTINUE", re.I | re.S)
MENU_WORDS = ("NEW GAME", "LOAD GAME", "CONTINUE", "SETTINGS", "CREDITS", "QUIT GAME", "MODS", "ADDITIONAL")
BENCH_PROMPT_RX = re.compile(r"BENCHMARK|graphics|display|benchmark", re.I)
CONFIRM_RX = re.compile(r"benchmark|confirm|proceed|start", re.I)


class QmpClient:
    def __init__(self, sock_path):
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.s.settimeout(30.0)
        self.s.connect(sock_path)
        self.buf = b""
        self._recv()
        self.cmd("qmp_capabilities")

    def _recv(self):
        while b"\n" not in self.buf:
            chunk = self.s.recv(4096)
            if not chunk:
                raise RuntimeError("QMP EOF")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line.decode("utf-8", "replace"))

    def cmd(self, execute, **arguments):
        req = {"execute": execute}
        if arguments:
            req["arguments"] = arguments
        self.s.sendall((json.dumps(req) + "\n").encode())
        while True:
            msg = self._recv()
            if "return" in msg:
                return msg["return"]
            if "error" in msg:
                raise RuntimeError(f"QMP error: {msg['error']}")

    def key(self, qcode, hold_ms=140):
        self.cmd("send-key", keys=[{"type": "qcode", "data": qcode}], **{"hold-time": hold_ms})

    def screendump(self, ppm_path):
        self.cmd("screendump", filename=ppm_path)


def ocr_image(path):
    if subprocess.call(["which", "tesseract"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) != 0:
        return ""
    res = subprocess.run(["tesseract", path, "stdout", "--psm", "11"],
                         capture_output=True, text=True, timeout=30)
    return res.stdout or ""


def find_x11_target():
    for pattern in ("Cyberpunk 2077", "Cyberpunk", ".*"):
        try:
            ids = subprocess.check_output(
                ["xdotool", "search", "--onlyvisible", "--name", pattern],
                stderr=subprocess.DEVNULL, text=True
            ).split()
            for wid in ids:
                try:
                    name = subprocess.check_output(
                        ["xdotool", "getwindowname", wid],
                        stderr=subprocess.DEVNULL, text=True
                    ).strip()
                    if "Cyberpunk" in name:
                        return wid
                except Exception:
                    pass
            if ids and pattern == ".*":
                return ids[-1]
        except Exception:
            pass
    return ""


_X11_FOCUSED_WIN = None


def capture_x11(out_png):
    win = find_x11_target()
    targets = ([win] if win else []) + ["root"]
    if subprocess.call(["which", "import"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) == 0:
        for t in targets:
            if subprocess.call(["import", "-window", t, out_png],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) == 0:
                return True
    if subprocess.call(["which", "xwd"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) == 0 and \
       subprocess.call(["which", "convert"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) == 0:
        for t in targets:
            flag = ["-id", t] if t != "root" else ["-root"]
            p1 = subprocess.Popen(["xwd", "-silent"] + flag, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
            p2 = subprocess.run(["convert", "xwd:-", out_png], stdin=p1.stdout,
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            p1.wait()
            if p1.returncode == 0 and p2.returncode == 0:
                return True
    if subprocess.call(["which", "scrot"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) == 0:
        if subprocess.call(["scrot", "-o", out_png],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) == 0:
            return True
    return False


def send_key_x11(key_name):
    # Map common qcodes -> X11 keysyms for xdotool
    # NOTE: Avoid windowactivate/mousemove under headless Weston Xwayland (can
    # trigger an Xwayland segfault); the single launched game window has focus.
    keymap = {"spc": "space", "ret": "Return", "down": "Down", "up": "Up",
              "esc": "Escape", "3": "3", "b": "b"}
    xs = keymap.get(key_name, key_name)
    subprocess.check_call(["xdotool", "key", "--delay", "250", xs])


def find_latest_summary(search_roots, start_mtime):
    matches = []
    for root in search_roots:
        if not root or not os.path.isdir(root):
            continue
        for p in glob.glob(os.path.join(root, "**", "summary.json"), recursive=True):
            try:
                st = os.stat(p)
                if st.st_mtime >= start_mtime:
                    matches.append((st.st_mtime, p))
            except OSError:
                pass
    if not matches:
        return None
    matches.sort()
    return matches[-1][1]


def parse_summary(path):
    with open(path, "r", encoding="utf-8") as f:
        d = json.load(f)
    # Cyberpunk 2077 summary.json puts metrics in top-level or "Data" dict
    data = d.get("Data", d)
    avg = data.get("averageFps") or data.get("AverageFps") or data.get("avg_fps")
    mn = data.get("minFps") or data.get("MinFps")
    mx = data.get("maxFps") or data.get("MaxFps")
    frames = data.get("frameNumber") or data.get("frameCount") or data.get("FrameCount")
    return {
        "path": path,
        "averageFps": float(avg) if avg is not None else None,
        "minFps": float(mn) if mn is not None else None,
        "maxFps": float(mx) if mx is not None else None,
        "frameCount": int(frames) if frames is not None else None,
        "raw": d,
    }


def parse_ocr_results(txt, shot_path):
    """Parse Cyberpunk 2077 on-screen benchmark results card via OCR."""
    if not re.search(r"AVERAGE\s+FPS|BENCHMARK\s+RESULTS", txt, re.I):
        return None
    def grab(pattern, cast=float):
        m = re.search(pattern, txt, re.I | re.S)
        if not m:
            return None
        try:
            return cast(m.group(1))
        except ValueError:
            return None
    avg = grab(r"AVERAGE\s+FPS\D{0,24}([0-9]+(?:\.[0-9]+)?)")
    if avg is None:
        return None
    mn = grab(r"MIN\s+FPS\D{0,24}([0-9]+(?:\.[0-9]+)?)")
    mx = grab(r"MAX\s+FPS\D{0,24}([0-9]+(?:\.[0-9]+)?)")
    frames = grab(r"NUMBER\s+OF\s+FRAMES\D{0,24}([0-9]+)", int)
    return {
        "path": shot_path,
        "averageFps": avg,
        "minFps": mn,
        "maxFps": mx,
        "frameCount": frames,
        "raw": {"ocr": txt},
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mode", choices=["x11", "qmp"], required=True)
    ap.add_argument("--qmp", help="Path to QMP unix socket (for --mode qmp)")
    ap.add_argument("--results-dir", action="append", default=[],
                    help="Root(s) to scan for benchmarkResults/*/summary.json")
    ap.add_argument("--ocr-results", action="store_true",
                    help="Also poll screendump OCR for the results screen when summary.json is inside a guest disk")
    ap.add_argument("--out", default="/tmp/cp2077-bench")
    ap.add_argument("--menu-timeout", type=int, default=240)
    ap.add_argument("--bench-timeout", type=int, default=240)
    ap.add_argument("--min-fps", type=float, default=60.0)
    args = ap.parse_args()

    os.makedirs(args.out, exist_ok=True)
    t_start = time.time()
    qmp = QmpClient(args.qmp) if args.mode == "qmp" else None

    def shot(tag):
        if args.mode == "qmp":
            p = os.path.join(args.out, f"{tag}.ppm")
            qmp.screendump(p)
            return p, ocr_image(p)
        else:
            p = os.path.join(args.out, f"{tag}.png")
            if not capture_x11(p):
                return p, ""
            return p, ocr_image(p)

    def send(k):
        if args.mode == "qmp":
            qmp.key(k)
        else:
            send_key_x11(k)

    # 1. Wait for PRESS TO CONTINUE or main menu
    deadline = time.time() + args.menu_timeout
    last_press_t = 0.0
    in_menu = False
    menu_up = ""
    idx = 0
    while time.time() < deadline:
        idx += 1
        _, txt = shot(f"wait_{idx:03d}")
        up = txt.upper()
        hits = sum(1 for w in MENU_WORDS if w in up)
        if hits >= 2:
            print(f"[cp2077-bench] Main menu detected ({hits} words)", flush=True)
            in_menu = True
            menu_up = up
            break
        if (PRESS_CONT_RX.search(txt) or (time.time() - t_start > 50 and idx % 3 == 0)) \
                and (time.time() - last_press_t >= 8.0):
            print("[cp2077-bench] Sending Space for PRESS TO CONTINUE", flush=True)
            send("spc")
            last_press_t = time.time()
            time.sleep(3.0)
            continue
        time.sleep(2.5)

    if not in_menu:
        print("[cp2077-bench] ERROR: main menu never appeared", file=sys.stderr)
        return 1

    # 2. Navigate Main Menu -> SETTINGS cleanly without touching QUIT GAME.
    # Tapping Up 7 times parks reliably at the top tile (above CONTINUE / NEW GAME);
    # from there 4 Downs lands on SETTINGS (when CONTINUE exists; 3 when absent).
    in_settings = False
    SETTINGS_WORDS = ("GAMEPLAY", "GRAPHICS", "CONTROLS", "VIDEO", "INTERFACE",
                      "AUDIO", "LANGUAGE", "ACCESSIBILITY", "KEY BINDINGS")
    LOAD_RX = re.compile(r"Collapse\s*groups|Expand\s*groups|Cross\s*Progression", re.I)
    CREDITS_RX = re.compile(r"PONDSMITH|BADOWSKI|TOMASZKIEWICZ|STUDIOS", re.I)
    for attempt, taps in enumerate((3, 4)):
        for _ in range(7):
            send("up")
            time.sleep(0.30)
        for _ in range(taps):
            send("down")
            time.sleep(0.50)
        send("ret")
        time.sleep(2.0)
        _, stxt = shot(f"settings_try_{attempt}")
        sup = stxt.upper()
        hits = sum(1 for w in SETTINGS_WORDS if w in sup)
        if hits >= 2 and not CREDITS_RX.search(stxt):
            print(f"[cp2077-bench] Entered SETTINGS on attempt {attempt} (taps={taps}, {hits} tabs)", flush=True)
            in_settings = True
            break
        print(f"[cp2077-bench] Attempt {attempt} (taps={taps}) not SETTINGS, pressing Esc", flush=True)
        send("esc")
        time.sleep(1.5)
    if not in_settings:
        print("[cp2077-bench] ERROR: failed to enter SETTINGS", file=sys.stderr)
        return 1

    # 3. Switch to GRAPHICS tab ('3' until BENCHMARK / PRESET visible) and run ('b' + Return)
    for _ in range(6):
        send("3")
        time.sleep(0.7)
        _, gtxt = shot("graphics_tab")
        if re.search(r"RUN\s*BENCHMARK|TEXTURE\s*QUALITY|QUICK\s*PRESET", gtxt, re.I):
            break
    send("b")
    time.sleep(1.8)
    shot("bench_confirm")
    send("ret")

    # 4. Wait for summary.json (or on-screen OCR results card when --ocr-results is set)
    bench_deadline = time.time() + args.bench_timeout
    summary_path = None
    ocr_res = None
    use_ocr = args.ocr_results or (args.mode == "qmp" and not args.results_dir)
    poll_idx = 0
    while time.time() < bench_deadline:
        summary_path = find_latest_summary(args.results_dir, t_start - 5)
        if summary_path:
            break
        if use_ocr and poll_idx >= 18 and (poll_idx % 2 == 0):
            sp, stxt = shot("bench_results")
            ocr_res = parse_ocr_results(stxt, sp)
            if ocr_res:
                break
        poll_idx += 1
        time.sleep(3.0)

    if not summary_path and not ocr_res:
        shot("bench_timeout")
        print("[cp2077-bench] ERROR: timed out waiting for benchmarkResults/*/summary.json or OCR results",
              file=sys.stderr)
        return 1

    res = parse_summary(summary_path) if summary_path else ocr_res
    print(f"[cp2077-bench] summary={res['path']} avg={res['averageFps']} "
          f"min={res['minFps']} max={res['maxFps']} frames={res['frameCount']}",
          flush=True)
    if res["averageFps"] is None or res["averageFps"] < args.min_fps:
        print(f"[cp2077-bench] FAIL: averageFps {res['averageFps']} < {args.min_fps}",
              file=sys.stderr)
        return 1
    print(f"[cp2077-bench] PASS: averageFps {res['averageFps']:.2f} >= {args.min_fps:.1f}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
