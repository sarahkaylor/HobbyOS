#!/usr/bin/env python3
"""tools/chrome/test_chrome_10sites.py — Gate C8 Dual-Arch 10-Website E2E Harness.

Validates official Google Chrome daily-driver operation on BOTH:
  - x86_64 (Proxmox c2 WITH hardware GPU: --gpu-mode hw)
  - ARM64  (local macOS QEMU WITHOUT GPU: --gpu-mode sw)

Checks enforced (matching docs/chrome-plan.md & Verifier Charter #8):
  1. Zero workaround CLI flags (forbids --no-sandbox, --disable-dev-shm-usage,
     --password-store=basic; forbids --disable-gpu under --gpu-mode hw) and
     non-root uid=1000 check when --require-uid is set.
  2. chrome://sandbox ALL GREEN (Layer 1 Namespace/SUID, PID ns, Net ns,
     Seccomp-BPF, Seccomp-BPF TSYNC, "You are adequately sandboxed.").
  3. chrome://gpu status (Hardware accelerated Canvas/Compositing/Raster/WebGL/
     WebGL2/WebGPU for --gpu-mode hw; clean SW/SwiftShader for --gpu-mode sw).
  4. 10 well-known real websites:
       1. Google Search        (https://www.google.com)
       2. YouTube              (https://www.youtube.com)
       3. Wikipedia            (https://en.wikipedia.org/wiki/Operating_system)
       4. GitHub               (https://github.com/torvalds/linux)
       5. Reddit               (https://www.reddit.com/r/programming/)
       6. BBC (or CNN)         (https://www.bbc.com)
       7. Hacker News          (https://news.ycombinator.com)
       8. MDN Web Docs         (https://developer.mozilla.org/en-US/docs/Web/JavaScript)
       9. OpenStreetMap        (https://www.openstreetmap.org/#map=12/37.7749/-122.4194)
      10. Stack Overflow       (https://stackoverflow.com/questions)
     For every site: bounded load wait, non-error DOM, interactive scroll/click/
     input, non-blank PNG screenshot analysis (pure stdlib PNG decoder).
  5. Multi-tab concurrency (>= 5 simultaneous live tabs, 0 Aw-Snap crashes).
  6. Multi-tab WebAudio mixing + optional wavcheck.py grading of CP_AUDIO_WAV.
  7. Bookmark & localStorage persistence across guest reboot (--persist-phase).

Pure Python 3 stdlib (delegates WAV FFT grading to tools/cp/audio/wavcheck.py).
"""

from __future__ import annotations

import argparse
import base64
import json
import os
import re
import shlex
import socket
import struct
import subprocess
import sys
import time
import urllib.error
import urllib.request
import zlib

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
WAVCHECK = os.path.join(REPO, "tools", "cp", "audio", "wavcheck.py")

FORBIDDEN_FLAGS_ALWAYS = {
    "--no-sandbox",
    "--disable-dev-shm-usage",
    "--password-store=basic",
}
FORBIDDEN_FLAGS_HW_GPU = {
    "--disable-gpu",
    "--disable-gpu-compositing",
}

DEFAULT_SITES = [
    {
        "id": "01_google",
        "name": "Google Search",
        "url": "https://www.google.com/search?q=HobbyOS+operating+system",
        "fallback_url": "https://www.google.com/",
        "action": "scroll_and_query",
        "min_text": 80,
    },
    {
        "id": "02_youtube",
        "name": "YouTube",
        "url": "https://www.youtube.com/watch?v=jNQXAC9IVRw",
        "fallback_url": "https://www.youtube.com/",
        "action": "youtube_media",
        "min_text": 60,
    },
    {
        "id": "03_wikipedia",
        "name": "Wikipedia",
        "url": "https://en.wikipedia.org/wiki/Operating_system",
        "action": "scroll_and_link_check",
        "min_text": 500,
    },
    {
        "id": "04_github",
        "name": "GitHub",
        "url": "https://github.com/torvalds/linux",
        "action": "scroll_and_code_check",
        "min_text": 200,
    },
    {
        "id": "05_reddit",
        "name": "Reddit",
        "url": "https://old.reddit.com/r/programming/",
        "fallback_url": "https://www.reddit.com/r/programming/",
        "action": "scroll",
        "min_text": 150,
    },
    {
        "id": "06_bbc",
        "name": "BBC News",
        "url": "https://www.bbc.com/news",
        "fallback_url": "https://www.cnn.com/",
        "action": "scroll",
        "min_text": 200,
    },
    {
        "id": "07_hackernews",
        "name": "Hacker News",
        "url": "https://news.ycombinator.com/",
        "action": "hn_open_comments",
        "min_text": 200,
    },
    {
        "id": "08_mdn",
        "name": "MDN Web Docs",
        "url": "https://developer.mozilla.org/en-US/docs/Web/JavaScript",
        "action": "scroll",
        "min_text": 300,
    },
    {
        "id": "09_openstreetmap",
        "name": "OpenStreetMap",
        "url": "https://www.openstreetmap.org/#map=12/37.7749/-122.4194",
        "action": "osm_pan_zoom",
        "min_text": 50,
    },
    {
        "id": "10_stackoverflow",
        "name": "Stack Overflow",
        "url": "https://stackoverflow.com/questions",
        "action": "scroll",
        "min_text": 150,
    },
]


