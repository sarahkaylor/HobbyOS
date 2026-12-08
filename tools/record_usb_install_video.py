#!/usr/bin/env python3
"""Record a full end-to-end video of the HobbyOS USB installer & installed OS boot.

Phase 1: Boots QEMU (ARM64 UEFI + HVF + VirtIO-GPU/Keyboard) from hobbyos-usb.img
         with a blank target.img as /dev/disk1, interactively drives the full 8-step
         ncursesw installation wizard via QMP send-key while capturing ~5 fps
         QMP screendumps, and waits for clean poweroff.
Phase 2: Verifies target.img (GPT + fsck.fat -n + e2fsck -fn), inserts a brief
         transition slate, detaches hobbyos-usb.img completely, and boots QEMU
         from target.img alone until the HobbyOS graphical desktop renders.
Phase 3: Normalizes all frames to 1920x1080, encodes an H.264 MP4 video via
         ffmpeg, and saves keyframe PNGs for visual inspection.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib

SECTOR_SIZE = 512
P1_START_LBA = 2048
P1_SECTORS = 131072
P2_START_LBA = 133120

TARGET_W = 1920
TARGET_H = 1080
FPS = 5
FRAME_INTERVAL = 1.0 / FPS


def find_tool(names: list[str], extra_dirs: list[str] | None = None) -> str | None:
    dirs = [
        "/opt/homebrew/opt/e2fsprogs/sbin",
        "/opt/homebrew/opt/e2fsprogs/bin",
        "/opt/homebrew/bin",
        "/opt/homebrew/sbin",
        "/usr/local/bin",
        "/usr/bin",
        "/bin",
    ]
    if extra_dirs:
        dirs = extra_dirs + dirs
    path_str = os.pathsep.join(dirs + [os.environ.get("PATH", "")])
    for name in names:
        hit = shutil.which(name, path=path_str)
        if hit:
            return hit
    return None


def read_ppm(path: str) -> tuple[int, int, bytes] | None:
    try:
        data = open(path, "rb").read()
    except OSError:
        return None
    if not data.startswith(b"P6"):
        return None
    i = 2
    tokens: list[bytes] = []
    n = len(data)
    while len(tokens) < 3 and i < n:
        while i < n and data[i] in b" \t\r\n":
            i += 1
        if i < n and data[i] == ord("#"):
            while i < n and data[i] != ord("\n"):
                i += 1
            continue
        start = i
        while i < n and data[i] not in b" \t\r\n#":
            i += 1
        if i > start:
            tokens.append(data[start:i])
    if len(tokens) < 3 or i >= n:
        return None
    # Single whitespace byte after maxval
    i += 1
    try:
        w = int(tokens[0])
        h = int(tokens[1])
        maxval = int(tokens[2])
    except ValueError:
        return None
    if maxval != 255 or w <= 0 or h <= 0:
        return None
    rgb = data[i : i + w * h * 3]
    if len(rgb) < w * h * 3:
        return None
    return w, h, rgb


def write_ppm(path: str, w: int, h: int, rgb: bytes) -> None:
    with open(path, "wb") as f:
        f.write(f"P6\n{w} {h}\n255\n".encode("ascii"))
        f.write(rgb)


def ppm_to_png(ppm_path: str, png_path: str) -> None:
    parsed = read_ppm(ppm_path)
    if not parsed:
        raise RuntimeError(f"Invalid PPM: {ppm_path}")
    w, h, rgb = parsed
    stride = w * 3
    scanlines = b"".join(b"\x00" + rgb[y * stride : (y + 1) * stride] for y in range(h))

    def chunk(tag: bytes, payload: bytes) -> bytes:
        return (
            struct.pack(">I", len(payload))
            + tag
            + payload
            + struct.pack(">I", zlib.crc32(tag + payload) & 0xFFFFFFFF)
        )

    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    idat = zlib.compress(scanlines, level=6)
    with open(png_path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n")
        f.write(chunk(b"IHDR", ihdr))
        f.write(chunk(b"IDAT", idat))
        f.write(chunk(b"IEND", b""))


def normalize_ppm(path: str, ffmpeg_bin: str) -> None:
    parsed = read_ppm(path)
    if not parsed:
        return
    w, h, _ = parsed
    if w == TARGET_W and h == TARGET_H:
        return
    tmp = path + ".norm.ppm"
    # Scale while preserving aspect ratio and pad to exact 1920x1080
    vf = (
        f"scale={TARGET_W}:{TARGET_H}:force_original_aspect_ratio=decrease,"
        f"pad={TARGET_W}:{TARGET_H}:(ow-iw)/2:(oh-ih)/2:color=0x0C1018"
    )
    res = subprocess.run(
        [ffmpeg_bin, "-y", "-loglevel", "error", "-i", path, "-vf", vf, tmp],
        capture_output=True,
    )
    if res.returncode == 0 and os.path.isfile(tmp):
        os.replace(tmp, path)
    elif os.path.isfile(tmp):
        os.remove(tmp)


def analyze_frame(ppm_path: str) -> dict[str, object]:
    """Inspect rendered framebuffer PPM pixels for UI state detection."""
    parsed = read_ppm(ppm_path)
    if not parsed:
        return {"valid": False}
    w, h, rgb = parsed

    def px(x: int, y: int) -> tuple[int, int, int]:
        if x < 0 or y < 0 or x >= w or y >= h:
            return (0, 0, 0)
        off = (y * w + x) * 3
        return (rgb[off], rgb[off + 1], rgb[off + 2])

    top_left = px(12, 8)
    left_margin = px(12, h // 2)

    # Sample coarse grid across dialog region for UI palette signatures:
    # Blue backdrop: (26, 75, 140), Panel white: (211, 215, 207),
    # Red warn: (204, 36, 29), Cyan progress: (42, 161, 179), Green OK: (38, 162, 105)
    blue_cnt = 0
    panel_cnt = 0
    red_cnt = 0
    cyan_cnt = 0
    green_cnt = 0
    non_black = 0

    for y in range(24, h - 24, 16):
        row_off = y * w * 3
        for x in range(24, w - 24, 16):
            off = row_off + x * 3
            r, g, b = rgb[off], rgb[off + 1], rgb[off + 2]
            if r > 20 or g > 20 or b > 25:
                non_black += 1
            if abs(r - 26) <= 8 and abs(g - 75) <= 8 and abs(b - 140) <= 8:
                blue_cnt += 1
            elif abs(r - 211) <= 8 and abs(g - 215) <= 8 and abs(b - 207) <= 8:
                panel_cnt += 1
            elif abs(r - 204) <= 10 and abs(g - 36) <= 10 and abs(b - 29) <= 10:
                red_cnt += 1
            elif abs(r - 42) <= 10 and abs(g - 161) <= 10 and abs(b - 179) <= 10:
                cyan_cnt += 1
            elif abs(r - 38) <= 10 and abs(g - 162) <= 10 and abs(b - 105) <= 10:
                green_cnt += 1

    # Fine-scan green pixels (normal or bold/bright green) in upper panel band where [VERIFIED] sits
    fine_green = 0
    for y in range(int(h * 0.34), int(h * 0.50), 2):
        row_off = y * w * 3
        for x in range(int(w * 0.30), int(w * 0.68), 2):
            off = row_off + x * 3
            r, g, b = rgb[off], rgb[off + 1], rgb[off + 2]
            if (abs(r - 38) <= 12 and abs(g - 162) <= 12 and abs(b - 105) <= 12) or (
                abs(r - 51) <= 12 and abs(g - 209) <= 12 and abs(b - 122) <= 12
            ):
                fine_green += 1

    # Fine-scan cyan progress bar band (only present during tui_progress_view)
    fine_cyan = 0
    for y in range(int(h * 0.36), int(h * 0.62), 4):
        row_off = y * w * 3
        for x in range(int(w * 0.22), int(w * 0.78), 4):
            off = row_off + x * 3
            r, g, b = rgb[off], rgb[off + 1], rgb[off + 2]
            if abs(r - 42) <= 10 and abs(g - 161) <= 10 and abs(b - 179) <= 10:
                fine_cyan += 1

    return {
        "valid": True,
        "w": w,
        "h": h,
        "top_left": top_left,
        "left_margin": left_margin,
        "curses_active": (blue_cnt >= 30 and panel_cnt >= 30),
        "warn_red": (red_cnt >= 20),
        "progress_cyan": (fine_cyan >= 15),
        "complete_verified": (blue_cnt >= 30 and panel_cnt >= 30 and fine_cyan == 0 and fine_green >= 20),
        "non_black": non_black,
        "blue_cnt": blue_cnt,
        "panel_cnt": panel_cnt,
        "red_cnt": red_cnt,
        "cyan_cnt": cyan_cnt,
        "fine_cyan": fine_cyan,
        "fine_green": fine_green,
        "hash": zlib.crc32(rgb[::97]) & 0xFFFFFFFF,
    }


def _load_font8x8() -> list[list[int]]:
    font_h = os.path.join(
        os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
        "src", "user_include", "graphics", "font.h",
    )
    glyphs: list[list[int]] = []
    if os.path.isfile(font_h):
        txt = open(font_h, "r", encoding="utf-8", errors="ignore").read()
        for m in re.finditer(r"\{((?:0x[0-9A-Fa-f]{2}\s*,?\s*){8})\}", txt):
            vals = [int(x, 16) for x in re.findall(r"0x[0-9A-Fa-f]{2}", m.group(1))]
            if len(vals) == 8:
                glyphs.append(vals)
    return glyphs


def _draw_bitmap_text(
    buf: bytearray, w: int, h: int, text: str, y0: int, scale: int, color: tuple[int, int, int], glyphs: list[list[int]]
) -> None:
    if len(glyphs) < 96:
        return
    adv = 8 * scale
    total_w = len(text) * adv
    x0 = max(0, (w - total_w) // 2)
    cr, cg, cb = color
    for idx, ch in enumerate(text):
        code = ord(ch)
        if code < 32 or code >= 128:
            code = 32
        rows = glyphs[code - 32]
        gx = x0 + idx * adv
        for r in range(8):
            bits = rows[r]
            for c in range(8):
                if bits & (0x80 >> c):
                    for sy in range(scale):
                        py = y0 + r * scale + sy
                        if py < 0 or py >= h:
                            continue
                        for sx in range(scale):
                            px = gx + c * scale + sx
                            if 0 <= px < w:
                                off = (py * w + px) * 3
                                buf[off] = cr
                                buf[off + 1] = cg
                                buf[off + 2] = cb


def make_transition_ppm(path: str, title: str, subtitle: str) -> None:
    """Create a 1920x1080 dark slate transition card with crisp bitmap text."""
    bg_row = bytes([16, 24, 38]) * TARGET_W
    accent_row = bytes([42, 161, 179]) * TARGET_W
    card_row = (
        bytes([16, 24, 38]) * 260
        + bytes([28, 42, 66]) * (TARGET_W - 520)
        + bytes([16, 24, 38]) * 260
    )
    bar_row = (
        bytes([16, 24, 38]) * 260
        + bytes([42, 161, 179]) * (TARGET_W - 520)
        + bytes([16, 24, 38]) * 260
    )
    buf = bytearray()
    for y in range(TARGET_H):
        if 410 <= y < 416 or 664 <= y < 670:
            buf.extend(bar_row)
        elif 416 <= y < 664:
            buf.extend(card_row)
        elif y < 8 or y >= TARGET_H - 8:
            buf.extend(accent_row)
        else:
            buf.extend(bg_row)

    glyphs = _load_font8x8()
    _draw_bitmap_text(buf, TARGET_W, TARGET_H, title, 480, 4, (255, 255, 255), glyphs)
    _draw_bitmap_text(buf, TARGET_W, TARGET_H, subtitle, 565, 3, (168, 218, 220), glyphs)
    write_ppm(path, TARGET_W, TARGET_H, bytes(buf))


class QmpClient:
    def __init__(self, sock_path: str, timeout: float = 15.0):
        deadline = time.monotonic() + timeout
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        while True:
            try:
                self.sock.connect(sock_path)
                break
            except OSError:
                if time.monotonic() >= deadline:
                    raise TimeoutError(f"QMP socket never became ready: {sock_path}")
                time.sleep(0.05)
        self.sock.settimeout(5.0)
        self.lock = threading.Lock()
        self._buf = b""
        # Read greeting and enable capabilities
        self._read_msg()
        self.cmd("qmp_capabilities")

    def _read_msg(self) -> dict:
        while True:
            while b"\n" in self._buf:
                line, self._buf = self._buf.split(b"\n", 1)
                line = line.strip()
                if not line:
                    continue
                msg = json.loads(line.decode("utf-8", errors="replace"))
                if "event" in msg:
                    continue
                return msg
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError("QMP socket closed")
            self._buf += chunk

    def cmd(self, execute: str, arguments: dict | None = None) -> dict:
        payload = {"execute": execute}
        if arguments is not None:
            payload["arguments"] = arguments
        raw = (json.dumps(payload) + "\n").encode("utf-8")
        with self.lock:
            self.sock.sendall(raw)
            return self._read_msg()

    def screendump(self, filename: str) -> bool:
        try:
            resp = self.cmd("screendump", {"filename": filename})
            return "return" in resp
        except (OSError, EOFError, json.JSONDecodeError, TimeoutError):
            return False

    def send_key(self, qcodes: str | list[str]) -> None:
        if isinstance(qcodes, str):
            qcodes = [qcodes]
        keys = [{"type": "qcode", "data": q} for q in qcodes]
        self.cmd("send-key", {"keys": keys})

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass


class FrameRecorder:
    def __init__(self, qmp: QmpClient, frames_dir: str, start_idx: int = 0):
        self.qmp = qmp
        self.frames_dir = frames_dir
        self.idx = start_idx
        self.stop_ev = threading.Event()
        self.latest_path: str | None = None
        self.latest_info: dict[str, object] = {"valid": False}
        self.info_lock = threading.Lock()
        self.thread = threading.Thread(target=self._run, daemon=True)

    def start(self) -> None:
        self.thread.start()

    def _run(self) -> None:
        while not self.stop_ev.is_set():
            t0 = time.monotonic()
            out_path = os.path.join(self.frames_dir, f"frame_{self.idx:05d}.ppm")
            tmp_path = os.path.join(self.frames_dir, "_capture_tmp.ppm")
            if self.qmp.screendump(tmp_path) and os.path.isfile(tmp_path):
                os.replace(tmp_path, out_path)
                info = analyze_frame(out_path)
                with self.info_lock:
                    self.latest_path = out_path
                    self.latest_info = info
                self.idx += 1
            else:
                break
            dt = time.monotonic() - t0
            rem = FRAME_INTERVAL - dt
            if rem > 0:
                self.stop_ev.wait(rem)

    def get_latest(self) -> tuple[str | None, dict[str, object]]:
        with self.info_lock:
            return self.latest_path, dict(self.latest_info)

    def stop(self) -> int:
        self.stop_ev.set()
        self.thread.join(timeout=3.0)
        return self.idx


def prepare_interactive_usb(src_usb: str, dst_usb: str) -> None:
    """Copy USB image and configure Limine timeout=2 + hobbyos.installer=1 (interactive curses)."""
    shutil.copy2(src_usb, dst_usb)
    mcopy = find_tool(["mcopy"])
    if not mcopy:
        raise RuntimeError("mcopy not found")

    esp_off = P1_START_LBA * SECTOR_SIZE
    esp_size = P1_SECTORS * SECTOR_SIZE
    with tempfile.TemporaryDirectory() as td:
        esp_img = os.path.join(td, "esp.img")
        with open(dst_usb, "rb") as sf, open(esp_img, "wb") as ef:
            sf.seek(esp_off)
            ef.write(sf.read(esp_size))

        lcfg = (
            "timeout: 2\n"
            "default_entry: 1\n\n"
            "/Install HobbyOS (Curses Wizard)\n"
            "protocol: linux\n"
            "path: boot():/boot/hobbyos.bin\n"
            "cmdline: hobbyos.installer=1\n\n"
            "/Install HobbyOS (Serial Console)\n"
            "protocol: linux\n"
            "path: boot():/boot/hobbyos.bin\n"
            "cmdline: hobbyos.installer=1 hobbyos.console=serial\n\n"
            "/Try HobbyOS Live Desktop\n"
            "protocol: linux\n"
            "path: boot():/boot/hobbyos.bin\n"
        )
        lcfg_p = os.path.join(td, "limine.conf")
        with open(lcfg_p, "w", encoding="utf-8") as f:
            f.write(lcfg)

        imode_p = os.path.join(td, "INSTALL.MODE")
        with open(imode_p, "w", encoding="utf-8") as f:
            f.write("hobbyos.installer=1\n")

        env = os.environ.copy()
        env["MTOOLS_SKIP_CHECK"] = "1"
        subprocess.run([mcopy, "-o", "-i", esp_img, lcfg_p, "::/boot/limine.conf"], check=True, env=env)
        subprocess.run([mcopy, "-o", "-i", esp_img, imode_p, "::/INSTALL.MODE"], check=True, env=env)
        subprocess.run([mcopy, "-o", "-i", esp_img, imode_p, "::/boot/INSTALL.MODE"], check=True, env=env)

        with open(dst_usb, "r+b") as df, open(esp_img, "rb") as ef:
            df.seek(esp_off)
            df.write(ef.read())


def verify_installed_target(target_img: str) -> None:
    """Verify GPT + FAT16 ESP + ext4 Root on target_img using host fsck tools."""
    fsck_fat = find_tool(["fsck.fat", "dosfsck"])
    e2fsck = find_tool(["e2fsck", "fsck.ext4"])
    debugfs = find_tool(["debugfs"])
    with open(target_img, "rb") as f:
        f.seek(SECTOR_SIZE * 2)
        ents = f.read(128 * 128)
    _, _, p1_s, p1_e, _ = struct.unpack_from("<16s16sQQQ", ents, 0)
    _, _, p2_s, p2_e, _ = struct.unpack_from("<16s16sQQQ", ents, 128)
    print(f"[VIDEO] target.img GPT: p1={p1_s}..{p1_e}, p2={p2_s}..{p2_e}")

    with tempfile.TemporaryDirectory() as td:
        p1_img = os.path.join(td, "p1.img")
        p2_img = os.path.join(td, "p2.img")
        with open(target_img, "rb") as tf:
            tf.seek(p1_s * SECTOR_SIZE)
            with open(p1_img, "wb") as out:
                out.write(tf.read((p1_e - p1_s + 1) * SECTOR_SIZE))
            tf.seek(p2_s * SECTOR_SIZE)
            with open(p2_img, "wb") as out:
                out.write(tf.read((p2_e - p2_s + 1) * SECTOR_SIZE))
        if fsck_fat:
            subprocess.run([fsck_fat, "-n", p1_img], check=True)
            print("[VIDEO] target ESP fsck.fat -n: PASS")
        if e2fsck:
            subprocess.run([e2fsck, "-fn", p2_img], check=True)
            print("[VIDEO] target Root e2fsck -fn: PASS")
        if debugfs:
            hn = subprocess.check_output([debugfs, "-R", "cat /etc/hostname", p2_img], text=True, stderr=subprocess.DEVNULL).strip()
            print(f"[VIDEO] target /etc/hostname = {hn!r}")


def send_text(qmp: QmpClient, text: str, delay: float = 0.08) -> None:
    char_map = {
        "-": ["minus"],
        ".": ["dot"],
        "/": ["slash"],
        " ": ["spc"],
    }
    for ch in text:
        if "A" <= ch <= "Z":
            qmp.send_key(["shift", ch.lower()])
        elif ch in char_map:
            qmp.send_key(char_map[ch])
        else:
            qmp.send_key(ch)
        time.sleep(delay)


def wait_until(rec: FrameRecorder, pred, timeout: float, label: str) -> tuple[str, dict[str, object]]:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        path, info = rec.get_latest()
        if info.get("valid") and pred(info):
            return path or "", info
        time.sleep(0.12)
    path, info = rec.get_latest()
    raise TimeoutError(f"Timed out waiting for {label}; last info={info}, path={path}")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--usb-img", default="hobbyos-usb.img")
    ap.add_argument("--out-video", default="evidence/hobbyos_usb_install_and_boot.mp4")
    ap.add_argument("--keyframes-dir", default="evidence/install_video_keyframes")
    ap.add_argument("--target-mb", type=int, default=768)
    args = ap.parse_args()

    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    usb_src = os.path.join(root, args.usb_img) if not os.path.isabs(args.usb_img) else args.usb_img
    out_video = os.path.join(root, args.out_video) if not os.path.isabs(args.out_video) else args.out_video
    kf_dir = os.path.join(root, args.keyframes_dir) if not os.path.isabs(args.keyframes_dir) else args.keyframes_dir

    ffmpeg_bin = find_tool(["ffmpeg"])
    qemu_bin = find_tool(["qemu-system-aarch64"])
    edk2 = "/opt/homebrew/share/qemu/edk2-aarch64-code.fd"
    if not ffmpeg_bin or not qemu_bin or not os.path.isfile(edk2):
        print("Missing ffmpeg, qemu-system-aarch64, or edk2-aarch64-code.fd", file=sys.stderr)
        return 1
    if not os.path.isfile(usb_src):
        print(f"Missing USB image: {usb_src}", file=sys.stderr)
        return 1

    os.makedirs(os.path.dirname(out_video), exist_ok=True)
    os.makedirs(kf_dir, exist_ok=True)

    subprocess.run(["pkill", "-9", "-f", "qemu-system-aarch64"], stderr=subprocess.DEVNULL)

    keyframe_sources: list[tuple[str, str]] = []

    def save_kf(name: str, src_ppm: str | None) -> None:
        if src_ppm and os.path.isfile(src_ppm):
            ppm_to_png(src_ppm, os.path.join(kf_dir, name))
            keyframe_sources.append((name, src_ppm))

    with tempfile.TemporaryDirectory() as td:
        frames_dir = os.path.join(td, "frames")
        os.makedirs(frames_dir, exist_ok=True)
        usb_work = os.path.join(td, "usb_work.img")
        target_img = os.path.join(td, "target.img")
        qmp_sock = os.path.join(td, "qmp.sock")
        serial1_log = os.path.join(td, "phase1_serial.log")
        serial2_log = os.path.join(td, "phase2_serial.log")

        print("[VIDEO] Preparing interactive USB image & 768 MiB target disk...")
        prepare_interactive_usb(usb_src, usb_work)
        with open(target_img, "wb") as tf:
            tf.truncate(args.target_mb * 1024 * 1024)

        # ---- PHASE 1: Boot from USB & interactively drive curses installer ----
        cmd1 = [
            qemu_bin,
            "-M", "virt,gic-version=3,highmem=on",
            "-cpu", "host",
            "-accel", "hvf",
            "-smp", "4",
            "-m", "16384M",
            "-bios", edk2,
            "-display", "none",
            "-serial", f"file:{serial1_log}",
            "-qmp", f"unix:{qmp_sock},server,nowait",
            "-device", "virtio-gpu-device",
            "-device", "virtio-keyboard-device",
            "-device", "virtio-tablet-device",
            "-netdev", "user,id=net0",
            "-device", "virtio-net-device,netdev=net0,mac=52:54:00:12:34:56",
            "-action", "shutdown=poweroff",
            "-drive", f"if=none,file={usb_work},format=raw,id=hd0",
            "-device", "virtio-blk-device,drive=hd0,bootindex=0",
            "-drive", f"if=none,file={target_img},format=raw,id=hd1",
            "-device", "virtio-blk-device,drive=hd1,bootindex=1",
        ]

        # Intro slate (10 frames = 2.0s @ 5fps)
        intro_ppm = os.path.join(td, "intro_slate.ppm")
        make_transition_ppm(
            intro_ppm,
            "HobbyOS USB Installer (ARM64 UEFI)",
            "Booting from USB Drive into Curses Installation Wizard",
        )
        for fi in range(10):
            shutil.copy2(intro_ppm, os.path.join(frames_dir, f"frame_{fi:05d}.ppm"))
        save_kf("01_usb_boot_slate.png", intro_ppm)

        print("[VIDEO] Phase 1: Launching QEMU from USB installer...")
        proc1 = subprocess.Popen(cmd1, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        qmp1 = None
        rec1 = None
        try:
            qmp1 = QmpClient(qmp_sock, timeout=15.0)
            # Poll until curses UI renders on 1920x1080 VirtIO-GPU (skipping EDK2 black frames)
            probe_ppm = os.path.join(frames_dir, "_probe1.ppm")
            deadline = time.monotonic() + 35.0
            while time.monotonic() < deadline:
                if qmp1.screendump(probe_ppm) and analyze_frame(probe_ppm).get("curses_active"):
                    break
                time.sleep(0.15)
            else:
                raise TimeoutError("Timed out waiting for Step 1 curses UI")
            if os.path.isfile(probe_ppm):
                os.remove(probe_ppm)

            rec1 = FrameRecorder(qmp1, frames_dir, start_idx=10)
            rec1.start()
            wait_until(rec1, lambda i: bool(i["curses_active"]), 5.0, "Step 1 Welcome")
            time.sleep(1.0)
            p_step1, _ = rec1.get_latest()
            save_kf("02_wizard_step1_welcome.png", p_step1)

            # Show F1 Help briefly on Step 1
            qmp1.send_key("f1")
            time.sleep(1.0)
            p_help, _ = rec1.get_latest()
            save_kf("03_wizard_f1_help.png", p_help)
            qmp1.send_key("ret")
            time.sleep(0.5)

            # Enter -> Step 2 (Region & Keyboard)
            qmp1.send_key("ret")
            time.sleep(1.2)
            p_step2, _ = rec1.get_latest()
            save_kf("04_wizard_step2_region.png", p_step2)

            # Tab x 3 -> Next -> Step 3 (Hostname & Network)
            for _ in range(3):
                qmp1.send_key("tab")
                time.sleep(0.12)
            qmp1.send_key("ret")
            time.sleep(1.0)
            # Clear hostname ("hobbyos") with backspaces and set "hobby-pc"
            for _ in range(10):
                qmp1.send_key("backspace")
                time.sleep(0.06)
            send_text(qmp1, "hobby-pc", delay=0.07)
            time.sleep(0.8)
            p_step3, _ = rec1.get_latest()
            save_kf("05_wizard_step3_network.png", p_step3)

            # Tab x 6 -> Next -> Step 4 (Target Disk Selection)
            for _ in range(6):
                qmp1.send_key("tab")
                time.sleep(0.10)
            qmp1.send_key("ret")
            time.sleep(1.3)
            p_step4, _ = rec1.get_latest()
            save_kf("06_wizard_step4_disk_select.png", p_step4)

            # Enter -> selects /dev/disk0 -> Step 5 (Partitioning)
            qmp1.send_key("ret")
            time.sleep(0.9)
            # Switch Guided -> Custom Sizes (Right), Tab -> Swap Strategy, Space -> Swap Partition,
            # Tab x 3 -> Swap MiB, set 32 MiB
            qmp1.send_key("right")
            time.sleep(0.25)
            qmp1.send_key("tab")
            time.sleep(0.12)
            qmp1.send_key("spc")
            time.sleep(0.25)
            for _ in range(3):
                qmp1.send_key("tab")
                time.sleep(0.12)
            for _ in range(4):
                qmp1.send_key("backspace")
                time.sleep(0.07)
            send_text(qmp1, "32", delay=0.07)
            time.sleep(1.1)
            p_step5, _ = rec1.get_latest()
            save_kf("07_wizard_step5_partitioning.png", p_step5)

            # Tab -> Continue -> Step 6 (User & Desktop)
            qmp1.send_key("tab")
            time.sleep(0.15)
            qmp1.send_key("ret")
            time.sleep(0.9)
            # Tab x 2 -> User Password, type "hobby", Tab -> Confirm, type "hobby",
            # Tab -> Root Password, type "hobby", Tab -> Desktop (icewm only)
            for _ in range(2):
                qmp1.send_key("tab")
                time.sleep(0.12)
            send_text(qmp1, "hobby", delay=0.06)
            qmp1.send_key("tab")
            time.sleep(0.12)
            send_text(qmp1, "hobby", delay=0.06)
            qmp1.send_key("tab")
            time.sleep(0.12)
            send_text(qmp1, "hobby", delay=0.06)
            qmp1.send_key("tab")
            time.sleep(0.8)
            p_step6, _ = rec1.get_latest()
            save_kf("08_wizard_step6_user_desktop.png", p_step6)

            # Tab -> Next -> Step 7 (Review Summary)
            qmp1.send_key("tab")
            time.sleep(0.15)
            qmp1.send_key("ret")
            time.sleep(1.2)
            p_step7, _ = rec1.get_latest()
            save_kf("09_wizard_step7_review.png", p_step7)

            # Enter -> Red Destructive Confirmation modal
            qmp1.send_key("ret")
            p_warn, _ = wait_until(rec1, lambda i: bool(i["warn_red"]), 5.0, "Destructive YES Modal")
            time.sleep(0.6)
            send_text(qmp1, "YES", delay=0.15)
            time.sleep(0.9)
            p_warn2, _ = rec1.get_latest()
            save_kf("10_wizard_step7_confirm_yes.png", p_warn2)

            # Enter -> Step 8 (Live Install Progress!)
            qmp1.send_key("ret")
            p_prog, _ = wait_until(rec1, lambda i: bool(i["progress_cyan"]), 8.0, "Step 8 Progress")
            time.sleep(1.2)
            p_prog2, _ = rec1.get_latest()
            save_kf("11_wizard_step8_progress.png", p_prog2)

            # Wait for completion screen ([VERIFIED] green badge + no cyan bar)
            p_done, _ = wait_until(
                rec1, lambda i: bool(i["complete_verified"]), 35.0, "Step 8 Completion"
            )
            time.sleep(2.0)
            p_done2, _ = rec1.get_latest()
            save_kf("12_wizard_step8_complete.png", p_done2)

            # Select Power Off (Right -> Power Off, Enter)
            qmp1.send_key("right")
            time.sleep(0.4)
            qmp1.send_key("ret")

            proc1.wait(timeout=15.0)
            print(f"[VIDEO] Phase 1 QEMU exited cleanly (rc={proc1.returncode})")
        except Exception:
            if rec1:
                p_err, _ = rec1.get_latest()
                save_kf("99_timeout_screen.png", p_err)
            if os.path.isfile(serial1_log):
                print("--- PHASE 1 SERIAL LOG TAIL ---", file=sys.stderr)
                print(open(serial1_log, errors="ignore").read()[-3000:], file=sys.stderr)
            raise
        finally:
            if rec1:
                next_idx = rec1.stop()
            else:
                next_idx = 0
            if qmp1:
                qmp1.close()
            if proc1.poll() is None:
                proc1.kill()
                proc1.wait()

        # Verify target.img on host
        verify_installed_target(target_img)

        # ---- Insert transition slate (10 frames = 2.0s @ 5fps) ----
        print(f"[VIDEO] Captured {next_idx} Phase 1 frames; inserting transition slate...")
        slate_ppm = os.path.join(td, "slate.ppm")
        make_transition_ppm(
            slate_ppm,
            "USB Drive Removed - Rebooting from Target Disk",
            "Booting freshly installed HobbyOS directly from internal disk",
        )
        for _ in range(10):
            shutil.copy2(slate_ppm, os.path.join(frames_dir, f"frame_{next_idx:05d}.ppm"))
            next_idx += 1

        # ---- PHASE 2: Boot ONLY from target.img (USB detached) ----
        if os.path.exists(qmp_sock):
            os.remove(qmp_sock)

        cmd2 = [
            qemu_bin,
            "-M", "virt,gic-version=3,highmem=on",
            "-cpu", "host",
            "-accel", "hvf",
            "-smp", "4",
            "-m", "16384M",
            "-bios", edk2,
            "-display", "none",
            "-serial", f"file:{serial2_log}",
            "-qmp", f"unix:{qmp_sock},server,nowait",
            "-device", "virtio-gpu-device",
            "-device", "virtio-keyboard-device",
            "-device", "virtio-tablet-device",
            "-netdev", "user,id=net0",
            "-device", "virtio-net-device,netdev=net0,mac=52:54:00:12:34:56",
            "-action", "shutdown=poweroff",
            "-drive", f"if=none,file={target_img},format=raw,id=hd0",
            "-device", "virtio-blk-device,drive=hd0,bootindex=0",
        ]

        print("[VIDEO] Phase 2: Booting installed HobbyOS from target.img alone...")
        proc2 = subprocess.Popen(cmd2, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        qmp2 = None
        rec2 = None
        try:
            qmp2 = QmpClient(qmp_sock, timeout=15.0)
            # Wait for serial "Desktop starting" and active 1920x1080 graphical frame
            probe2_ppm = os.path.join(frames_dir, "_probe2.ppm")
            deadline = time.monotonic() + 30.0
            saw_desktop = False
            while time.monotonic() < deadline:
                if os.path.isfile(serial2_log):
                    stxt = open(serial2_log, errors="ignore").read()
                    if "Desktop starting" in stxt or "XSESSION" in stxt or "ICEWM" in stxt or "Mode: DESKTOP (icewm)" in stxt:
                        saw_desktop = True
                if qmp2.screendump(probe2_ppm):
                    pinfo = analyze_frame(probe2_ppm)
                    if pinfo.get("valid") and int(pinfo.get("w", 0)) == TARGET_W and int(pinfo.get("non_black", 0)) > 50:
                        if saw_desktop:
                            break
                time.sleep(0.18)
            if os.path.isfile(probe2_ppm):
                os.remove(probe2_ppm)
            if not saw_desktop:
                print("[VIDEO] warning: did not see 'Desktop starting' within 30s")

            rec2 = FrameRecorder(qmp2, frames_dir, start_idx=next_idx)
            rec2.start()
            wait_until(rec2, lambda i: int(i["non_black"]) > 50, 10.0, "Installed HobbyOS Desktop")
            time.sleep(3.5)
            p_desk, _ = rec2.get_latest()
            save_kf("13_installed_desktop_booted.png", p_desk)

            # Hold another 1.0s on desktop then quit cleanly
            time.sleep(1.0)
            try:
                qmp2.cmd("quit")
            except Exception:
                pass
            proc2.wait(timeout=5.0)
        except Exception:
            if os.path.isfile(serial2_log):
                print("--- PHASE 2 SERIAL LOG TAIL ---", file=sys.stderr)
                print(open(serial2_log, errors="ignore").read()[-3000:], file=sys.stderr)
            raise
        finally:
            if rec2:
                total_frames = rec2.stop()
            else:
                total_frames = next_idx
            if qmp2:
                qmp2.close()
            if proc2.poll() is None:
                proc2.kill()
                proc2.wait()

        # Copy keyframes before normalizing (and normalize all PPMs to 1920x1080)
        print(f"[VIDEO] Normalizing {total_frames} frames to {TARGET_W}x{TARGET_H} and encoding MP4...")
        for i in range(total_frames):
            fp = os.path.join(frames_dir, f"frame_{i:05d}.ppm")
            if os.path.isfile(fp):
                normalize_ppm(fp, ffmpeg_bin)

        # Encode video (1280x720 sharp H.264 MP4)
        enc = subprocess.run(
            [
                ffmpeg_bin,
                "-y",
                "-framerate", str(FPS),
                "-i", os.path.join(frames_dir, "frame_%05d.ppm"),
                "-vf", "scale=1280:720:flags=lanczos",
                "-c:v", "libx264",
                "-pix_fmt", "yuv420p",
                "-crf", "18",
                "-movflags", "+faststart",
                out_video,
            ],
            capture_output=True,
            text=True,
        )
        if enc.returncode != 0:
            print(enc.stderr, file=sys.stderr)
            raise RuntimeError("ffmpeg encoding failed")

        # Print serial excerpts for verification
        if os.path.isfile(serial1_log):
            s1 = open(serial1_log, errors="ignore").read()
            for line in s1.splitlines():
                if any(k in line for k in ("BOOT", "INSTALLER", "FBCON", "INSTALL", "blk")):
                    print(f"  [P1] {line}")
        if os.path.isfile(serial2_log):
            s2 = open(serial2_log, errors="ignore").read()
            for line in s2.splitlines():
                if any(k in line for k in ("BOOT", "FSCK", "DESKTOP", "Desktop starting")):
                    print(f"  [P2] {line}")

    print(f"[VIDEO] SUCCESS: {out_video} ({total_frames} frames @ {FPS} fps = {total_frames / FPS:.1f}s)")
    print(f"[VIDEO] Keyframes saved to {kf_dir}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