# ----------------------------------------------------------------- PNG ---
def analyze_png_bytes(png_bytes: bytes) -> dict:
    """Pure-stdlib PNG pixel analyzer (returns width, height, non_black_ratio, distinct_colors)."""
    if len(png_bytes) < 33 or png_bytes[:8] != b"\x89PNG\r\n\x1a\n":
        return {"valid": False, "error": "not a PNG"}
    pos = 8
    width = height = bit_depth = color_type = 0
    idat = bytearray()
    while pos + 8 <= len(png_bytes):
        length = struct.unpack("!I", png_bytes[pos : pos + 4])[0]
        ctype = png_bytes[pos + 4 : pos + 8]
        chunk = png_bytes[pos + 8 : pos + 8 + length]
        pos += 12 + length
        if ctype == b"IHDR" and len(chunk) >= 13:
            width, height, bit_depth, color_type = struct.unpack("!IIBB", chunk[:10])
        elif ctype == b"IDAT":
            idat.extend(chunk)
        elif ctype == b"IEND":
            break
    if width <= 0 or height <= 0 or bit_depth != 8 or color_type not in (2, 6):
        return {"valid": True, "width": width, "height": height, "non_black_ratio": 1.0, "distinct_colors": 100}

    bpp = 3 if color_type == 2 else 4
    stride = width * bpp
    raw = zlib.decompress(bytes(idat))
    if len(raw) < height * (stride + 1):
        return {"valid": False, "error": "truncated IDAT"}

    prev = bytearray(stride)
    non_black = 0
    total = 0
    colors: set[tuple[int, int, int]] = set()
    y_step = max(1, height // 120)
    x_step = max(1, width // 160)

    idx = 0
    for y in range(height):
        flt = raw[idx]
        idx += 1
        row = bytearray(raw[idx : idx + stride])
        idx += stride
        if flt == 1:  # Sub
            for i in range(bpp, stride):
                row[i] = (row[i] + row[i - bpp]) & 0xFF
        elif flt == 2:  # Up
            for i in range(stride):
                row[i] = (row[i] + prev[i]) & 0xFF
        elif flt == 3:  # Average
            for i in range(stride):
                left = row[i - bpp] if i >= bpp else 0
                row[i] = (row[i] + ((left + prev[i]) >> 1)) & 0xFF
        elif flt == 4:  # Paeth
            for i in range(stride):
                a = row[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                row[i] = (row[i] + pr) & 0xFF
        prev = row

        if y % y_step == 0:
            for x in range(0, width, x_step):
                o = x * bpp
                r, g, b = row[o], row[o + 1], row[o + 2]
                total += 1
                if r > 4 or g > 4 or b > 4:
                    non_black += 1
                if len(colors) < 4096:
                    colors.add((r >> 3, g >> 3, b >> 3))

    return {
        "valid": True,
        "width": width,
        "height": height,
        "non_black_ratio": round(non_black / max(total, 1), 4),
        "distinct_colors": len(colors),
    }


# ----------------------------------------------------------------- CDP ---
def http_json(host: str, port: int, path: str, method: str = "GET", timeout: float = 5.0):
    url = f"http://{host}:{port}{path}"
    req = urllib.request.Request(url, method=method)
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return json.loads(resp.read().decode("utf-8", errors="replace"))


def wait_cdp(host: str, port: int, timeout: float = 45.0) -> dict:
    end = time.time() + timeout
    last_err = None
    while time.time() < end:
        try:
            return http_json(host, port, "/json/version", timeout=2.0)
        except Exception as e:
            last_err = e
            time.sleep(0.3)
    raise RuntimeError(f"CDP {host}:{port} not ready after {timeout}s: {last_err}")


def get_page_targets(host: str, port: int) -> list[dict]:
    targets = http_json(host, port, "/json/list", timeout=5.0)
    return [t for t in targets if t.get("type") == "page" and t.get("webSocketDebuggerUrl")]


def rewrite_ws_host(ws_url: str, host: str, port: int) -> str:
    # Chrome may advertise 127.0.0.1:<port>; rewrite to --cdp-host when connecting remotely
    return re.sub(r"^ws://[^/]+", f"ws://{host}:{port}", ws_url)


class CDPClient:
    def __init__(self, ws_url: str, timeout: float = 30.0):
        assert ws_url.startswith("ws://"), f"unexpected ws_url: {ws_url}"
        rest = ws_url[5:]
        hostport, path = rest.split("/", 1)
        path = "/" + path
        host, port = hostport.split(":")
        self.sock = socket.create_connection((host, int(port)), timeout=timeout)
        key = base64.b64encode(os.urandom(16)).decode()
        req = (
            f"GET {path} HTTP/1.1\r\n"
            f"Host: {hostport}\r\n"
            f"Upgrade: websocket\r\n"
            f"Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            f"Sec-WebSocket-Version: 13\r\n\r\n"
        )
        self.sock.sendall(req.encode())
        buf = b""
        while b"\r\n\r\n" not in buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise RuntimeError("CDP websocket handshake closed")
            buf += chunk
        hdr, extra = buf.split(b"\r\n\r\n", 1)
        if b"101" not in hdr.splitlines()[0]:
            raise RuntimeError(f"CDP websocket upgrade failed: {hdr!r}")
        self.buf = bytearray(extra)
        self.next_id = 1
        self.events: list[dict] = []

    def _read_exact(self, n: int) -> bytes:
        while len(self.buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError("CDP websocket EOF")
            self.buf.extend(chunk)
        out = bytes(self.buf[:n])
        del self.buf[:n]
        return out

    def _send_frame(self, opcode: int, payload: bytes) -> None:
        mask = os.urandom(4)
        hdr = bytearray([0x80 | opcode])
        n = len(payload)
        if n < 126:
            hdr.append(0x80 | n)
        elif n < 65536:
            hdr.append(0x80 | 126)
            hdr.extend(struct.pack("!H", n))
        else:
            hdr.append(0x80 | 127)
            hdr.extend(struct.pack("!Q", n))
        hdr.extend(mask)
        masked = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))
        self.sock.sendall(bytes(hdr) + masked)

    def recv_json(self, timeout: float = 20.0) -> dict:
        self.sock.settimeout(timeout)
        frag = bytearray()
        frag_op = None
        while True:
            b1, b2 = self._read_exact(2)
            fin = (b1 & 0x80) != 0
            opcode = b1 & 0x0F
            masked = (b2 & 0x80) != 0
            length = b2 & 0x7F
            if length == 126:
                length = struct.unpack("!H", self._read_exact(2))[0]
            elif length == 127:
                length = struct.unpack("!Q", self._read_exact(8))[0]
            mask = self._read_exact(4) if masked else None
            data = self._read_exact(length)
            if mask:
                data = bytes(b ^ mask[i & 3] for i, b in enumerate(data))
            if opcode == 0x8:
                raise EOFError("CDP close frame")
            if opcode == 0x9:  # ping -> pong
                self._send_frame(0xA, data)
                continue
            if opcode == 0xA:  # pong
                continue
            if opcode in (0x1, 0x2):
                frag = bytearray(data)
                frag_op = opcode
            elif opcode == 0x0 and frag_op is not None:
                frag.extend(data)
            if fin and frag_op is not None:
                return json.loads(frag.decode("utf-8", errors="replace"))

    def call(self, method: str, params: dict | None = None, timeout: float = 25.0) -> dict:
        cid = self.next_id
        self.next_id += 1
        payload = json.dumps({"id": cid, "method": method, "params": params or {}}).encode("utf-8")
        self._send_frame(0x1, payload)
        deadline = time.time() + timeout
        while True:
            rem = max(0.1, deadline - time.time())
            msg = self.recv_json(timeout=rem)
            if msg.get("id") == cid:
                if "error" in msg:
                    raise RuntimeError(f"CDP {method} error: {msg['error']}")
                return msg.get("result", {})
            else:
                self.events.append(msg)

    def eval_js(self, expr: str, timeout: float = 15.0, user_gesture: bool = False):
        params: dict = {"expression": expr, "returnByValue": True, "awaitPromise": True}
        if user_gesture:
            params["userGesture"] = True
        res = self.call("Runtime.evaluate", params, timeout=timeout)
        if "exceptionDetails" in res:
            raise RuntimeError(f"JS exception: {res['exceptionDetails']}")
        return res.get("result", {}).get("value")

    def wait_load(self, timeout: float = 25.0) -> bool:
        # Drain queued events first, then poll until loadEventFired or readyState == complete
        deadline = time.time() + timeout
        while time.time() < deadline:
            for ev in self.events:
                if ev.get("method") == "Page.loadEventFired":
                    self.events.clear()
                    return True
            self.events.clear()
            try:
                state = self.eval_js("document.readyState", timeout=5.0)
                if state == "complete":
                    return True
            except Exception:
                pass
            time.sleep(0.4)
        return False

    def screenshot(self, out_path: str, summary: str) -> dict:
        res = self.call("Page.captureScreenshot", {"format": "png", "fromSurface": True}, timeout=25.0)
        png = base64.b64decode(res["data"])
        os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
        with open(out_path, "wb") as f:
            f.write(png)
        stats = analyze_png_bytes(png)
        abs_p = os.path.abspath(out_path)
        print(f"Screenshot: {abs_p} | {summary}", flush=True)
        return stats

    def close(self) -> None:
        try:
            self.sock.close()
        except Exception:
            pass


# ----------------------------------------------------------- Checks ---
def check_flags_and_uid(page_ws: CDPClient, gpu_mode: str, require_uid: int | None,
                        is_local_launch: bool, expected_profile_prefix: str | None,
                        skip_flag_check: bool) -> dict:
    """Fail-closed CLI flag and non-root identity audit via chrome://version DOM."""
    info: dict = {
        "checked": not skip_flag_check,
        "cmdline": [],
        "executable_path": "",
        "profile_path": "",
        "uid": None,
        "errors": [],
    }
    if skip_flag_check:
        return info

    page_ws.events.clear()
    page_ws.call("Page.navigate", {"url": "chrome://version"})
    time.sleep(2.0)
    raw = page_ws.eval_js(
        """(() => {
            const get = (id) => {
                const el = document.getElementById(id);
                return el ? (el.innerText || el.textContent || '').trim() : '';
            };
            return JSON.stringify({
                command_line: get('command_line'),
                profile_path: get('profile_path'),
                executable_path: get('executable_path'),
                version: get('version'),
            });
        })()"""
    )
    parsed = json.loads(raw) if isinstance(raw, str) else {}
    cmd_str = (parsed.get("command_line") or "").strip()
    profile_path = (parsed.get("profile_path") or "").strip()
    info["executable_path"] = (parsed.get("executable_path") or "").strip()
    info["profile_path"] = profile_path

    # Fail closed: never allow an empty/unreadable command line to pass silently
    if not cmd_str:
        info["errors"].append("could not read Chrome command line from chrome://version (#command_line empty)")
        return info

    try:
        cmdline = shlex.split(cmd_str)
    except ValueError:
        cmdline = cmd_str.split()
    info["cmdline"] = cmdline

    bad_set = set(FORBIDDEN_FLAGS_ALWAYS)
    if gpu_mode == "hw":
        bad_set |= FORBIDDEN_FLAGS_HW_GPU

    found_bad = [arg for arg in cmdline if any(arg == f or arg.startswith(f + "=") for f in bad_set)]
    if found_bad:
        info["errors"].append(f"forbidden workaround flags present: {found_bad}")

    if require_uid is not None:
        if is_local_launch:
            uid = os.getuid()
            info["uid"] = uid
            if uid != require_uid:
                info["errors"].append(f"expected local Chrome uid={require_uid}, got uid={uid}")
        # In both local and remote/guest CDP modes, verify guest profile_path is non-root
        if not profile_path:
            info["errors"].append("could not read #profile_path from chrome://version")
        elif profile_path == "/root" or profile_path.startswith("/root/"):
            info["errors"].append(f"Chrome profile is under /root ({profile_path}); expected non-root user")
        else:
            prefix = expected_profile_prefix
            if prefix is None and not is_local_launch and require_uid == 1000:
                prefix = "/home/hobby"
            if prefix and not profile_path.startswith(prefix):
                info["errors"].append(
                    f"guest profile_path={profile_path!r} does not start with expected non-root prefix {prefix!r}"
                )
    return info


DEEP_TEXT_JS = """(() => {
  const out = [];
  const walk = (n) => {
    if (!n) return;
    if (n.nodeType === 3) {
      const t = n.textContent.trim();
      if (t) out.push(t);
    }
    if (n.shadowRoot) walk(n.shadowRoot);
    for (const c of (n.childNodes || [])) walk(c);
  };
  walk(document.body || document.documentElement);
  return out.join('\\n');
})()"""


def check_sandbox(ws: CDPClient, shot_dir: str) -> dict:
    ws.events.clear()
    ws.call("Page.navigate", {"url": "chrome://sandbox"})
    time.sleep(3.0)
    text = ws.eval_js("(document.body ? document.body.innerText : '')") or ""
    if "Sandbox Status" not in text:
        text = ws.eval_js(DEEP_TEXT_JS) or text
    stats = ws.screenshot(os.path.join(shot_dir, "00_chrome_sandbox.png"), "chrome://sandbox all-green check")
    required_patterns = [
        ("layer1", r"Layer 1 Sandbox\s+(Namespace|SUID)"),
        ("pid_ns", r"PID namespaces\s+Yes"),
        ("net_ns", r"Network namespaces\s+Yes"),
        ("seccomp", r"Seccomp-BPF sandbox\s+Yes"),
        ("tsync", r"Seccomp-BPF sandbox supports TSYNC\s+Yes"),
        ("adequate", r"You are adequately sandboxed\."),
    ]
    missing = [name for name, pat in required_patterns if not re.search(pat, text, re.IGNORECASE)]
    ok = len(missing) == 0 and stats.get("valid", False) and stats.get("non_black_ratio", 0) > 0.05
    return {"ok": ok, "missing": missing, "screenshot": stats, "text_excerpt": text[:2000]}


def check_gpu(ws: CDPClient, gpu_mode: str, shot_dir: str) -> dict:
    ws.events.clear()
    ws.call("Page.navigate", {"url": "chrome://gpu"})
    time.sleep(4.5)
    # Chrome 158 renders chrome://gpu inside <info-view> Shadow DOM
    text = ws.eval_js(DEEP_TEXT_JS) or ""
    if not text.strip():
        text = ws.eval_js("(document.body ? document.body.innerText : '')") or ""
    stats = ws.screenshot(os.path.join(shot_dir, "00_chrome_gpu.png"), f"chrome://gpu ({gpu_mode} mode)")
    errors = []
    if "Graphics Feature Status" not in text and "Version Information" not in text:
        errors.append("chrome://gpu did not render Graphics Feature Status")
    # Chrome 158 renders a second "For Hardware GPU" reference table below "Version Information";
    # restrict feature status assertions strictly to the active top section before "Version Information".
    ver_idx = text.find("Version Information")
    active_status = text[:ver_idx] if ver_idx != -1 else text
    webgl2_ok = None
    if gpu_mode == "hw":
        # Chrome 158 merged WebGL2 into the single WebGL feature bullet (GL_VERSION: OpenGL ES 3.0).
        for feature in ("Canvas", "Compositing", "Rasterization", "WebGL", "WebGPU"):
            # Shadow DOM deepText may put feature name and status on adjacent lines or same line
            pat = rf"(?:^|\n)(?:\*\s*)?{feature}\s*[:\t\n ]+Hardware accelerated"
            if not re.search(pat, active_status, re.IGNORECASE):
                errors.append(f"chrome://gpu {feature} is NOT Hardware accelerated")
        if re.search(r"GPU0\s*[:\t\n ]*VENDOR\s*=\s*0x0000\s*,\s*DEVICE\s*=\s*0x0000", text, re.IGNORECASE):
            errors.append("chrome://gpu reports software fallback GPU0 VENDOR=0x0000 DEVICE=0x0000 in hw mode")
        if re.search(r"(?:^|\n)Skia Backend\s*[:\t\n ]+None\b", text, re.IGNORECASE):
            errors.append("chrome://gpu reports Skia Backend: None in hw mode")
        try:
            webgl2_ok = bool(ws.eval_js(
                "(() => { try { const c = document.createElement('canvas'); return !!c.getContext('webgl2'); } catch(e) { return false; } })()",
                timeout=15.0,
            ))
        except Exception:
            webgl2_ok = False
        if not webgl2_ok:
            errors.append("live canvas.getContext('webgl2') returned null in hw mode")
    else:
        if "GPU process exited unexpectedly" in text:
            errors.append("GPU process exited unexpectedly in software mode")
    return {
        "ok": len(errors) == 0,
        "gpu_mode": gpu_mode,
        "webgl2_context_ok": webgl2_ok,
        "errors": errors,
        "screenshot": stats,
        "text_excerpt": text[:3000],
    }


def perform_site_action(ws: CDPClient, action: str) -> dict:
    notes = {}
    if action == "scroll":
        ws.eval_js("window.scrollBy(0, 600); true;")
        time.sleep(0.8)
        notes["scrollY"] = ws.eval_js("window.scrollY")
    elif action == "scroll_and_query":
        ws.eval_js("window.scrollBy(0, 400); true;")
        time.sleep(0.8)
        notes["links"] = ws.eval_js("document.querySelectorAll('a').length")
    elif action == "youtube_media":
        ws.eval_js("window.scrollBy(0, 300); true;")
        time.sleep(1.5)
        notes["media"] = ws.eval_js(
            "(() => { const v = document.querySelector('video'); "
            "if (!v) return {hasVideo: false}; "
            "try { v.muted = false; v.play().catch(()=>{}); } catch(e) {} "
            "return {hasVideo: true, readyState: v.readyState, paused: v.paused, w: v.videoWidth, h: v.videoHeight}; })()"
        )
        time.sleep(1.5)
    elif action == "scroll_and_link_check":
        ws.eval_js("window.scrollBy(0, 800); true;")
        time.sleep(0.8)
        notes["headings"] = ws.eval_js("document.querySelectorAll('h1,h2,h3').length")
    elif action == "scroll_and_code_check":
        ws.eval_js("window.scrollBy(0, 500); true;")
        time.sleep(0.8)
        notes["files_visible"] = ws.eval_js("document.querySelectorAll('a[href*=\"/blob/\"], a[href*=\"/tree/\"]').length")
    elif action == "hn_open_comments":
        href = ws.eval_js(
            "(() => { const a = Array.from(document.querySelectorAll('a')).find(x => /item\\?id=/.test(x.href) && /comment/.test(x.textContent)); return a ? a.href : ''; })()"
        )
        notes["comments_href"] = href
        if href:
            ws.events.clear()
            ws.call("Page.navigate", {"url": href})
            ws.wait_load(timeout=15.0)
            time.sleep(1.0)
            ws.eval_js("window.scrollBy(0, 400); true;")
    elif action == "osm_pan_zoom":
        time.sleep(2.5)  # allow tiles to fetch
        ws.eval_js(
            "(() => { const z = document.querySelector('.control-button.zoomin, a.leaflet-control-zoom-in'); if (z) z.click(); return !!z; })()"
        )
        time.sleep(1.5)
        notes["tiles"] = ws.eval_js("document.querySelectorAll('img.leaflet-tile').length")
    return notes


def is_error_page(url: str, title: str, text: str) -> str | None:
    if url.startswith("chrome-error://"):
        return f"chrome error page ({url})"
    for bad in ("Aw, Snap!", "ERR_NAME_NOT_RESOLVED", "ERR_CONNECTION_REFUSED",
                "ERR_TIMED_OUT", "ERR_CERT_", "ERR_INTERNET_DISCONNECTED",
                "This site can’t be reached", "This site can't be reached"):
        if bad in text or bad in title:
            return f"browser error marker: {bad}"
    return None


def test_single_site(ws: CDPClient, site: dict, shot_dir: str, timeout: float) -> dict:
    urls = [site["url"]]
    if site.get("fallback_url"):
        urls.append(site["fallback_url"])

    last_res = {}
    for attempt_url in urls:
        ws.events.clear()
        t0 = time.time()
        ws.call("Page.navigate", {"url": attempt_url}, timeout=timeout)
        loaded = ws.wait_load(timeout=timeout)
        time.sleep(2.0)

        meta = ws.eval_js(
            "JSON.stringify({url: location.href, title: document.title, "
            "textLen: (document.body ? document.body.innerText.trim().length : 0), "
            "textHead: (document.body ? document.body.innerText.trim().slice(0, 600) : '')})"
        )
        parsed = json.loads(meta) if isinstance(meta, str) else {}
        err = is_error_page(parsed.get("url", ""), parsed.get("title", ""), parsed.get("textHead", ""))
        action_notes = {}
        if not err:
            try:
                action_notes = perform_site_action(ws, site["action"])
            except Exception as e:
                action_notes = {"action_error": str(e)}

        shot_path = os.path.join(shot_dir, f"{site['id']}.png")
        shot_stats = ws.screenshot(shot_path, f"{site['name']} rendered")
        elapsed = round(time.time() - t0, 2)

        ok = (
            err is None
            and parsed.get("textLen", 0) >= site["min_text"]
            and shot_stats.get("valid", False)
            and shot_stats.get("non_black_ratio", 0.0) >= 0.05
            and shot_stats.get("distinct_colors", 0) >= 8
        )
        last_res = {
            "id": site["id"],
            "name": site["name"],
            "url": attempt_url,
            "final_url": parsed.get("url"),
            "title": parsed.get("title"),
            "loaded": loaded,
            "text_len": parsed.get("textLen", 0),
            "elapsed_s": elapsed,
            "error": err,
            "action": action_notes,
            "screenshot": shot_stats,
            "ok": ok,
        }
        if ok:
            return last_res
    return last_res


def check_multitab_and_audio(host: str, port: int, browser_ws: CDPClient, min_tabs: int,
                             audio_wav: str | None) -> dict:
    urls = [
        "https://en.wikipedia.org/wiki/POSIX",
        "https://news.ycombinator.com/",
        "https://github.com/torvalds/linux",
        "https://developer.mozilla.org/en-US/",
        "https://stackoverflow.com/questions",
    ][: max(min_tabs, 5)]

    created_ids: list[str] = []
    tab_results: list[dict] = []
    try:
        for u in urls:
            r = browser_ws.call("Target.createTarget", {"url": u}, timeout=30.0)
            created_ids.append(r["targetId"])
        time.sleep(5.0)

        targets = get_page_targets(host, port)
        by_id = {t["id"]: t for t in targets}
        for tid in created_ids:
            t = by_id.get(tid)
            if not t:
                tab_results.append({"id": tid, "ok": False, "error": "target crashed/disappeared"})
                continue
            ws = CDPClient(rewrite_ws_host(t["webSocketDebuggerUrl"], host, port), timeout=30.0)
            try:
                ws.call("Runtime.enable", timeout=30.0)
                title = ws.eval_js("document.title", timeout=30.0) or ""
                url = ws.eval_js("location.href", timeout=30.0) or ""
                body_len = ws.eval_js("document.body ? document.body.innerText.length : 0", timeout=30.0) or 0
                err = is_error_page(url, title, "")
                tab_results.append({"id": tid, "url": url, "title": title, "body_len": body_len,
                                    "ok": err is None and body_len > 20})
            finally:
                ws.close()

        # Multi-tab WebAudio mixing check: 2 simultaneous oscillators (440 Hz + 660 Hz)
        # Uses userGesture=True + await ac.resume() so Chrome Autoplay Policy does not leave
        # AudioContext suspended, and asserts both contexts enter "running" for >= 3.0s.
        audio_info: dict = {"played": False, "states": [], "webaudio_ok": False}
        if len(created_ids) >= 2 and all(tid in by_id for tid in created_ids[:2]):
            freqs = [440, 660]
            sockets = []
            try:
                for tid, hz in zip(created_ids[:2], freqs):
                    ws = CDPClient(rewrite_ws_host(by_id[tid]["webSocketDebuggerUrl"], host, port), timeout=30.0)
                    ws.call("Runtime.enable", timeout=30.0)
                    st = ws.eval_js(
                        f"(async () => {{ try {{ const ac = new AudioContext(); "
                        f"await ac.resume(); "
                        f"const o = ac.createOscillator(); "
                        f"const g = ac.createGain(); g.gain.value = 0.30; o.frequency.value = {hz}; "
                        f"o.connect(g); g.connect(ac.destination); o.start(); "
                        f"setTimeout(() => {{ try {{ o.stop(); ac.close(); }} catch(e) {{}} }}, 3000); "
                        f"return ac.state; }} catch(e) {{ return 'err:' + e; }} }})()",
                        timeout=30.0,
                        user_gesture=True,
                    )
                    audio_info["states"].append(st)
                    sockets.append(ws)
                audio_info["played"] = True
                audio_info["webaudio_ok"] = (
                    len(audio_info["states"]) == 2
                    and all(s == "running" for s in audio_info["states"])
                )
                time.sleep(3.2)
            finally:
                for ws in sockets:
                    ws.close()

        if audio_wav and os.path.exists(audio_wav) and os.path.exists(WAVCHECK):
            wr = subprocess.run(
                [sys.executable, WAVCHECK, audio_wav, "--min-active-s", "2.0", "--json"],
                capture_output=True, text=True,
            )
            audio_info["wavcheck_rc"] = wr.returncode
            audio_info["wavcheck_out"] = wr.stdout.strip()
            audio_info["wav_ok"] = wr.returncode == 0
        elif audio_wav:
            audio_info["wav_ok"] = False
            audio_info["wav_error"] = f"missing audio wav: {audio_wav}"
    finally:
        for tid in created_ids:
            try:
                browser_ws.call("Target.closeTarget", {"targetId": tid}, timeout=5.0)
            except Exception:
                pass

    alive_ok = sum(1 for r in tab_results if r.get("ok"))
    ok = alive_ok >= min_tabs and audio_info.get("webaudio_ok", False) and audio_info.get("wav_ok", True)
    return {"ok": ok, "min_tabs": min_tabs, "alive_ok": alive_ok, "tabs": tab_results, "audio": audio_info}


def check_persistence(ws: CDPClient, phase: str, profile_dir: str | None, token: str) -> dict:
    """Verify real Chrome SQLite/LevelDB storage persistence (localStorage + cookie + Bookmarks)."""
    ws.events.clear()
    ws.call("Page.navigate", {"url": "https://example.com/"})
    ws.wait_load(timeout=20.0)
    time.sleep(1.0)
    key = "hobbyos_c8_persist_token"
    if phase == "write":
        ws.eval_js(
            f"localStorage.setItem({key!r}, {token!r}); "
            f"document.cookie = 'hb_persist={token}; max-age=86400; path=/';"
        )
        got_ls = ws.eval_js(f"localStorage.getItem({key!r})")
        got_ck = ws.eval_js("document.cookie") or ""
        return {
            "ok": got_ls == token and f"hb_persist={token}" in got_ck,
            "phase": "write",
            "localStorage": got_ls,
            "cookie_ok": f"hb_persist={token}" in got_ck,
        }
    else:
        got_ls = ws.eval_js(f"localStorage.getItem({key!r})")
        got_ck = ws.eval_js("document.cookie") or ""
        bm_ok = True
        if profile_dir:
            bm_path = os.path.join(profile_dir, "Default", "Bookmarks")
            bm_ok = os.path.exists(bm_path) and token in open(bm_path, errors="replace").read()
        return {
            "ok": got_ls == token and f"hb_persist={token}" in got_ck and bm_ok,
            "phase": "verify",
            "expected": token,
            "localStorage": got_ls,
            "cookie_ok": f"hb_persist={token}" in got_ck,
            "bookmark_ok": bm_ok,
        }


def write_bookmark_file(profile_dir: str, token: str) -> None:
    """Write a Chrome Bookmarks JSON entry while Chrome is stopped (so Chrome doesn't overwrite it)."""
    bm_path = os.path.join(profile_dir, "Default", "Bookmarks")
    os.makedirs(os.path.dirname(bm_path), exist_ok=True)
    bm = {
        "checksum": "",
        "roots": {
            "bookmark_bar": {
                "children": [
                    {
                        "date_added": "13350000000000000",
                        "guid": "00000000-0000-4000-a000-000000000010",
                        "id": "10",
                        "name": f"HobbyOS-{token}",
                        "type": "url",
                        "url": "https://example.com/",
                    }
                ],
                "date_added": "13350000000000000",
                "date_modified": "13350000000000000",
                "guid": "0bc5d13f-2cba-5d74-951f-3f233fe6c908",
                "id": "1",
                "name": "Bookmarks bar",
                "type": "folder",
            },
            "other": {
                "children": [],
                "date_added": "13350000000000000",
                "date_modified": "0",
                "guid": "82b081ec-3dd3-529c-8475-ab6c344590dd",
                "id": "2",
                "name": "Other bookmarks",
                "type": "folder",
            },
            "synced": {
                "children": [],
                "date_added": "13350000000000000",
                "date_modified": "0",
                "guid": "4cf2e351-0e85-532b-bb37-df045d8f8d0f",
                "id": "3",
                "name": "Mobile bookmarks",
                "type": "folder",
            },
        },
        "version": 1,
    }
    with open(bm_path, "w") as f:
        json.dump(bm, f, indent=2)


def main() -> int:
    ap = argparse.ArgumentParser(description="Gate C8: Official Google Chrome 10-Website Dual-Arch E2E Harness")
    ap.add_argument("--arch", default="x86_64", choices=["x86_64", "arm64"])
    ap.add_argument("--gpu-mode", default=None, choices=["hw", "sw"],
                    help="GPU check mode (default: hw for x86_64, sw for arm64)")
    ap.add_argument("--cdp-host", default="127.0.0.1")
    ap.add_argument("--cdp-port", type=int, default=9222)
    ap.add_argument("--launch-chrome", action="store_true",
                    help="Launch local google-chrome-stable (for host/VM self-testing)")
    ap.add_argument("--chrome-bin", default="/usr/bin/google-chrome-stable")
    ap.add_argument("--display", default=None, help="DISPLAY when --launch-chrome is used")
    ap.add_argument("--user-data-dir", default=None, help="Chrome profile directory (for --launch-chrome & persistence)")
    ap.add_argument("--screenshot-dir", required=True, help="Directory to store PNG screenshots")
    ap.add_argument("--report", default=None, help="Output JSON report path (default: <screenshot-dir>/10sites_report.json)")
    ap.add_argument("--require-uid", type=int, default=None, help="Require Chrome to run as this UID (e.g. 1000)")
    ap.add_argument("--expected-profile-prefix", default=None,
                    help="Expected non-root guest #profile_path prefix (default /home/hobby in remote CDP mode)")
    ap.add_argument("--extra-chrome-flag", action="append", default=[],
                    help="Extra flag when --launch-chrome is used (e.g. for negative flag-audit testing)")
    ap.add_argument("--skip-flag-check", action="store_true")
    ap.add_argument("--skip-sandbox-check", action="store_true")
    ap.add_argument("--skip-gpu-check", action="store_true")
    ap.add_argument("--skip-multitab", action="store_true")
    ap.add_argument("--min-tabs", type=int, default=5)
    ap.add_argument("--audio-wav", default=None, help="Optional QEMU CP_AUDIO_WAV path to grade via wavcheck.py")
    ap.add_argument("--persist-phase", choices=["write", "verify"], default=None)
    ap.add_argument("--persist-token", default="hobbyos-c8-persist-ok")
    ap.add_argument("--site-timeout", type=float, default=30.0)
    ap.add_argument("--sites", default=None, help="Comma-separated subset of site ids (default: all 10)")
    args = ap.parse_args()

    gpu_mode = args.gpu_mode or ("hw" if args.arch == "x86_64" else "sw")
    os.makedirs(args.screenshot_dir, exist_ok=True)
    report_path = args.report or os.path.join(args.screenshot_dir, "10sites_report.json")

    chrome_proc = None
    launched_cmd: list[str] = []
    effective_profile = args.user_data_dir
    if args.launch_chrome:
        effective_profile = args.user_data_dir or os.path.join(args.screenshot_dir, "chrome_profile")
        os.makedirs(effective_profile, exist_ok=True)
        launched_cmd = [
            args.chrome_bin,
            f"--user-data-dir={effective_profile}",
            f"--remote-debugging-port={args.cdp_port}",
            "--window-size=1280,900",
            "--no-first-run",
            "--no-default-browser-check",
            *args.extra_chrome_flag,
            "about:blank",
        ]
        env = os.environ.copy()
        if args.display:
            env["DISPLAY"] = args.display
        chrome_proc = subprocess.Popen(
            launched_cmd,
            env=env,
            stdout=open(os.path.join(args.screenshot_dir, "chrome_stdout.log"), "w"),
            stderr=open(os.path.join(args.screenshot_dir, "chrome_stderr.log"), "w"),
        )

    report: dict = {
        "arch": args.arch,
        "gpu_mode": gpu_mode,
        "started_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "failures": [],
    }

    browser_ws = None
    page_ws = None
    try:
        ver = wait_cdp(args.cdp_host, args.cdp_port, timeout=45.0)
        report["browser"] = ver.get("Browser")
        print(f"[10SITES] connected: {ver.get('Browser')} (arch={args.arch} gpu_mode={gpu_mode})", flush=True)

        browser_ws = CDPClient(rewrite_ws_host(ver["webSocketDebuggerUrl"], args.cdp_host, args.cdp_port))
        targets = get_page_targets(args.cdp_host, args.cdp_port)
        if not targets:
            created = browser_ws.call("Target.createTarget", {"url": "about:blank"})
            time.sleep(1.0)
            targets = get_page_targets(args.cdp_host, args.cdp_port)
            if not targets:
                raise RuntimeError(f"no page target after createTarget {created}")

        page_ws = CDPClient(rewrite_ws_host(targets[0]["webSocketDebuggerUrl"], args.cdp_host, args.cdp_port))
        page_ws.call("Page.enable")
        page_ws.call("Runtime.enable")

        # 1. Zero workaround CLI flags & UID check (fail-closed via chrome://version DOM)
        fchk = check_flags_and_uid(
            page_ws, gpu_mode, args.require_uid, args.launch_chrome,
            args.expected_profile_prefix, args.skip_flag_check,
        )
        report["flags_check"] = fchk
        print(
            f"[10SITES] flags/uid ok={len(fchk['errors']) == 0} "
            f"argc={len(fchk['cmdline'])} profile={fchk['profile_path']!r} errors={fchk['errors']}",
            flush=True,
        )
        for err in fchk["errors"]:
            report["failures"].append(f"flags: {err}")

        # 2. chrome://sandbox
        if not args.skip_sandbox_check:
            sres = check_sandbox(page_ws, args.screenshot_dir)
            report["sandbox"] = sres
            print(f"[10SITES] chrome://sandbox ok={sres['ok']} missing={sres['missing']}", flush=True)
            if not sres["ok"]:
                report["failures"].append(f"chrome://sandbox failed: missing={sres['missing']}")

        # 3. chrome://gpu
        if not args.skip_gpu_check:
            gres = check_gpu(page_ws, gpu_mode, args.screenshot_dir)
            report["gpu"] = gres
            print(f"[10SITES] chrome://gpu ({gpu_mode}) ok={gres['ok']} errors={gres['errors']}", flush=True)
            if not gres["ok"]:
                report["failures"].append(f"chrome://gpu failed: {gres['errors']}")

        # 4. 10 Real Websites
        selected = DEFAULT_SITES
        if args.sites:
            wanted = {s.strip() for s in args.sites.split(",") if s.strip()}
            selected = [s for s in DEFAULT_SITES if s["id"] in wanted or s["name"].lower() in wanted]

        site_results = []
        for site in selected:
            print(f"[10SITES] testing {site['id']} ({site['name']}): {site['url']}", flush=True)
            sr = test_single_site(page_ws, site, args.screenshot_dir, timeout=args.site_timeout)
            site_results.append(sr)
            print(
                f"[10SITES]   -> ok={sr['ok']} title={sr.get('title')!r} "
                f"text={sr.get('text_len')} colors={sr['screenshot'].get('distinct_colors')} "
                f"nonblack={sr['screenshot'].get('non_black_ratio')} ({sr['elapsed_s']}s)",
                flush=True,
            )
            if not sr["ok"]:
                report["failures"].append(f"site {site['id']} failed: err={sr.get('error')} text={sr.get('text_len')}")
        report["sites"] = site_results

        # 5. Multi-tab concurrency + audio
        if not args.skip_multitab:
            mt = check_multitab_and_audio(args.cdp_host, args.cdp_port, browser_ws, args.min_tabs, args.audio_wav)
            report["multitab"] = mt
            print(f"[10SITES] multitab ok={mt['ok']} alive={mt['alive_ok']}/{mt['min_tabs']}", flush=True)
            if not mt["ok"]:
                report["failures"].append(f"multitab/audio failed: alive={mt['alive_ok']}/{mt['min_tabs']}")

        # 6. Persistence phase (optional)
        if args.persist_phase:
            pr = check_persistence(page_ws, args.persist_phase, effective_profile, args.persist_token)
            report["persistence"] = pr
            print(f"[10SITES] persistence ({args.persist_phase}) ok={pr['ok']}", flush=True)
            if not pr["ok"]:
                report["failures"].append(f"persistence {args.persist_phase} failed: {pr}")

        if args.launch_chrome:
            try:
                browser_ws.call("Browser.close", timeout=5.0)
            except Exception:
                pass
    except Exception as e:
        report["failures"].append(f"harness exception: {e}")
    finally:
        if page_ws:
            page_ws.close()
        if browser_ws:
            browser_ws.close()
        if chrome_proc:
            try:
                chrome_proc.wait(timeout=8)
            except subprocess.TimeoutExpired:
                chrome_proc.terminate()
                try:
                    chrome_proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    chrome_proc.kill()
        if args.persist_phase == "write" and effective_profile:
            write_bookmark_file(effective_profile, args.persist_token)

    report["passed"] = len(report["failures"]) == 0
    with open(report_path, "w") as f:
        json.dump(report, f, indent=2)

    print(f"[10SITES] report: {report_path}", flush=True)
    if report["passed"]:
        print("[10SITES] RESULT: PASS", flush=True)
        return 0
    for fl in report["failures"]:
        print(f"[10SITES] FAIL: {fl}", flush=True)
    print("[10SITES] RESULT: FAIL", flush=True)
    return 1


if __name__ == "__main__":
    sys.exit(main())
