#!/usr/bin/env python3
"""HobbyOS Steam-games harness core (T1.3-T1.5, F2/F3).

Drives VM 214 (or a clone described by `clone.json`) from the workstation:

  * guest commands through the HobbyOS diagnostic HTTP service
    (http://192.168.0.160:9999/run?cmd=<bash>&t=<seconds>)
  * QMP input + screendumps on the Proxmox host `c2` (unix socket
    /var/run/qemu-server/<vm>.qmp) over SSH
  * serial capture from /var/run/qemu-server/<vm>.serial0
  * evidence bundle writing (F2): verdict.json, serial.log, commands.log,
    replay.jsonl, manifest.json, screenshots.md, PNGs, e2fsck.txt, audio.txt,
    perf.json

The frozen gate CLI is `tools/games/gate.sh`, which calls this module's
`phase-install|phase-launch|phase-play|phase-save` subcommands.  Everything
here reports only measured results; a missing capability is a FAIL with the
reason recorded, never a fabricated pass.
"""
import argparse
import base64
import contextlib
import datetime
import glob
import hashlib
import io
import json
import os
import re
import shlex
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request
import uuid

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
DEFAULT_INVENTORY = os.path.join(REPO, "evidence", "games", "inventory.json")
DEFAULT_NAS = "/mnt/fast/games"
DEFAULT_GUEST_URL = "http://192.168.0.160:9999"
DEFAULT_C2 = "root@c2.localdomain"
SCREEN_W, SCREEN_H = 1920, 1080
PLAY_REQUIRED_SECONDS = 300
PHASES = ("install", "launch", "play", "save")
SCHEMA_VERDICT = "hobbyos-games-verdict-v1"
SCHEMA_MANIFEST = "hobbyos-games-manifest-v1"
SCHEMA_PERF = "hobbyos-games-perf-v1"
SCHEMA_AUDIO = "hobbyos-games-audio-v1"
FAULT_RE = re.compile(r"PANIC|FATAL|#PF|#GP|#UD|\[KERNEL\].*fault")


# --------------------------------------------------------------------------
# small utilities
# --------------------------------------------------------------------------
def utc_now():
    return datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def stamp():
    return datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%dT%H%M%SZ")


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def sha256_file(path, chunk=1024 * 1024):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            b = f.read(chunk)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def sha256_text(text):
    return hashlib.sha256(text.encode("utf-8", "surrogateescape")).hexdigest()


def tree_digest(path):
    """Digest of a directory tree using path+size(+link target) metadata.

    Same scheme as stage_server.tree_digest:
      F<TAB>rel<TAB>size / L<TAB>rel<TAB>target, sorted, SHA-256.
    """
    entries = []
    files = 0
    total = 0

    def walk(d, prefix):
        nonlocal files, total
        with os.scandir(d) as it:
            for e in sorted(it, key=lambda x: x.name):
                rel = prefix + "/" + e.name if prefix else e.name
                if e.is_symlink():
                    entries.append("L\t%s\t%s" % (rel, os.readlink(e.path)))
                elif e.is_dir(follow_symlinks=False):
                    walk(e.path, rel)
                elif e.is_file(follow_symlinks=False):
                    sz = e.stat(follow_symlinks=False).st_size
                    entries.append("F\t%s\t%d" % (rel, sz))
                    files += 1
                    total += sz

    walk(path, "")
    entries.sort()
    h = hashlib.sha256()
    for line in entries:
        h.update((line + "\n").encode("utf-8", "surrogateescape"))
    return {"files": files, "entries": len(entries), "bytes": total, "digest": h.hexdigest()}


def read_json(path, default=None):
    try:
        with open(path, "r", encoding="utf-8") as f:
            return json.load(f)
    except (OSError, ValueError):
        return default


def write_json(path, obj):
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    tmp = path + ".tmp.%d" % os.getpid()
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump(obj, f, indent=2, sort_keys=True)
        f.write("\n")
    os.replace(tmp, path)


def git_rev():
    try:
        out = subprocess.run(["git", "-C", REPO, "rev-parse", "HEAD"],
                             capture_output=True, text=True, timeout=10)
        if out.returncode == 0:
            return out.stdout.strip()
    except Exception:
        pass
    return "unknown"


def load_inventory(path):
    inv = read_json(path)
    if not inv:
        raise SystemExit("cannot read inventory JSON: %s" % path)
    return inv


def resolve_app(inventory_path, appid):
    inv = load_inventory(inventory_path)
    try:
        appid_i = int(str(appid).strip())
    except ValueError:
        raise SystemExit("invalid --appid: %r" % appid)
    for a in inv.get("apps", []):
        if int(a.get("appid", -1)) == appid_i:
            a = dict(a)
            a["_inventory"] = inv
            return a
    raise SystemExit("appid %s not found in %s" % (appid, inventory_path))


def log_command(evidence, cmd, rc=None, duration_s=None, note="", env=None):
    """Append one human-readable command record to commands.log."""
    if not evidence:
        return
    os.makedirs(evidence, exist_ok=True)
    parts = ["[%s]" % utc_now()]
    if rc is not None:
        parts.append("rc=%s" % rc)
    if duration_s is not None:
        parts.append("dur=%.2fs" % duration_s)
    parts.append("cmd=%s" % (cmd if isinstance(cmd, str) else " ".join(shlex.quote(str(x)) for x in cmd)))
    if env:
        parts.append("env=%s" % json.dumps(env, sort_keys=True))
    if note:
        parts.append("note=%s" % str(note).replace("\n", " "))
    with open(os.path.join(evidence, "commands.log"), "a", encoding="utf-8") as f:
        f.write(" ".join(parts) + "\n")


def append_text(path, text):
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    with open(path, "a", encoding="utf-8") as f:
        f.write(text)
        if text and not text.endswith("\n"):
            f.write("\n")


# --------------------------------------------------------------------------
# guest HTTP client
# --------------------------------------------------------------------------
class GuestError(RuntimeError):
    pass


class Guest:
    """Talks to the in-guest diagnostic HTTP service (uid 1000 hobby)."""

    def __init__(self, base_url=DEFAULT_GUEST_URL, retries=3):
        self.base_url = base_url.rstrip("/")
        self.retries = retries

    def _get(self, path, timeout=30, params=None):
        url = self.base_url + path
        if params:
            url += "?" + urllib.parse.urlencode(params)
        last = None
        for attempt in range(self.retries):
            try:
                with urllib.request.urlopen(url, timeout=timeout) as r:
                    return json.loads(r.read().decode("utf-8", "replace"))
            except Exception as e:  # connection refused / timeout / bad json
                last = e
                time.sleep(0.5 * (attempt + 1))
        raise GuestError("guest diag request failed (%s): %s" % (path, last))

    def ping(self, timeout=5):
        try:
            r = self._get("/ping", timeout=timeout)
            return bool(r.get("ok"))
        except Exception:
            return False

    def run(self, script, timeout=60):
        """Run a bash script in the guest; stdout+stderr returned in out.

        Scripts are base64-embedded so quoting inside the diag `cmd=` query is
        never an issue.  The diagnostic server runs `bash -lc` as uid 1000.
        """
        b64 = base64.b64encode(script.encode("utf-8")).decode("ascii")
        cmd = "echo %s | base64 -d | bash" % b64
        t = max(1, int(timeout))
        r = self._get("/run", timeout=t + 15, params={"cmd": cmd, "t": str(t)})
        code = r.get("code")
        out = r.get("out", "")
        if code == -999:
            raise GuestError("guest command timed out after %ss: %s" % (t, out[-500:]))
        if code == -1:
            raise GuestError("guest diag exception: %s" % out[-500:])
        return {"code": code, "out": out}

    def run_checked(self, script, timeout=60):
        r = self.run(script, timeout=timeout)
        if r["code"] != 0:
            raise GuestError("guest script failed rc=%s: %s" % (r["code"], r["out"][-800:]))
        return r["out"]

    def put_text(self, text, path, mode=0o755):
        b64 = base64.b64encode(text.encode("utf-8")).decode("ascii")
        if len(b64) > 58000:
            raise GuestError("script too large for single diag call (%d bytes b64)" % len(b64))
        q = shlex.quote(path)
        script = "echo %s | base64 -d > %s && chmod %o %s" % (b64, q, mode, q)
        r = self.run(script, timeout=30)
        if r["code"] != 0:
            raise GuestError("put_text %s failed rc=%s: %s" % (path, r["code"], r["out"][-500:]))

    # -- background jobs ---------------------------------------------------
    @staticmethod
    def job_paths(tag):
        return {
            "script": "/tmp/hgos-%s.sh" % tag,
            "python": "/tmp/hgos-%s.py" % tag,
            "runner": "/tmp/hgos-%s.runner.sh" % tag,
            "log": "/tmp/hgos-%s.log" % tag,
            "rc": "/tmp/hgos-%s.rc" % tag,
            "done": "/tmp/hgos-%s.done" % tag,
            "pid": "/tmp/hgos-%s.pid" % tag,
        }

    def start_job(self, tag, script_text, interpreter="bash"):
        p = self.job_paths(tag)
        script_path = p["python"] if interpreter == "python3" else p["script"]
        self.put_text(script_text, script_path, 0o755)
        runner = (
            "#!/bin/bash\n"
            "rm -f %(log)s %(rc)s %(done)s\n"
            "%(interp)s %(script)s > %(log)s 2>&1\n"
            "echo $? > %(rc)s\n"
            "echo done > %(done)s\n"
        ) % {"log": shlex.quote(p["log"]), "rc": shlex.quote(p["rc"]),
             "done": shlex.quote(p["done"]), "interp": interpreter,
             "script": shlex.quote(script_path)}
        self.put_text(runner, p["runner"], 0o755)
        start = (
            "rm -f %(done)s %(rc)s %(log)s %(pid)s; "
            "( nohup bash %(runner)s > /dev/null 2>&1 < /dev/null & "
            "echo $! > %(pid)s ); echo started"
        ) % {"done": shlex.quote(p["done"]), "rc": shlex.quote(p["rc"]),
             "log": shlex.quote(p["log"]), "pid": shlex.quote(p["pid"]),
             "runner": shlex.quote(p["runner"])}
        r = self.run(start, timeout=15)
        if r["code"] != 0 or "started" not in r["out"]:
            raise GuestError("start_job %s failed: %s" % (tag, r["out"][-400:]))
        return p

    def job_status(self, tag):
        p = self.job_paths(tag)
        script = (
            "if [ -f {done} ]; then echo DONE; "
            "elif [ -f {pid} ] && kill -0 $(cat {pid}) 2>/dev/null; then echo RUNNING; "
            "else echo DEAD; fi; "
            "stat -c %s {log} 2>/dev/null || echo 0"
        ).format(done=shlex.quote(p["done"]), pid=shlex.quote(p["pid"]), log=shlex.quote(p["log"]))
        try:
            out = self.run(script, timeout=15)["out"].strip().splitlines()
        except GuestError as e:
            return {"state": "UNKNOWN", "log_bytes": 0, "error": str(e)}
        state = out[0].strip() if out else "UNKNOWN"
        try:
            log_bytes = int(out[-1].strip())
        except ValueError:
            log_bytes = 0
        return {"state": state, "log_bytes": log_bytes, "paths": p}

    def job_rc(self, tag):
        p = self.job_paths(tag)
        r = self.run("cat %s 2>/dev/null || echo -1" % shlex.quote(p["rc"]), timeout=10)
        try:
            return int(r["out"].strip().splitlines()[-1])
        except Exception:
            return -1

    def read_guest_file(self, path, max_bytes=40000):
        """Read a text file from the guest, returning at most max_bytes tail."""
        script = (
            "python3 - <<'EOF'\n"
            "p=%r\n"
            "m=%d\n"
            "try:\n"
            "    b=open(p,'rb').read()\n"
            "    s=b.decode('utf-8','replace')\n"
            "    print(s[-m:])\n"
            "except Exception as e:\n"
            "    print('READERR', e)\n"
            "EOF" % (path, max_bytes)
        )
        return self.run(script, timeout=20)["out"]


# --------------------------------------------------------------------------
# QMP / serial / host helpers
# --------------------------------------------------------------------------
REMOTE_QMP = r'''
import base64, json, socket, sys, time
sock_path = sys.argv[1]
req = json.loads(base64.b64decode(sys.argv[2]).decode())
W, H = 1920, 1080
KEYMAP = {" ": "spc", "\n": "ret", "\t": "tab", "-": "minus", "=": "equal",
          ".": "dot", ",": "comma", "/": "slash", ";": "semicolon", "'": "apostrophe",
          "[": "bracket_left", "]": "bracket_right", "\\": "backslash", "`": "grave_accent",
          ":": "shift+semicolon", "_": "shift+minus", '"': "shift+apostrophe",
          "!": "shift+1", "@": "shift+2", "#": "shift+3", "$": "shift+4", "%": "shift+5",
          "^": "shift+6", "&": "shift+7", "*": "shift+8", "(": "shift+9", ")": "shift+0",
          "?": "shift+slash", ">": "shift+dot", "<": "shift+comma", "+": "shift+equal",
          "|": "shift+backslash", "{": "shift+bracket_left", "}": "shift+bracket_right",
          "~": "shift+grave_accent"}
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.settimeout(20)
s.connect(sock_path)
f = s.makefile("rwb")

def rd():
    while True:
        line = f.readline()
        if not line:
            raise EOFError("qmp closed")
        o = json.loads(line)
        if "event" in o:
            continue
        return o

def cmd(execute, arguments=None):
    m = {"execute": execute}
    if arguments is not None:
        m["arguments"] = arguments
    f.write((json.dumps(m) + "\n").encode())
    f.flush()
    return rd()

rd()
cmd("qmp_capabilities")

def move(x, y):
    return cmd("input-send-event", {"events": [
        {"type": "abs", "data": {"axis": "x", "value": int(x * 0x7FFF / W)}},
        {"type": "abs", "data": {"axis": "y", "value": int(y * 0x7FFF / H)}}]})

def button(down):
    return cmd("input-send-event", {"events": [
        {"type": "btn", "data": {"button": "left", "down": down}}]})

def key(q):
    keys = [{"type": "qcode", "data": k} for k in q.split("+")]
    return cmd("send-key", {"keys": keys})

op = req["op"]
out = {"ok": True}
if op == "shot":
    out["reply"] = cmd("screendump", {"filename": req["path"]})
elif op == "move":
    out["reply"] = move(req["x"], req["y"])
elif op == "click":
    move(req["x"], req["y"])
    time.sleep(0.15)
    button(True)
    time.sleep(0.09)
    button(False)
    time.sleep(req.get("settle", 0.35))
elif op == "key":
    for q in req["keys"]:
        out["reply"] = key(q)
        time.sleep(req.get("sleep", 0.12))
elif op == "type":
    for ch in req["text"]:
        if ch in KEYMAP:
            key(KEYMAP[ch])
        elif ch.isupper():
            key("shift+" + ch.lower())
        else:
            key(ch)
        time.sleep(0.12)
elif op == "drag":
    x1, y1, x2, y2 = req["x1"], req["y1"], req["x2"], req["y2"]
    steps = req.get("steps", 12)
    move(x1, y1)
    time.sleep(0.2)
    button(True)
    time.sleep(0.2)
    for i in range(1, steps + 1):
        move(x1 + (x2 - x1) * i // steps, y1 + (y2 - y1) * i // steps)
        time.sleep(0.06)
    time.sleep(0.2)
    button(False)
    time.sleep(req.get("settle", 0.4))
elif op == "hmp":
    out["reply"] = cmd("human-monitor-command", {"command-line": req["cmd"]})
elif op == "status":
    out["reply"] = cmd("query-status")
elif op == "raw":
    out["reply"] = cmd(req["execute"], req.get("arguments"))
else:
    raise SystemExit("bad qmp op " + op)
print(json.dumps(out))
'''

REMOTE_SERIALCAP = r'''#!/usr/bin/env python3
import os, socket, sys, time
sock, out, pidfile, stopfile, metafile = sys.argv[1:6]
try:
    open(pidfile, "w").write(str(os.getpid()))
except Exception:
    pass

def meta(msg):
    try:
        with open(metafile, "a") as f:
            f.write("%s %s\n" % (time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()), msg))
    except Exception:
        pass

meta("start sock=%s" % sock)
last_err = None
with open(out, "ab", buffering=0) as f:
    while not os.path.exists(stopfile):
        try:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.settimeout(1.0)
            s.connect(sock)
            meta("connected")
            last_err = None
            while not os.path.exists(stopfile):
                try:
                    d = s.recv(65536)
                except socket.timeout:
                    continue
                if not d:
                    meta("eof")
                    break
                f.write(d)
            s.close()
        except Exception as e:
            msg = str(e)
            if msg != last_err:
                meta("connect_error %s" % msg)
                last_err = msg
            time.sleep(0.5)
meta("stopped")
'''


class PlatformError(RuntimeError):
    pass


class Platform:
    def __init__(self, cfg):
        self.cfg = dict(cfg)
        self.vm = str(self.cfg.get("vm", 214))
        self.c2_host = self.cfg.get("c2_host") or DEFAULT_C2
        self.guest = Guest(self.cfg.get("guest_url") or DEFAULT_GUEST_URL)
        self.qmp_socket_path = self.cfg.get("qmp_socket") or ("/var/run/qemu-server/%s.qmp" % self.vm)
        self.serial_socket_path = self.cfg.get("serial_socket") or ("/var/run/qemu-server/%s.serial0" % self.vm)
        self.disk_path = self.cfg.get("disk_path") or ""
        self._serial_helper_installed = False

    # -- ssh ---------------------------------------------------------------
    def ssh(self, remote_cmd, input_bytes=None, timeout=60, check=False):
        argv = ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10",
                self.c2_host, remote_cmd]
        try:
            p = subprocess.run(argv, input=input_bytes, capture_output=True, timeout=timeout)
        except subprocess.TimeoutExpired as e:
            raise PlatformError("ssh timed out after %ss: %s" % (timeout, remote_cmd[:160]))
        if check and p.returncode != 0:
            raise PlatformError("ssh rc=%s: %s: %s" % (p.returncode, remote_cmd[:160],
                                                        p.stderr.decode("utf-8", "replace")[-400:]))
        return p.returncode, p.stdout, p.stderr

    # -- QMP ---------------------------------------------------------------
    def qmp(self, payload, timeout=40):
        b64 = base64.b64encode(json.dumps(payload).encode()).decode()
        remote = "python3 - %s %s" % (shlex.quote(self.qmp_socket_path), shlex.quote(b64))
        rc, out, err = self.ssh(remote, input_bytes=REMOTE_QMP.encode(), timeout=timeout, check=False)
        if rc != 0:
            raise PlatformError("qmp %s failed rc=%s: %s" % (
                payload.get("op"), rc, (err or out).decode("utf-8", "replace")[-500:]))
        text = out.decode("utf-8", "replace").strip().splitlines()
        for line in reversed(text):
            try:
                o = json.loads(line)
                if not o.get("ok", True):
                    raise PlatformError("qmp error: %s" % o)
                if isinstance(o.get("reply"), dict) and "error" in o["reply"]:
                    raise PlatformError("qmp error: %s" % o["reply"]["error"])
                return o
            except ValueError:
                continue
        raise PlatformError("qmp bad reply: %s" % out[-300:])

    def move(self, x, y):
        return self.qmp({"op": "move", "x": int(x), "y": int(y)})

    def click(self, x, y, settle=0.35):
        return self.qmp({"op": "click", "x": int(x), "y": int(y), "settle": settle})

    def key(self, qcodes, sleep=0.12):
        if isinstance(qcodes, str):
            qcodes = [qcodes]
        return self.qmp({"op": "key", "keys": qcodes, "sleep": sleep})

    def type_text(self, text):
        return self.qmp({"op": "type", "text": text})

    def drag(self, x1, y1, x2, y2):
        return self.qmp({"op": "drag", "x1": x1, "y1": y1, "x2": x2, "y2": y2})

    def guest_shot(self, out_ppm, timeout=45):
        """Capture the guest X11 root window via XGetImage and POST it back.

        Opt-in with HOBBIOS_SHOT_MODE=guest.  Needed when a game's Vulkan/D3D
        presentation makes the QEMU VGA scanout (QMP screendump) disagree with
        the X server's actual framebuffer.
        """
        import http.server, socket, threading
        host = urllib.parse.urlparse(self.guest.base_url).hostname or "192.168.0.142"
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            s.connect((host, 9999))
            ws_ip = s.getsockname()[0]
        finally:
            s.close()
        got = {"ok": False}

        class H(http.server.BaseHTTPRequestHandler):
            def do_POST(self):
                n = int(self.headers.get("Content-Length", "0"))
                data = self.rfile.read(n)
                if data.startswith(b"P6"):
                    with open(out_ppm, "wb") as f:
                        f.write(data)
                    got["ok"] = True
                self.send_response(200)
                self.end_headers()
                self.wfile.write(b"OK")
            def log_message(self, *a):
                pass

        srv = http.server.HTTPServer(("0.0.0.0", 0), H)
        port = srv.server_address[1]
        th = threading.Thread(target=srv.handle_request, daemon=True)
        th.start()
        script = r'''python3 - <<'PYEOF'
import ctypes, urllib.request
X=ctypes.CDLL('libX11.so.6')
X.XOpenDisplay.argtypes=[ctypes.c_char_p]; X.XOpenDisplay.restype=ctypes.c_void_p
X.XDefaultRootWindow.argtypes=[ctypes.c_void_p]; X.XDefaultRootWindow.restype=ctypes.c_ulong
X.XGetImage.argtypes=[ctypes.c_void_p,ctypes.c_ulong,ctypes.c_int,ctypes.c_int,ctypes.c_uint,ctypes.c_uint,ctypes.c_ulong,ctypes.c_int]; X.XGetImage.restype=ctypes.c_void_p
X.XDestroyImage.argtypes=[ctypes.c_void_p]
class XImage(ctypes.Structure):
    _fields_=[('width',ctypes.c_int),('height',ctypes.c_int),('xoffset',ctypes.c_int),('format',ctypes.c_int),('data',ctypes.c_void_p),('byte_order',ctypes.c_int),('bitmap_unit',ctypes.c_int),('bitmap_bit_order',ctypes.c_int),('bitmap_pad',ctypes.c_int),('depth',ctypes.c_int),('bytes_per_line',ctypes.c_int),('bits_per_pixel',ctypes.c_int),('red_mask',ctypes.c_ulong),('green_mask',ctypes.c_ulong),('blue_mask',ctypes.c_ulong)]
d=X.XOpenDisplay(b':0'); root=X.XDefaultRootWindow(d)
w,h=1920,1080
img=X.XGetImage(d,root,0,0,w,h,0xffffffff,2)
im=ctypes.cast(img,ctypes.POINTER(XImage)).contents
buf=ctypes.string_at(im.data, im.bytes_per_line*im.height)
bpp=im.bits_per_pixel//8; bpl=im.bytes_per_line
out=bytearray(b'P6\n%d %d\n255\n'%(w,h))
mv=memoryview(buf)
# TrueColor BGRX little-endian (red_mask 0xff0000)
row=bytearray(w*3)
for y in range(h):
    off=y*bpl
    for x in range(w):
        p=off+x*bpp
        row[3*x]=buf[p+2]; row[3*x+1]=buf[p+1]; row[3*x+2]=buf[p]
    out += row
X.XDestroyImage(img)
urllib.request.urlopen(urllib.request.Request('http://__WSIP__:__PORT__/shot.ppm', data=bytes(out)), timeout=30).read()
print('posted')
PYEOF'''.replace("__WSIP__", ws_ip).replace("__PORT__", str(port))
        try:
            r = self.guest.run(script, timeout=timeout)
            if r.get("code") != 0:
                raise PlatformError("guest_shot failed rc=%s: %s" % (r.get("code"), r.get("out", "")[-400:]))
        finally:
            th.join(timeout=5)
            srv.server_close()
        if not got["ok"]:
            raise PlatformError("guest_shot: no PPM received from guest")
        return out_ppm

    def shot(self, out_ppm, timeout=45):
        if os.environ.get("HOBBIOS_SHOT_MODE", "").strip().lower() == "guest":
            return self.guest_shot(out_ppm, timeout=timeout)
        remote = "/tmp/hgos-shot-%s.ppm" % uuid.uuid4().hex[:10]
        self.qmp({"op": "shot", "path": remote})
        time.sleep(0.25)
        rc, data, err = self.ssh("cat %s" % shlex.quote(remote), timeout=timeout, check=True)
        self.ssh("rm -f %s" % shlex.quote(remote), timeout=15)
        if not data.startswith(b"P6"):
            raise PlatformError("screendump did not return a P6 PPM (got %d bytes: %r)" % (
                len(data), data[:40]))
        with open(out_ppm, "wb") as f:
            f.write(data)
        return out_ppm

    # -- serial capture ----------------------------------------------------
    def serial_start(self, tag, evidence=None):
        if not self._serial_helper_installed:
            rc, _, err = self.ssh("cat > /tmp/hobbyos-games-serialcap.py", input_bytes=REMOTE_SERIALCAP.encode(), timeout=30)
            if rc != 0:
                raise PlatformError("cannot install serialcap helper: %s" % err.decode("utf-8", "replace")[-300:])
            self._serial_helper_installed = True
        token = "%s-%s" % (re.sub(r"[^A-Za-z0-9_.-]", "_", str(tag)), uuid.uuid4().hex[:8])
        base = "/tmp/hgos-serial-%s" % token
        paths = {"log": base + ".log", "pid": base + ".pid", "stop": base + ".stop", "meta": base + ".meta"}
        remote = (
            "rm -f {log} {pid} {stop} {meta}; "
            "( nohup python3 /tmp/hobbyos-games-serialcap.py {sock} {log} {pid} {stop} {meta} "
            "> /dev/null 2>&1 < /dev/null & ); sleep 0.3; echo started"
        ).format(sock=shlex.quote(self.serial_socket_path), log=shlex.quote(paths["log"]),
                 pid=shlex.quote(paths["pid"]), stop=shlex.quote(paths["stop"]),
                 meta=shlex.quote(paths["meta"]))
        rc, out, err = self.ssh(remote, timeout=30)
        if rc != 0:
            raise PlatformError("serial capture start failed: %s" % err.decode("utf-8", "replace")[-300:])
        # Wait briefly for the helper to connect at least once.
        connected = False
        meta_text = ""
        deadline = time.time() + 4.0
        while time.time() < deadline:
            rc, m, _ = self.ssh("cat %s 2>/dev/null || true" % shlex.quote(paths["meta"]), timeout=15)
            meta_text = m.decode("utf-8", "replace")
            if "connected" in meta_text:
                connected = True
                break
            if "connect_error" in meta_text and time.time() > deadline - 2.0:
                break
            time.sleep(0.3)
        cap = {"token": token, "paths": paths, "connected": connected,
               "meta_start": meta_text, "started_at": utc_now()}
        log_command(evidence, "serial-capture start sock=%s token=%s connected=%s" % (
            self.serial_socket_path, token, connected))
        if not connected:
            # Clean up so we do not leave a zombie helper; caller decides fail.
            self.ssh("touch %s; sleep 0.2; p=$(cat %s 2>/dev/null); [ -n \"$p\" ] && kill $p 2>/dev/null; rm -f %s %s %s %s" % (
                shlex.quote(paths["stop"]), shlex.quote(paths["pid"]),
                shlex.quote(paths["log"]), shlex.quote(paths["pid"]),
                shlex.quote(paths["stop"]), shlex.quote(paths["meta"])), timeout=20)
            cap["error"] = "serial socket did not accept connection within 4s: %s" % meta_text.strip()
            return cap
        return cap

    def serial_stop(self, cap, evidence=None, phase=""):
        if not cap:
            return {"bytes": 0, "connected": False, "error": "no capture"}
        p = cap["paths"]
        remote = (
            "touch {stop}; sleep 0.6; pid=$(cat {pid} 2>/dev/null); "
            "[ -n \"$pid\" ] && kill -0 \"$pid\" 2>/dev/null && kill \"$pid\" 2>/dev/null; "
            "sleep 0.2; cat {meta} 2>/dev/null; echo ---META-END---"
        ).format(stop=shlex.quote(p["stop"]), pid=shlex.quote(p["pid"]), meta=shlex.quote(p["meta"]))
        rc, meta_b, _ = self.ssh(remote, timeout=25)
        rc, data, _ = self.ssh("cat %s 2>/dev/null || true" % shlex.quote(p["log"]), timeout=60)
        rc, meta_b, _ = self.ssh("cat %s 2>/dev/null || true" % shlex.quote(p["meta"]), timeout=20)
        self.ssh("rm -f %s %s %s %s" % tuple(shlex.quote(p[k]) for k in ("log", "pid", "stop", "meta")), timeout=20)
        offset = 0
        if evidence:
            spath = os.path.join(evidence, "serial.log")
            try:
                offset = os.path.getsize(spath)   # where THIS capture's bytes start
            except OSError:
                offset = 0
            with open(spath, "ab") as f:
                if phase:
                    # Keep raw serial only; segment notes go to commands.log.
                    pass
                f.write(data)
        meta = meta_b.decode("utf-8", "replace")
        connected_all = ("connected" in meta) or cap.get("connected", False)
        res = {"bytes": len(data), "connected": connected_all, "meta": meta,
               "token": cap["token"], "offset": offset}
        if evidence:
            log_command(evidence, "serial-capture stop token=%s bytes=%d phase=%s" % (
                cap["token"], len(data), phase),
                note="meta=" + meta.replace("\n", " | ")[-500:])
        return res

    @staticmethod
    def scan_serial(serial_path, since=0):
        """Scan a serial log for fault rows.

        serial.log is appended across phases and repeated runs into the same
        evidence directory, so a stale fault line from an earlier capture used
        to fail every later phase.  `since` is the byte offset where THIS
        capture's data begins (Platform.serial_stop returns it as "offset"):
        only bytes from there on belong to the phase being judged."""
        data = b""
        if os.path.exists(serial_path):
            with open(serial_path, "rb") as f:
                if since and since > 0:
                    f.seek(since)
                data = f.read()
        text = data.decode("utf-8", "replace")
        matches = []
        for m in FAULT_RE.finditer(text):
            # capture the line containing the match
            start = text.rfind("\n", 0, m.start()) + 1
            end = text.find("\n", m.end())
            if end < 0:
                end = len(text)
            matches.append(text[start:end][:400])
        # dedupe preserving order
        seen = set()
        uniq = []
        for line in matches:
            if line not in seen:
                seen.add(line)
                uniq.append(line)
        return {"bytes": len(data), "match_count": len(matches), "lines": uniq[:50]}

    # -- guest / reboot / processes ---------------------------------------
    def wait_ping(self, timeout=240, want=True, poll=1.5):
        deadline = time.time() + timeout
        t0 = time.time()
        while time.time() < deadline:
            ok = self.guest.ping(timeout=3)
            if ok == want:
                return {"ok": True, "after_s": round(time.time() - t0, 2)}
            time.sleep(poll)
        return {"ok": False, "after_s": round(time.time() - t0, 2)}

    def procs(self):
        script = (
            "python3 - <<'EOF'\n"
            "import glob, json\n"
            "rows = []\n"
            "for p in sorted(glob.glob('/proc/[0-9]*/cmdline')):\n"
            "    pid = p.split('/')[2]\n"
            "    try:\n"
            "        b = open(p, 'rb').read()\n"
            "        c = b.replace(b'\\0', b' ').decode('utf-8', 'replace').strip()\n"
            "    except Exception:\n"
            "        continue\n"
            "    if c:\n"
            "        rows.append([int(pid), c])\n"
            "print(json.dumps(rows))\n"
            "EOF"
        )
        out = self.guest.run(script, timeout=45)["out"].strip()
        # output may contain trailing newline; find the JSON line
        for line in reversed(out.splitlines()):
            line = line.strip()
            if line.startswith("["):
                try:
                    return [{"pid": int(pid), "cmd": cmd} for pid, cmd in json.loads(line)]
                except ValueError:
                    continue
        raise GuestError("cannot parse guest process list: %s" % out[-300:])

    def proc_metrics(self, pid):
        script = (
            "python3 - <<'EOF'\n"
            "import json\n"
            "p = %d\n"
            "out = {}\n"
            "try:\n"
            "    t = open('/proc/%%d/status' %% p).read()\n"
            "    for key in ('VmRSS', 'Threads', 'VmSize'):\n"
            "        for ln in t.splitlines():\n"
            "            if ln.startswith(key + ':'):\n"
            "                out[key] = ln.split(':', 1)[1].strip()\n"
            "except Exception as e:\n"
            "    out['status_error'] = str(e)\n"
            "try:\n"
            "    st = open('/proc/%%d/statm' %% p).read().split()\n"
            "    if len(st) >= 2:\n"
            "        out['statm_size_pages'] = int(st[0])\n"
            "        out['statm_resident_pages'] = int(st[1])\n"
            "        out['rss_kb'] = int(st[1]) * 4\n"
            "except Exception as e:\n"
            "    out['statm_error'] = str(e)\n"
            "print(json.dumps(out))\n"
            "EOF" % pid
        )
        try:
            out = self.guest.run(script, timeout=10)["out"].strip()
            for line in reversed(out.splitlines()):
                if line.startswith("{"):
                    return json.loads(line)
        except Exception:
            pass
        return {}

    def sync_guest(self):
        try:
            self.guest.run("sudo -n sync; echo synced", timeout=20)
            return True
        except Exception:
            return False

    def reboot_guest(self, timeout=300, evidence=None):
        """Reboot VM; returns dict with method/timings. Tries guest reboot, falls
        back to QMP reset (HobbyOS has no ACPI daemon)."""
        t0 = time.time()
        method = "guest-sudo-reboot"
        log_command(evidence, "reboot: guest sync + sudo -n reboot; fallback qm reset %s" % self.vm)
        self.sync_guest()
        down = False
        try:
            self.guest.run("( sleep 0.3; sudo -n reboot ) >/dev/null 2>&1 & echo requested", timeout=8)
        except Exception:
            pass
        deadline = time.time() + 40
        while time.time() < deadline:
            ok = self.guest.ping(timeout=2)
            if not ok:
                down = True
                break
            time.sleep(1.0)
        if not down:
            method = "qm-reset"
            rc, out, err = self.ssh("qm reset %s" % shlex.quote(self.vm), timeout=30)
            log_command(evidence, "qm reset %s" % self.vm, rc=rc,
                        note=(err or out).decode("utf-8", "replace").strip()[:200])
            # wait for it to go down
            for _ in range(20):
                if not self.guest.ping(timeout=2):
                    down = True
                    break
                time.sleep(0.5)
        else:
            log_command(evidence, "guest sudo -n reboot", rc=0, note="diag went down after %.1fs" % (time.time() - t0))
        down_at = time.time()
        up = self.wait_ping(timeout=timeout, want=True, poll=2.0)
        up_at = time.time()
        return {
            "method": method,
            "went_down": down,
            "ping_down_after_s": round(down_at - t0, 2),
            "ping_up_after_s": round(up_at - t0, 2),
            "ping_up": up,
            "total_s": round(up_at - t0, 2),
        }

    def wait_steam(self, timeout=150):
        """Wait until the Steam client processes are present in the guest."""
        t0 = time.time()
        deadline = t0 + timeout
        while time.time() < deadline:
            try:
                procs = self.procs()
                if any("steamrt64/steam" in p["cmd"] or "/steam.sh" in p["cmd"] for p in procs):
                    return {"ok": True, "after_s": round(time.time() - t0, 2)}
            except Exception:
                pass
            time.sleep(3)
        return {"ok": False, "after_s": round(time.time() - t0, 2)}

    # -- audio probe -------------------------------------------------------
    def audio_probe(self, evidence, appid):
        script = r'''
python3 - <<'EOF'
import glob, json, os, subprocess
out = {}
def run(cmd, t=8):
    try:
        p = subprocess.run(cmd, shell=True, capture_output=True, text=True, timeout=t)
        return (p.stdout + p.stderr)[-6000:]
    except Exception as e:
        return "ERR %s" % e
out["pulse_pids"] = [p.split("/")[2] for p in glob.glob("/proc/[0-9]*/cmdline")
                     if b"pulseaudio" in open(p, "rb").read()]
out["pactl_info"] = run("pactl info", 6)
out["pactl_sinks"] = run("pactl list short sinks", 6)
out["pactl_sink_inputs"] = run("pactl list short sink-inputs", 6)
out["dev_snd"] = sorted(glob.glob("/dev/snd/*"))
out["pulse_log_tail"] = ""
try:
    out["pulse_log_tail"] = open("/var/log/hobbyos-pulse.log", errors="replace").read()[-3000:]
except Exception as e:
    out["pulse_log_tail"] = "ERR %s" % e
out["alsa_bridge_tail"] = ""
try:
    out["alsa_bridge_tail"] = open("/var/log/hobbyos-alsa-bridge.log", errors="replace").read()[-3000:]
except Exception as e:
    out["alsa_bridge_tail"] = "ERR %s" % e
print(json.dumps(out))
EOF
'''
        try:
            r = self.guest.run(script, timeout=30)
            data = None
            for line in reversed(r["out"].strip().splitlines()):
                if line.startswith("{"):
                    try:
                        data = json.loads(line)
                        break
                    except ValueError:
                        pass
            if data is None:
                raise GuestError("audio probe returned no JSON: %s" % r["out"][-300:])
        except Exception as e:
            data = {"error": str(e)}
        sinks = (data.get("pactl_sinks") or "").strip()
        inputs = (data.get("pactl_sink_inputs") or "").strip()
        info = (data.get("pactl_info") or "").strip()
        pulse_running = bool(data.get("pulse_pids"))
        pactl_ok = ("Server Name" in info) and ("Connection failure" not in info) \
            and ("pa_context_connect() failed" not in info)
        input_rows = [ln for ln in inputs.splitlines()
                      if ln and ln[0].isdigit() and "failure" not in ln.lower()]
        sink_rows = [ln for ln in sinks.splitlines()
                     if ln and ln[0].isdigit() and "failure" not in ln.lower()]
        if data.get("error"):
            disposition = "UNMEASURED (%s)" % str(data["error"])[:160]
        elif pactl_ok and input_rows:
            disposition = "PULSE_STREAM_PRESENT (sink-inputs: %s)" % input_rows[0][:120]
        elif pactl_ok and any("auto_null" in s or "null" in s.lower() for s in sink_rows):
            disposition = "SILENT (PulseAudio running with null sink only; QEMU audiodev none)"
        elif pactl_ok and sink_rows:
            disposition = "DEVICE_PRESENT (sinks: %s)" % sink_rows[0][:120]
        elif pulse_running:
            disposition = ("SILENT (PulseAudio process present but pactl cannot connect: %s)"
                           % (info.splitlines()[0][:120] if info else "no pactl output"))
        else:
            disposition = "NO_PULSEAUDIO_PROCESS"
        doc = {
            "schema": SCHEMA_AUDIO,
            "appid": int(appid) if str(appid).isdigit() else appid,
            "measured_at": utc_now(),
            "disposition": disposition,
            "probe": data,
        }
        if evidence:
            with open(os.path.join(evidence, "audio.txt"), "w", encoding="utf-8") as f:
                f.write("# HobbyOS games audio probe (F2)\n")
                f.write("schema: %s\n" % SCHEMA_AUDIO)
                f.write("appid: %s\n" % doc["appid"])
                f.write("measured_at: %s\n" % doc["measured_at"])
                f.write("disposition: %s\n" % disposition)
                f.write("\n--- guest probe (raw) ---\n")
                f.write(json.dumps(data, indent=2, sort_keys=True) + "\n")
        log_command(evidence, "audio-probe guest (pactl/status/pulse logs)", note=disposition)
        return doc

    # -- host e2fsck -------------------------------------------------------
    def host_e2fsck(self, evidence, timeout=1800):
        """Cleanly stop the VM, copy its sparse disk on c2, run e2fsck -fn on
        partition 2, restart the VM.  Writes evidence/e2fsck.txt; returns dict."""
        t_all = time.time()
        disk = self.disk_path
        if not disk:
            # discover from `qm config <vm>` (args line has file=...)
            rc, out, err = self.ssh("qm config %s" % shlex.quote(self.vm), timeout=20)
            text = out.decode("utf-8", "replace")
            m = re.search(r"file=([^,\s]+)", text)
            if m:
                disk = m.group(1)
        lines = []
        lines.append("# HobbyOS games e2fsck evidence (F2)")
        lines.append("schema: hobbyos-games-e2fsck-v1")
        lines.append("timestamp: %s" % utc_now())
        lines.append("vm: %s" % self.vm)
        lines.append("method: host e2fsck -fn on a sparse copy of the VM disk (partition 2)")
        lines.append("disk: %s" % (disk or "<unknown>"))
        res = {"method": "host-e2fsck-copy", "disk": disk, "rc": None, "ok": False}
        if not disk:
            lines.append("error: could not determine VM disk path from qm config")
            lines.append("exit_code: unavailable")
            self._write_fsck(evidence, lines)
            return res
        script = r'''#!/bin/bash
set +e
VM=%(vm)s
DISK=%(disk)s
TMP="$(dirname "$DISK")/hgos-fsck-$VM.raw"
echo "STAGE stop"
# guest already ran sync before this script; HobbyOS has no ACPI daemon, so use
# qm stop (power-cut equivalent after sync) and let the guest journal replay on
# the next boot.
qm stop "$VM" >/tmp/hgos-qm-stop.log 2>&1
STOP_RC=$?
for i in $(seq 1 25); do
  qm status "$VM" 2>/dev/null | grep -q "status: stopped" && break
  sleep 1
done
echo "STOP_RC=$STOP_RC $(qm status "$VM" 2>/dev/null)"
# Raw disks (or sparse raw copies) attach through losetup -P; a qcow2 CoW
# overlay (per-game VM clones backed by VM 214's raw disk) cannot be
# partition-scanned by losetup, so export it read-only through qemu-nbd.
FMT=$(qemu-img info "$DISK" 2>/dev/null | awk -F': ' '/^file format:/{print $2; exit}')
echo "DISK_FORMAT=${FMT:-unknown}"
LOOP=""
NBD=""
PART=""
DEV=""
if [ "$FMT" = "qcow2" ]; then
  modprobe nbd max_part=16 >/dev/null 2>&1
  for d in /dev/nbd0 /dev/nbd1 /dev/nbd2 /dev/nbd3 /dev/nbd4 /dev/nbd5 /dev/nbd6 /dev/nbd7 /dev/nbd8 /dev/nbd9 /dev/nbd10 /dev/nbd11 /dev/nbd12 /dev/nbd13 /dev/nbd14 /dev/nbd15; do
    n=${d#/dev/}
    [ -e "/sys/block/$n/pid" ] && continue
    echo "STAGE qemu-nbd --read-only --format=qcow2 --connect=$d $DISK"
    if qemu-nbd --read-only --format=qcow2 --connect="$d" "$DISK" 2>/dev/null; then
      NBD=$d
      break
    fi
  done
  if [ -n "$NBD" ]; then
    for i in $(seq 1 30); do
      [ -b "${NBD}p2" ] && break
      blockdev --rereadpt "$NBD" >/dev/null 2>&1
      sleep 1
    done
    PART="${NBD}p2"
    DEV="$NBD"
  fi
else
  echo "STAGE losetup -r $DISK"
  LOOP=$(losetup --show -r -P -f "$DISK" 2>&1)
  echo "LOOP_DEV=$LOOP"
  PART="${LOOP}p2"
  DEV="$LOOP"
fi
if [ -n "$DEV" ] && [ -b "$DEV" ] && [ -b "$PART" ]; then
  echo "STAGE e2fsck -fn $PART"
  e2fsck -fn "$PART" 2>&1
  FSCK_RC=$?
  echo "FSCK_RC=$FSCK_RC"
else
  echo "FSCK_RC=unavailable (nbd/loop/partition not created)"
  FSCK_RC=254
fi
if [ -n "$NBD" ] && [ -b "$NBD" ]; then qemu-nbd --disconnect "$NBD" >/dev/null 2>&1; fi
if [ -n "$LOOP" ] && [ -b "$LOOP" ]; then losetup -d "$LOOP" 2>/dev/null; fi
echo "STAGE start"
qm start "$VM" >/tmp/hgos-qm-start.log 2>&1
START_RC=$?
echo "START_RC=$START_RC"
for i in $(seq 1 30); do
  qm status "$VM" 2>/dev/null | grep -q "status: running" && break
  sleep 1
done
qm status "$VM" 2>/dev/null
echo "STAGE done"
''' % {"vm": self.vm, "disk": disk}
        self.sync_guest()
        log_command(evidence, "host-e2fsck vm=%s disk=%s (guest sync, qm stop, losetup/qemu-nbd read-only, e2fsck -fn p2, qm start)" % (self.vm, disk))
        try:
            p = subprocess.run(["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10",
                                self.c2_host, "bash -s"], input=script.encode(),
                               capture_output=True, timeout=timeout)
            out = (p.stdout + b"\n--- stderr ---\n" + p.stderr).decode("utf-8", "replace")
            rc = p.returncode
        except subprocess.TimeoutExpired:
            out = "TIMEOUT after %ss running host fsck script" % timeout
            rc = 255
        m = re.search(r"^FSCK_RC=(\d+)\s*$", out, re.M)
        fsck_rc = int(m.group(1)) if m else None
        m_cp = re.search(r"^CP_RC=(\d+) CP_SECONDS=(\d+)", out, re.M)
        res.update({"rc": fsck_rc, "ok": (fsck_rc == 0), "copy_rc": int(m_cp.group(1)) if m_cp else None,
                    "copy_seconds": int(m_cp.group(2)) if m_cp else None,
                    "host_script_rc": rc, "duration_s": round(time.time() - t_all, 1)})
        lines.append("started_at: %s" % utc_now())
        lines.append("exit_code: %s" % (fsck_rc if fsck_rc is not None else "unavailable"))
        lines.append("--- host transcript ---")
        lines.append(out)
        self._write_fsck(evidence, lines)
        log_command(evidence, "host-e2fsck transcript captured", rc=fsck_rc,
                    duration_s=time.time() - t_all, note="ok=%s" % res["ok"])
        # wait for guest + Steam to come back
        up = self.wait_ping(timeout=300, want=True, poll=2.0)
        # HobbyOS does not auto-start Steam; just sample once.  Steam-method
        # save phases call ensure_steam() explicitly after this, and direct
        # launches must not burn 180 s waiting for a client that is not started.
        steam = self.wait_steam(timeout=8)
        res["ping_up"] = up
        res["steam_up"] = steam
        # append post-fsck status to e2fsck.txt
        append_text(os.path.join(evidence, "e2fsck.txt"),
                    "ping_after_fsck_restart: %s\nsteam_after_fsck_restart: %s\n" % (
                        json.dumps(up), json.dumps(steam)))
        return res

    @staticmethod
    def _write_fsck(evidence, lines):
        with open(os.path.join(evidence, "e2fsck.txt"), "w", encoding="utf-8") as f:
            f.write("\n".join(str(x) for x in lines) + "\n")


def make_platform(args):
    cfg = {
        "vm": getattr(args, "vm", 214) or 214,
        "c2_host": getattr(args, "c2_host", None) or DEFAULT_C2,
        "guest_url": getattr(args, "guest_url", None) or DEFAULT_GUEST_URL,
    }
    clone = getattr(args, "clone", None)
    if clone:
        cd = os.path.abspath(clone)
        if not os.path.isdir(cd):
            raise SystemExit("gate: --clone directory not found: %s" % cd)
        cj = os.path.join(cd, "clone.json")
        if not os.path.isfile(cj):
            raise SystemExit("gate: --clone %s has no clone.json descriptor (see tools/games/SCHEMA.md)" % cd)
        data = read_json(cj)
        if not isinstance(data, dict):
            raise SystemExit("gate: invalid clone.json in %s" % cd)
        for k in ("vm", "c2_host", "guest_url", "qmp_socket", "serial_socket", "disk_path"):
            if data.get(k) not in (None, ""):
                cfg[k] = data[k]
        cfg["clone_dir"] = cd
    return Platform(cfg)


# --------------------------------------------------------------------------
# image handling / OCR / screenshots / replay
# --------------------------------------------------------------------------
KEYMAP = {
    " ": "spc", "\n": "ret", "\t": "tab", "-": "minus", "=": "equal",
    ".": "dot", ",": "comma", "/": "slash", ";": "semicolon", "'": "apostrophe",
    "[": "bracket_left", "]": "bracket_right", "\\": "backslash", "`": "grave_accent",
    ":": "shift+semicolon", "_": "shift+minus", '"': "shift+apostrophe",
    "!": "shift+1", "@": "shift+2", "#": "shift+3", "$": "shift+4", "%": "shift+5",
    "^": "shift+6", "&": "shift+7", "*": "shift+8", "(": "shift+9", ")": "shift+0",
    "?": "shift+slash", ">": "shift+dot", "<": "shift+comma", "+": "shift+equal",
    "|": "shift+backslash", "{": "shift+bracket_left", "}": "shift+bracket_right",
    "~": "shift+grave_accent",
}


def parse_ppm(path_or_bytes):
    raw = path_or_bytes if isinstance(path_or_bytes, (bytes, bytearray)) else open(path_or_bytes, "rb").read()
    if raw[:2] != b"P6":
        raise ValueError("not a P6 PPM")
    n = len(raw)
    i = 2

    def token():
        nonlocal i
        while i < n and raw[i:i + 1].isspace():
            i += 1
        j = i
        while j < n and not raw[j:j + 1].isspace():
            j += 1
        t = raw[i:j]
        i = j
        return t

    w = int(token())
    h = int(token())
    mx = int(token())
    # Exactly one whitespace separator follows maxval; pixel data may itself
    # start with 0x0a/0x0d, so never strip more than the separator (or CRLF).
    if raw[i:i + 2] == b"\r\n":
        i += 2
    elif i < n and raw[i:i + 1].isspace():
        i += 1
    data = raw[i:i + w * h * 3]
    if len(data) != w * h * 3:
        raise ValueError("PPM truncated: %d != %d" % (len(data), w * h * 3))
    return {"width": w, "height": h, "maxval": mx, "data": data}


def image_stats(ppm_path):
    p = parse_ppm(ppm_path)
    w, h, data = p["width"], p["height"], p["data"]
    step = 4
    total = 0
    luma_sum = 0.0
    nonblack = 0
    count = 0
    # sample every 4th pixel
    for y in range(0, h, step):
        row = y * w * 3
        for x in range(0, w, step):
            o = row + x * 3
            r, g, b = data[o], data[o + 1], data[o + 2]
            l = 0.2126 * r + 0.7152 * g + 0.0722 * b
            luma_sum += l
            if r > 12 or g > 12 or b > 12:
                nonblack += 1
            count += 1
    mean = luma_sum / max(1, count)
    frac = nonblack / max(1, count)
    is_black = (mean < 2.0 and frac < 0.005) or frac < 0.001
    return {"width": w, "height": h, "mean_luma": round(mean, 3),
            "nonblack_fraction": round(frac, 5), "is_black": bool(is_black)}


def frame_diff(ppm_a, ppm_b):
    a = parse_ppm(ppm_a)
    b = parse_ppm(ppm_b)
    if (a["width"], a["height"]) != (b["width"], b["height"]):
        return {"error": "size mismatch", "changed_fraction": 1.0, "mean_abs_diff": 255.0,
                "distinct": True}
    w, h = a["width"], a["height"]
    da, db = a["data"], b["data"]
    step = 4
    changed = 0
    total = 0
    abs_sum = 0
    for y in range(0, h, step):
        row = y * w * 3
        for x in range(0, w, step):
            o = row + x * 3
            dr = abs(da[o] - db[o])
            dg = abs(da[o + 1] - db[o + 1])
            dbl = abs(da[o + 2] - db[o + 2])
            if dr > 12 or dg > 12 or dbl > 12:
                changed += 1
            abs_sum += dr + dg + dbl
            total += 1
    cf = changed / max(1, total)
    mad = abs_sum / max(1, total * 3)
    return {"changed_fraction": round(cf, 5), "mean_abs_diff": round(mad, 3),
            "distinct": bool(cf > 0.002 or mad > 0.4)}


def ppm_to_png(ppm_path, png_path):
    """Convert a P6 PPM to PNG (self-contained; handles binary pixel data
    that starts with whitespace bytes like 0x0a/0x0d)."""
    import zlib
    p = parse_ppm(ppm_path)
    w, h, data = p["width"], p["height"], p["data"]
    stride = w * 3
    out = bytearray()
    for y in range(h):
        row = data[y * stride:(y + 1) * stride]
        out.append(0)          # PNG filter type 0 (None): raw bytes
        out.extend(row)

    def chunk(typ, payload):
        c = struct.pack(">I", len(payload)) + typ + payload
        return c + struct.pack(">I", zlib.crc32(typ + payload) & 0xFFFFFFFF)

    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(out), 1))
    png += chunk(b"IEND", b"")
    with open(png_path, "wb") as f:
        f.write(png)


def ocr_words(image_path, psm=None):
    """Run tesseract TSV; return list of word boxes with confidence >= 30."""
    if not shutil.which("tesseract"):
        return []
    cmd = ["tesseract", image_path, "stdout"]
    if psm is not None:
        cmd.extend(["--psm", str(psm)])
    cmd.append("tsv")
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=45)
    except Exception:
        return []
    words = []
    for line in p.stdout.splitlines()[1:]:
        cols = line.split("\t")
        if len(cols) < 12:
            continue
        try:
            conf = float(cols[10])
            left, top, w, h = int(cols[6]), int(cols[7]), int(cols[8]), int(cols[9])
        except ValueError:
            continue
        text = cols[11].strip()
        if not text or conf < 30:
            continue
        words.append({"text": text, "conf": round(conf, 1), "left": left, "top": top,
                      "width": w, "height": h, "line": cols[4]})
    return words


def ocr_text(image_path, limit=600):
    words = ocr_words(image_path)
    txt = " ".join(w["text"] for w in words)
    return txt[:limit]


def _pick_ocr_word(words, patterns, prefer_left=False):
    best = None
    for w in words:
        for pat in patterns:
            if re.search(pat, w["text"], re.I):
                if prefer_left:
                    # Prefer leftmost entry (Steam Library sidebar over right-pane cards).
                    key = (-w["left"], w["conf"])
                else:
                    area = w["width"] * w["height"]
                    key = (area * (w["conf"] / 100.0), w["conf"])
                if best is None or key > best[0]:
                    best = (key, w)
    if not best:
        return None
    w = best[1]
    return {"word": w["text"], "x": w["left"] + w["width"] // 2,
            "y": w["top"] + w["height"] // 2, "box": [w["left"], w["top"], w["width"], w["height"]],
            "conf": w["conf"]}


def ocr_find_word(image_path, patterns):
    """Find the best OCR word matching any regex in patterns; returns center."""
    hit = _pick_ocr_word(ocr_words(image_path), patterns)
    if hit is None:
        # Sparse-text mode catches dark-mode UI labels (e.g. Steam sidebar game
        # titles) where default PSM 3 drops confidence below threshold.
        hit = _pick_ocr_word(ocr_words(image_path, psm=11), patterns)
    return hit


def record_screenshot(evidence, phase, filename, png_rel, stats, ppm_bytes_or_path,
                      diff=None, ocr=None, extra=None):
    """Write PNG into evidence and append a screenshots.md entry."""
    png_path = os.path.join(evidence, png_rel)
    sha = sha256_file(png_path)
    entry = [
        "",
        "## %s" % filename,
        "- file: %s" % png_rel,
        "- phase: %s" % phase,
        "- captured_at: %s" % utc_now(),
        "- size: %dx%d" % (stats["width"], stats["height"]),
        "- sha256: %s" % sha,
        "- mean_luma: %s" % stats["mean_luma"],
        "- nonblack_fraction: %s" % stats["nonblack_fraction"],
        "- not_black: %s" % ("true" if not stats["is_black"] else "false"),
    ]
    if diff is not None:
        entry.append("- frame_diff: changed_fraction=%s mean_abs_diff=%s distinct=%s" % (
            diff.get("changed_fraction"), diff.get("mean_abs_diff"), diff.get("distinct")))
    if ocr is not None:
        entry.append("- ocr_text: %s" % (ocr.replace("\n", " ")[:500] if ocr else ""))
    if extra:
        for k, v in extra.items():
            entry.append("- %s: %s" % (k, str(v).replace("\n", " ")[:500]))
    entry.append("- visual_description: AUTO-RECORDED non-black frame metrics above; "
                 "agent visual confirmation required before final sign-off.")
    md = os.path.join(evidence, "screenshots.md")
    if not os.path.exists(md):
        with open(md, "w", encoding="utf-8") as f:
            f.write("# Screenshots\n")
    append_text(md, "\n".join(entry))
    return {"file": png_rel, "sha256": sha, "stats": stats, "diff": diff,
            "not_black": not stats["is_black"]}


def replay_event(evidence, phase, action, **kw):
    if not evidence:
        return
    rec = {"ts": utc_now(), "epoch": round(time.time(), 3), "phase": phase, "action": action}
    rec.update(kw)
    with open(os.path.join(evidence, "replay.jsonl"), "a", encoding="utf-8") as f:
        f.write(json.dumps(rec, sort_keys=True) + "\n")


# --------------------------------------------------------------------------
# verdict / evidence docs
# --------------------------------------------------------------------------
def ensure_verdict(evidence, app, platform):
    os.makedirs(evidence, exist_ok=True)
    for fn in ("commands.log", "replay.jsonl"):
        p = os.path.join(evidence, fn)
        if not os.path.exists(p):
            open(p, "a").close()
    path = os.path.join(evidence, "verdict.json")
    v = read_json(path)
    if not isinstance(v, dict):
        v = {
            "schema": SCHEMA_VERDICT,
            "appid": int(app["appid"]),
            "title": app.get("name", ""),
            "track": app.get("track", ""),
            "git_rev": git_rev(),
            "vm": platform.vm,
            "clone_dir": platform.cfg.get("clone_dir"),
            "created_at": utc_now(),
            "updated_at": utc_now(),
            "verdict": "INCOMPLETE",
            "phases": {p: {"status": "NOT_RUN"} for p in PHASES},
            "blockers": [],
            "audio": None,
        }
    v.setdefault("schema", SCHEMA_VERDICT)
    v["appid"] = int(app["appid"])
    v["title"] = app.get("name", v.get("title", ""))
    v["track"] = app.get("track", v.get("track", ""))
    v["vm"] = platform.vm
    if platform.cfg.get("clone_dir"):
        v["clone_dir"] = platform.cfg["clone_dir"]
    v.setdefault("phases", {p: {"status": "NOT_RUN"} for p in PHASES})
    for p in PHASES:
        v["phases"].setdefault(p, {"status": "NOT_RUN"})
    v.setdefault("blockers", [])
    v["updated_at"] = utc_now()
    finalize_verdict(v)
    write_json(path, v)
    return v


def finalize_verdict(v):
    statuses = [v.get("phases", {}).get(p, {}).get("status") for p in PHASES]
    blockers = v.get("blockers") or []
    external = [b for b in blockers if b.get("type") == "external"
                and b.get("reason") and b.get("evidence") and b.get("retest_trigger")]
    if all(s == "PASS" for s in statuses):
        v["verdict"] = "PASS"
    elif external:
        v["verdict"] = "BLOCKED (external)"
    elif any(s in ("PASS", "FAIL") for s in statuses):
        v["verdict"] = "PARTIAL"
    else:
        v["verdict"] = "INCOMPLETE"
    return v["verdict"]


def save_verdict(evidence, v):
    v["updated_at"] = utc_now()
    finalize_verdict(v)
    write_json(os.path.join(evidence, "verdict.json"), v)


def phase_fail(evidence, v, name, detail, checks=None, extra=None):
    rec = {
        "status": "FAIL",
        "detail": detail,
        "checks": checks or {},
        "finished_at": utc_now(),
    }
    if extra:
        rec.update(extra)
    v["phases"][name] = rec
    save_verdict(evidence, v)
    log_command(evidence, "phase %s FAIL: %s" % (name, detail))
    print(json.dumps({"phase": name, "status": "FAIL", "detail": detail,
                      "verdict": v["verdict"]}, indent=2))
    return 1


def phase_pass(evidence, v, name, detail, checks=None, extra=None, t0=None):
    rec = {
        "status": "PASS",
        "detail": detail,
        "checks": checks or {},
        "finished_at": utc_now(),
    }
    if t0 is not None:
        rec["duration_s"] = round(time.time() - t0, 2)
    if extra:
        rec.update(extra)
    v["phases"][name] = rec
    save_verdict(evidence, v)
    log_command(evidence, "phase %s PASS: %s" % (name, detail))
    print(json.dumps({"phase": name, "status": "PASS", "detail": detail,
                      "verdict": v["verdict"]}, indent=2))
    return 0


def update_perf(evidence, appid, updates):
    path = os.path.join(evidence, "perf.json")
    doc = read_json(path) or {"schema": SCHEMA_PERF, "appid": int(appid)}
    doc["schema"] = SCHEMA_PERF
    doc["appid"] = int(appid)
    doc["updated_at"] = utc_now()

    def merge(dst, src):
        for k, val in src.items():
            if isinstance(val, dict) and isinstance(dst.get(k), dict):
                merge(dst[k], val)
            else:
                dst[k] = val

    merge(doc, updates)
    write_json(path, doc)
    return doc


# --------------------------------------------------------------------------
# process matching / launch
# --------------------------------------------------------------------------
SKIP_CMD_PATTERNS = [
    "steamwebhelper", "steamrt64/steam", "/steam.sh", "pressure-vessel",
    "srt-logger", "srt-launcher", "hobbyos-diag", "hgos-", "hobbyos-run-as-hobby",
    "hobbyos-launch", "/usr/bin/steam ", "steam -applaunch", "icewm", "xeyes",
    "xhobby", "hbrdp", "sysmon", "pulseaudio", "cupsd", "cron", "dbus-daemon",
    "gnome-keyring", "XSESSION", "ICEVM", "/bin/bash -lc", "cat /tmp/hgos",
    "crashhandler", "crashpad", "winedbg", "srt-bwrap",
]


def game_patterns(app):
    pats = set()
    for ex in app.get("exes", []):
        rel = (ex.get("path") or "").lower()
        base = os.path.basename(rel)
        if base in ("java", "javaw", "python", "python3", "sh", "bash", "wine", "wine64", "proton"):
            continue
        if base:
            pats.add(base)
        if rel:
            pats.add(rel)
    inst = (app.get("installdir") or "").lower()
    if len(inst) >= 3:
        pats.add(inst)
    name = (app.get("name") or "").lower()
    if len(name) >= 4:
        pats.add(name)
    # common Java launcher: <installdir>.jar / Server.jar
    if app.get("appid") == 1169040:
        pats.add("necesse.jar")
    return pats


def find_game_procs(platform, app):
    try:
        procs = platform.procs()
    except Exception:
        return []
    pats = game_patterns(app)
    res = []
    for p in procs:
        c = p["cmd"].lower()
        if any(s.lower() in c for s in SKIP_CMD_PATTERNS):
            continue
        if any(pat in c for pat in pats):
            res.append(p)
    return res


def game_process_metrics(platform, procs):
    rss_kb = None
    threads = None
    details = []
    for p in procs[:3]:
        m = platform.proc_metrics(p["pid"])
        details.append({"pid": p["pid"], "cmd": p["cmd"][:200], "metrics": m})
        kb = None
        if m.get("VmRSS"):
            try:
                kb = int(m["VmRSS"].split()[0])
            except Exception:
                kb = None
        if kb is None and m.get("rss_kb"):
            try:
                kb = int(m["rss_kb"])
            except Exception:
                kb = None
        if kb is not None:
            rss_kb = (rss_kb or 0) + kb
        if m.get("Threads"):
            try:
                th = int(m["Threads"])
                threads = (threads or 0) + th
            except Exception:
                pass
    return {"rss_kb": rss_kb, "threads": threads, "process_details": details}


def ensure_steam(platform, evidence, timeout=150):
    """Make sure the Steam client is running in the guest before a Steam launch."""
    try:
        procs = platform.procs()
    except Exception as e:
        return {"ok": False, "error": "cannot list guest processes: %s" % e}
    if any("steamrt64/steam" in p["cmd"] or "/steam.sh" in p["cmd"] for p in procs):
        return {"ok": True, "already_running": True}
    # A freshly restarted guest answers ping before the X/DBus user session
    # exists; starting Steam earlier makes steam-runtime-launcher-service fail
    # ("Can't find session bus" -> srt-client-container code 69).  Wait for
    # the session bus socket + env file (up to 120 s) before launching.
    ready = False
    deadline = time.time() + 120
    while time.time() < deadline:
        try:
            r = platform.guest.run(
                "if [ -S /run/user/1000/bus ] && "
                "[ -r /run/user/1000/hobbyos-session.env ]; "
                "then echo READY; else echo WAIT; fi", timeout=15)
            if "READY" in ((r or {}).get("out") or ""):
                ready = True
                break
        except Exception:
            pass
        time.sleep(2)
    if not ready:
        return {"ok": False, "error": "guest user session not ready (no /run/user/1000/bus after 120 s)"}
    log_command(evidence, "start Steam: guest nohup /usr/local/bin/hobbyos-launch-steam -skipinitialbootstrap -noverifyfiles")
    try:
        platform.guest.run(
            "rm -f /home/hobby/.steam/steam.pid /home/hobby/.steam/steam.pipe "
            "/home/hobby/.steam/steam.token /home/hobby/.steampid; "
            "nohup /usr/local/bin/hobbyos-launch-steam -skipinitialbootstrap -noverifyfiles "
            "> /tmp/hgos-steam-start.log 2>&1 < /dev/null & echo started",
            timeout=15)
    except Exception as e:
        return {"ok": False, "error": "cannot start Steam: %s" % e}
    r = platform.wait_steam(timeout=timeout)
    r["already_running"] = False
    log_command(evidence, "wait-steam after hobbyos-launch-steam", note=json.dumps(r))
    return r


def launch_script(app, method, direct_cmd):
    game_dir = "/home/hobby/.local/share/Steam/steamapps/common/%s" % app["installdir"]
    common = (
        "#!/bin/bash\n"
        "export DISPLAY=:0 HOME=/home/hobby\n"
        "if [ -r /run/user/1000/hobbyos-session.env ]; then set -a; . /run/user/1000/hobbyos-session.env; set +a; fi\n"
        "export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin\n"
        "export FONTCONFIG_FILE=/etc/fonts/fonts.conf\n"
        "export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/run/user/1000}\n"
        "export PULSE_SERVER=${PULSE_SERVER:-unix:/run/user/1000/pulse/native}\n"
    )
    if method == "direct":
        cmd = direct_cmd
        if not cmd and app.get("exes"):
            # default direct invocation from inventory's first ELF exe is not
            # assumed; explicit --direct is required for direct launches.
            cmd = ""
        body = (
            common
            + "cd %s 2>/dev/null || cd /home/hobby\n" % shlex.quote(game_dir)
            + "exec bash -lc %s\n" % shlex.quote(cmd)
        )
        return body
    # steam -applaunch <appid>
    body = (
        common
        + "cd /home/hobby\n"
        + "exec /usr/bin/steam -applaunch %d\n" % int(app["appid"])
    )
    return body


def wait_for_game_window(platform, app, evidence, pre_ppm, timeout, tag,
                         shot_name, phase, improve_threshold=True):
    """Poll QMP screenshots until the frame is non-black, differs from the
    pre-launch frame, and the game process exists.  Saves PNG + screenshots.md."""
    scratch = tempfile.mkdtemp(prefix="hgos-shots-")
    t0 = time.time()
    deadline = t0 + timeout
    attempt = 0
    last_ppm = None
    last_stats = None
    last_procs = []
    info = {"timeout_s": timeout, "pre_ppm": pre_ppm, "attempts": 0}
    try:
        while time.time() < deadline:
            attempt += 1
            tmp = os.path.join(scratch, "shot_%03d.ppm" % attempt)
            try:
                platform.shot(tmp)
            except Exception as e:
                time.sleep(2.0)
                info["last_shot_error"] = str(e)
                continue
            st = image_stats(tmp)
            last_ppm, last_stats = tmp, st
            elapsed = round(time.time() - t0, 2)
            procs = find_game_procs(platform, app)
            last_procs = procs
            if not st["is_black"] and procs:
                diff = frame_diff(pre_ppm, tmp) if pre_ppm else {
                    "changed_fraction": 1.0, "mean_abs_diff": 255.0, "distinct": True}
                window_changed = diff.get("distinct") and (
                    diff.get("changed_fraction", 0) > 0.01 or diff.get("mean_abs_diff", 0) > 1.0)
                if (not improve_threshold) or window_changed:
                    png_rel = shot_name
                    png_path = os.path.join(evidence, png_rel)
                    ppm_to_png(tmp, png_path)
                    ocr = ocr_text(png_path)
                    rec = record_screenshot(evidence, phase, os.path.basename(png_rel), png_rel,
                                            st, tmp, diff=diff, ocr=ocr,
                                            extra={"since_launch_s": elapsed})
                    info.update({"ok": True, "elapsed_s": elapsed, "attempts": attempt,
                                 "stats": st, "diff_vs_pre": diff, "screenshot": rec,
                                 "ocr_text": ocr, "pids": [p["pid"] for p in procs],
                                 "procs": [p["cmd"][:200] for p in procs]})
                    return info
            time.sleep(2.5)
        # timeout: save the last captured frame for inspection
        if last_ppm and os.path.isfile(last_ppm):
            png_rel = shot_name
            ppm_to_png(last_ppm, os.path.join(evidence, png_rel))
            st = last_stats or image_stats(last_ppm)
            diff = frame_diff(pre_ppm, last_ppm) if pre_ppm else None
            ocr = ocr_text(os.path.join(evidence, png_rel))
            record_screenshot(evidence, phase, os.path.basename(png_rel), png_rel, st,
                              last_ppm, diff=diff, ocr=ocr,
                              extra={"since_launch_s": round(time.time() - t0, 2),
                                     "note": "launch timeout; last captured frame"})
        info.update({"ok": False, "elapsed_s": round(time.time() - t0, 2), "attempts": attempt,
                     "last_stats": last_stats, "last_pids": [p["pid"] for p in last_procs],
                     "last_procs": [p["cmd"][:200] for p in last_procs]})
        return info
    finally:
        shutil.rmtree(scratch, ignore_errors=True)


# --------------------------------------------------------------------------
# phase: install
# --------------------------------------------------------------------------
GUEST_ASSERT_PY = r'''#!/usr/bin/env python3
import hashlib, json, os, sys
P = json.loads(sys.argv[1])
appid = int(P["appid"])
installdir = P["installdir"]
steamapps = "/home/hobby/.local/share/Steam/steamapps"
acf = os.path.join(steamapps, "appmanifest_%d.acf" % appid)
target = os.path.join(steamapps, "common", installdir)
out = {"errors": []}

def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            b = f.read(1024 * 1024)
            if not b:
                break
            h.update(b)
    return h.hexdigest()

def parse_acf(path):
    txt = open(path, errors="replace").read()
    import re
    def g(k):
        m = re.search(r'"%s"\s+"([^"]*)"' % re.escape(k), txt, re.I)
        return m.group(1) if m else ""
    return {"appid": g("appid"), "name": g("name"), "installdir": g("installdir"),
            "StateFlags": g("StateFlags"), "buildid": g("buildid"),
            "SizeOnDisk": g("SizeOnDisk")}

if os.path.isfile(acf):
    out["acf_exists"] = True
    try:
        out["acf_fields"] = parse_acf(acf)
        out["acf_sha256"] = sha256_file(acf)
    except Exception as e:
        out["errors"].append("acf parse: %s" % e)
else:
    out["acf_exists"] = False

lf = os.path.join(steamapps, "libraryfolders.vdf")
out["libraryfolders_exists"] = os.path.isfile(lf)
if os.path.isfile(lf):
    txt = open(lf, errors="replace").read()
    out["libraryfolders_sha256"] = hashlib.sha256(txt.encode("utf-8", "replace")).hexdigest()
    out["libraryfolders_has_appid"] = ('"%d"' % appid) in txt
    out["libraryfolders_has_steam_path"] = "/home/hobby/.local/share/Steam" in txt

out["target_exists"] = os.path.isdir(target)
if os.path.isdir(target):
    import stat
    st = os.stat(target)
    out["owner_target"] = "%d:%d" % (st.st_uid, st.st_gid)
else:
    out["owner_target"] = None
if os.path.isfile(acf):
    st = os.stat(acf)
    out["owner_acf"] = "%d:%d" % (st.st_uid, st.st_gid)
else:
    out["owner_acf"] = None

def tree_digest(path):
    entries = []
    files = 0
    total = 0
    def walk(d, prefix):
        nonlocal files, total
        for e in sorted(os.scandir(d), key=lambda x: x.name):
            rel = prefix + "/" + e.name if prefix else e.name
            if e.is_symlink():
                entries.append("L\t%s\t%s" % (rel, os.readlink(e.path)))
            elif e.is_dir(follow_symlinks=False):
                walk(e.path, rel)
            elif e.is_file(follow_symlinks=False):
                sz = e.stat(follow_symlinks=False).st_size
                entries.append("F\t%s\t%d" % (rel, sz))
                files += 1
                total += sz
    if os.path.isdir(path):
        walk(path, "")
    entries.sort()
    h = hashlib.sha256()
    for line in entries:
        h.update((line + "\n").encode("utf-8", "surrogateescape"))
    return {"files": files, "entries": len(entries), "bytes": total, "digest": h.hexdigest()}

out["content"] = tree_digest(target) if os.path.isdir(target) else None
exes = []
for ex in P.get("exes", []):
    p = os.path.join(target, ex["path"])
    rec = {"path": ex["path"], "exists": os.path.isfile(p)}
    if rec["exists"]:
        try:
            rec["sha256"] = sha256_file(p)
            rec["size"] = os.path.getsize(p)
            rec["executable"] = os.access(p, os.X_OK)
        except Exception as e:
            rec["error"] = str(e)
    rec["match"] = rec.get("sha256") == ex.get("sha256")
    exes.append(rec)
out["exes"] = exes
print(json.dumps(out))
'''


def phase_install(args, platform, app, evidence, v):
    import install_game  # lazy import (same directory)
    name = "install"
    t0 = time.time()
    try:
        res = install_game.install_app(
            appid=int(app["appid"]),
            nas=args.nas,
            inventory_path=args.inventory,
            evidence_dir=evidence,
            vm=platform.vm,
            c2_host=platform.c2_host,
            guest_url=platform.guest.base_url,
            replace=getattr(args, "replace", False),
            force=getattr(args, "force", False),
            timeout=getattr(args, "timeout", 7200),
            port=getattr(args, "port", 0),
            ws_ip=getattr(args, "ws_ip", ""),
        )
    except SystemExit as e:
        return phase_fail(evidence, v, name, "install_game error: %s" % e)
    except Exception as e:
        return phase_fail(evidence, v, name, "install_game exception: %s" % e)
    if not res.get("ok"):
        return phase_fail(evidence, v, name,
                          "install_game failed: %s" % "; ".join(res.get("errors", []))[:800],
                          checks={"install_result": {k: res.get(k) for k in
                                                      ("ok", "errors", "stages", "already_installed")}})
    manifest = res.get("manifest") or {}
    # Independent guest-side assertions
    exes = [{"path": e["path"], "sha256": e.get("sha256")} for e in app.get("exes", [])
            if e.get("exists") and e.get("sha256")]
    payload = json.dumps({"appid": int(app["appid"]), "installdir": app["installdir"],
                          "exes": exes})
    try:
        platform.guest.put_text(GUEST_ASSERT_PY, "/tmp/hgos-install-assert.py", 0o755)
        out = platform.guest.run("python3 /tmp/hgos-install-assert.py %s" % shlex.quote(payload),
                                 timeout=120)
        ga = None
        for line in reversed(out["out"].strip().splitlines()):
            if line.startswith("{"):
                try:
                    ga = json.loads(line)
                    break
                except ValueError:
                    pass
        if ga is None:
            raise GuestError("assert script returned no JSON: %s" % out["out"][-300:])
    except Exception as e:
        return phase_fail(evidence, v, name, "guest assertion failed: %s" % e)
    log_command(evidence, "guest install assertions (acf/libraryfolders/content/exe sha256/owner)",
                note="errors=%d" % len(ga.get("errors", [])))

    inv_size = int(app.get("size_bytes", 0))
    inv_buildid = str(app.get("buildid", ""))
    checks = {
        "manifest_source_sha256_match": manifest.get("manifest_source_sha256") == app.get("manifest_sha256"),
        "manifest_matches_inventory": bool(manifest.get("manifest_matches_inventory")),
        "acf_exists": bool(ga.get("acf_exists")),
        "acf_appid_match": (ga.get("acf_fields") or {}).get("appid") == str(app["appid"]),
        "acf_installdir_match": (ga.get("acf_fields") or {}).get("installdir") == app["installdir"],
        "acf_stateflags_installed": (ga.get("acf_fields") or {}).get("StateFlags") == "4",
        "acf_buildid_match": (ga.get("acf_fields") or {}).get("buildid") == inv_buildid,
        "acf_sizeondisk_match": str((ga.get("acf_fields") or {}).get("SizeOnDisk")) == str(inv_size),
        "libraryfolders_has_appid": bool(ga.get("libraryfolders_has_appid")),
        "libraryfolders_has_steam_path": bool(ga.get("libraryfolders_has_steam_path")),
        "target_exists": bool(ga.get("target_exists")),
        "owner_target_hobby": ga.get("owner_target") == "1000:1000",
        "owner_acf_hobby": ga.get("owner_acf") == "1000:1000",
        "content_matches_source": bool(ga.get("content")) and
            ga["content"].get("digest") == (manifest.get("content") or {}).get("source_digest") and
            ga["content"].get("files") == (manifest.get("content") or {}).get("source_files") and
            ga["content"].get("bytes") == (manifest.get("content") or {}).get("source_bytes"),
        "launch_exes_sha256_match": bool(ga.get("exes")) and all(e.get("match") for e in ga.get("exes", [])),
        "guest_errors_empty": not ga.get("errors"),
    }
    # Update evidence manifest.json with assertions + evidence file hashes
    if manifest:
        manifest.setdefault("checks", {}).update({"phase_install": checks})
        ev_files = {}
        for fn in sorted(os.listdir(evidence)):
            p = os.path.join(evidence, fn)
            if os.path.isfile(p) and fn != "manifest.json":
                ev_files[fn] = sha256_file(p)
        manifest["evidence_files"] = ev_files
        manifest["verified_at"] = utc_now()
        write_json(os.path.join(evidence, "manifest.json"), manifest)
    failed = [k for k, ok in checks.items() if not ok]
    detail = "installed and verified (%d checks)" % len(checks) if not failed else \
        "assertions failed: %s" % ", ".join(failed)
    extra = {"guest_assertions": ga}
    if failed:
        return phase_fail(evidence, v, name, detail, checks=checks, extra=extra)
    return phase_pass(evidence, v, name, detail, checks=checks, extra=extra, t0=t0)


# --------------------------------------------------------------------------
# phase: launch
# --------------------------------------------------------------------------
def _take_ppm(platform, scratch, name="pre"):
    p = os.path.join(scratch, "%s.ppm" % name)
    platform.shot(p)
    return p


def _prereq_check(v, required):
    missing = [p for p in required if v.get("phases", {}).get(p, {}).get("status") != "PASS"]
    return missing


def find_steam_play_button(ppm_path):
    """Locate Steam's bright green ``▶ PLAY`` button directly in a PPM frame.

    Default tesseract OCR on full-resolution Steam Library screenshots misses
    white text over the bright green gradient button while matching the tiny
    9 px grey ``READY TO PLAY`` badge in the top-right header. Detect the
    compact green Play button rectangle directly (width 100..320, height
    28..90, aspect >= 1.8, y >= 200, with bright white lettering inside) so
    ``--method steam-ui`` clicks the true Play button reliably.
    """
    try:
        ppm = parse_ppm(ppm_path)
    except Exception:
        return None
    w, h, data = ppm["width"], ppm["height"], ppm["data"]
    if w < 100 or h < 230:
        return None

    row_spans = []
    for y in range(200, h, 2):
        row_off = y * w * 3
        cur_x0 = cur_x1 = -1
        cur_green = 0
        for x in range(0, w, 2):
            i = row_off + x * 3
            r, g, b = data[i], data[i + 1], data[i + 2]
            if g >= 140 and (g - r) >= 45 and (g - b) >= 45:
                if cur_x0 < 0:
                    cur_x0 = x
                    cur_green = 1
                elif x - cur_x1 <= 40:
                    cur_green += 1
                else:
                    span_w = cur_x1 - cur_x0 + 2
                    if 100 <= span_w <= 320 and cur_green * 2 >= span_w * 0.55:
                        row_spans.append((y, cur_x0, cur_x1))
                    cur_x0 = x
                    cur_green = 1
                cur_x1 = x
        if cur_x0 >= 0:
            span_w = cur_x1 - cur_x0 + 2
            if 100 <= span_w <= 320 and cur_green * 2 >= span_w * 0.55:
                row_spans.append((y, cur_x0, cur_x1))

    groups = []
    for item in row_spans:
        y, x0, x1 = item
        placed = False
        for grp in reversed(groups):
            last_y, last_x0, last_x1 = grp[-1]
            if y - last_y > 4:
                continue
            if y > last_y and abs(x0 - last_x0) <= 20 and abs(x1 - last_x1) <= 20:
                grp.append(item)
                placed = True
                break
        if not placed:
            groups.append([item])

    best = None
    for grp in groups:
        y0, y1 = grp[0][0], min(h, grp[-1][0] + 2)
        x0 = min(r[1] for r in grp)
        x1 = min(w, max(r[2] for r in grp) + 2)
        gw, gh = x1 - x0, y1 - y0
        if not (100 <= gw <= 320 and 28 <= gh <= 90 and gw >= gh * 1.8):
            continue
        if len(grp) * 2 < gh * 0.80:
            continue
        tot = green = bright = 0
        for yy in range(y0, y1, 2):
            row_off = yy * w * 3
            for xx in range(x0, x1, 2):
                i = row_off + xx * 3
                r, g, b = data[i], data[i + 1], data[i + 2]
                tot += 1
                if g >= 140 and (g - r) >= 45 and (g - b) >= 45:
                    green += 1
                if r >= 180 and g >= 180 and b >= 180:
                    bright += 1
        if tot == 0 or (green / tot) < 0.65 or (bright / tot) < 0.004:
            continue
        area = gw * gh
        if best is None or area > best[0]:
            best = (area, {
                "word": "PLAY",
                "x": (x0 + x1) // 2,
                "y": (y0 + y1) // 2,
                "box": [x0, y0, gw, gh],
                "conf": 100.0,
                "method": "green-button",
            })
    return best[1] if best else None


def _is_false_play_ocr_phrase(words, box):
    """Reject non-button Steam UI phrases such as 'Play Next', 'Ready to play',
    and 'PLAY TIME' when matched via OCR."""
    hx, hy, hw, hh = box
    hy_mid = hy + hh / 2.0
    for w in words:
        wy_mid = w["top"] + w["height"] / 2.0
        if abs(wy_mid - hy_mid) > max(hh, w["height"], 16):
            continue
        tok = re.sub(r"[^a-z]", "", w["text"].lower())
        if not tok:
            continue
        gap_after = w["left"] - (hx + hw)
        if 0 <= gap_after <= 45 and tok in ("next", "time", "now"):
            return True
        gap_before = hx - (w["left"] + w["width"])
        if 0 <= gap_before <= 45 and tok in ("to", "ready", "free"):
            return True
    return False


def _find_steam_play_ocr(png_path):
    """Filtered OCR fallback for Steam's Play button (rejects badges/phrases)."""
    hit = ocr_find_word(png_path, [r"^play$", r"^resume$", r"^continue$"])
    if hit is None:
        return None
    box = hit.get("box")
    if box:
        # Ignore tiny header/sidebar labels such as 9 px "READY TO PLAY" or
        # 10 px "PLAY TIME" / 13 px shelf dropdown entries.
        if box[3] < 14 or box[1] < 200:
            return None
        if hit.get("word", "").lower() == "play":
            words = ocr_words(png_path)
            if not any(w["left"] == box[0] and w["top"] == box[1] for w in words):
                words = ocr_words(png_path, psm=11)
            if _is_false_play_ocr_phrase(words, box):
                return None
    return hit


def _find_steam_play_hit(ppm_path, png_path):
    """Find Steam's Play button via green-button geometry first, then filtered OCR."""
    hit = find_steam_play_button(ppm_path)
    if hit is not None:
        return hit
    return _find_steam_play_ocr(png_path)


def _find_steam_title_hit(png_path, title_words):
    """Locate the game title in Steam's UI, preferring the left Library sidebar."""
    pats = ["^%s$" % re.escape(w) for w in title_words]
    hit = ocr_find_word(png_path, pats)
    if hit is not None and hit.get("box") and hit["box"][0] > 900:
        # If OCR picked a larger right-pane card (What's New / achievement),
        # prefer a sidebar match further left so clicking opens the game page.
        sidebar = [w for w in ocr_words(png_path, psm=11)
                   if w["left"] + 150 < hit["box"][0] and 150 <= w["top"] <= 950]
        left_hit = _pick_ocr_word(sidebar, pats, prefer_left=True)
        if left_hit is not None:
            return left_hit
    return hit


def click_steam_ui_play(platform, app, evidence, scratch, phase,
                        wait_s=0.0, poll_s=3.0, pre_ppm_out=None):
    """Capture the Steam UI and click the Play button (preferring direct green
    button detection with filtered OCR fallback, selecting the game title or
    Library tab first if needed). When ``wait_s > 0``, polls until Steam
    finishes painting after a cold start. If ``pre_ppm_out`` is given, copies
    the Steam UI frame captured right before clicking Play so
    ``wait_for_game_window`` diffs against the painted Steam UI rather than an
    earlier pre-Steam desktop."""
    png_tmp = os.path.join(scratch, "ui.ppm")
    ui_png = os.path.join(scratch, "ui.png")
    title_words = [w for w in re.findall(r"[A-Za-z0-9]{4,}", app.get("name", ""))
                   if w.lower() not in ("steam", "library", "store", "community")]
    deadline = time.time() + max(0.0, float(wait_s))
    clicked_library = False
    while True:
        try:
            platform.shot(png_tmp)
            ppm_to_png(png_tmp, ui_png)
        except Exception:
            if time.time() >= deadline:
                return None
            time.sleep(poll_s)
            continue
        # Check direct green Play button first (immune to Library Home labels
        # such as "Play Next"), then select the game title before falling back
        # to OCR Play matching.
        hit = find_steam_play_button(png_tmp)
        if hit is None and title_words:
            hit_t = _find_steam_title_hit(ui_png, title_words)
            if hit_t:
                replay_event(evidence, phase, "click", x=hit_t["x"], y=hit_t["y"],
                             why="select game title in Steam UI", ocr_word=hit_t["word"])
                platform.click(hit_t["x"], hit_t["y"])
                time.sleep(2.0)
                try:
                    platform.shot(png_tmp)
                    ppm_to_png(png_tmp, ui_png)
                except Exception:
                    if time.time() >= deadline:
                        return None
                    time.sleep(poll_s)
                    continue
                hit = _find_steam_play_hit(png_tmp, ui_png)
        if hit is None:
            hit = _find_steam_play_ocr(ui_png)
        if hit is not None:
            if pre_ppm_out and os.path.abspath(png_tmp) != os.path.abspath(pre_ppm_out):
                shutil.copyfile(png_tmp, pre_ppm_out)
            how = hit.get("method", "ocr")
            replay_event(evidence, phase, "click", x=hit["x"], y=hit["y"],
                         why="click Steam Play button (%s)" % how, ocr_word=hit["word"])
            platform.click(hit["x"], hit["y"])
            log_command(evidence, "steam-ui %s click Play (%d,%d) word=%r" % (
                how, hit["x"], hit["y"], hit["word"]))
            return hit
        if not clicked_library:
            hit_lib = ocr_find_word(ui_png, [r"^library$"])
            if hit_lib:
                clicked_library = True
                replay_event(evidence, phase, "click", x=hit_lib["x"], y=hit_lib["y"],
                             why="open Library tab in Steam UI", ocr_word=hit_lib["word"])
                platform.click(hit_lib["x"], hit_lib["y"])
                time.sleep(2.0)
                continue
        if time.time() >= deadline:
            return None
        time.sleep(poll_s)


def phase_launch(args, platform, app, evidence, v):
    name = "launch"
    t0 = time.time()
    if not getattr(args, "skip_install_check", False):
        missing = _prereq_check(v, ("install",))
        if missing:
            return phase_fail(evidence, v, name,
                              "prerequisite phases not PASS: %s (run install phase first)" % ", ".join(missing))
    scratch = tempfile.mkdtemp(prefix="hgos-launch-")
    serial_cap = None
    try:
        pre_ppm = _take_ppm(platform, scratch, "prelaunch")
        pre_stats = image_stats(pre_ppm)
        log_command(evidence, "qmp screendump prelaunch", note="mean_luma=%s nonblack=%s" % (
            pre_stats["mean_luma"], pre_stats["nonblack_fraction"]))

        method = getattr(args, "method", "") or ("direct" if getattr(args, "direct", "") else "steam")
        direct_cmd = getattr(args, "direct", "") or ""
        if method == "direct" and not direct_cmd:
            return phase_fail(evidence, v, name, "--method direct requires --direct <cmd>")
        launch_ok = True
        ui_click = None
        steam_prep = None
        if method in ("steam", "steam-ui"):
            steam_prep = ensure_steam(platform, evidence, timeout=150)
            if not steam_prep.get("ok"):
                return phase_fail(evidence, v, name,
                                  "Steam client is not running and could not be started: %s" % steam_prep,
                                  checks={"steam_prep": steam_prep})
            if method == "steam-ui":
                time.sleep(2.5)  # let the Steam window paint before OCR
        if method == "steam-ui":
            ui_wait = 15.0 if (steam_prep or {}).get("already_running") else 180.0
            ui_click = click_steam_ui_play(platform, app, evidence, scratch, name,
                                           wait_s=ui_wait, pre_ppm_out=pre_ppm)
            if ui_click is None:
                return phase_fail(evidence, v, name,
                                  "steam-ui: could not locate a Play button by OCR (see %s/screenshots.md)" % evidence,
                                  checks={"method": "steam-ui", "prelaunch_stats": pre_stats,
                                          "steam_prep": steam_prep})

        serial_cap = platform.serial_start("launch-%s" % app["appid"], evidence=evidence)
        if not serial_cap.get("connected"):
            return phase_fail(evidence, v, name,
                              "serial capture unavailable: %s" % serial_cap.get("error", "not connected"),
                              checks={"serial_capture": {k: serial_cap.get(k) for k in ("connected", "error")}})

        launch_tag = "launch-%s" % app["appid"]
        launch_log_guest = None
        if method in ("steam", "direct"):
            script = launch_script(app, method, direct_cmd)
            platform.guest.start_job(launch_tag, script, interpreter="bash")
            launch_log_guest = platform.guest.job_paths(launch_tag)["log"]
            cmd_desc = ("steam -applaunch %d" % int(app["appid"])) if method == "steam" else \
                ("direct: %s" % direct_cmd[:200])
            log_command(evidence, "guest launch via %s" % cmd_desc,
                        env={"DISPLAY": ":0", "HOME": "/home/hobby"})
            replay_event(evidence, name, "launch", method=method,
                         appid=int(app["appid"]), direct_cmd=direct_cmd or None)

        # wait for window
        timeout = getattr(args, "launch_timeout", 180) or 180
        win = wait_for_game_window(platform, app, evidence, pre_ppm, timeout,
                                   launch_tag, "00_launch.png", name)
        # serial stop + scan
        serial = platform.serial_stop(serial_cap, evidence=evidence, phase=name)
        serial_cap = None
        scan = platform.scan_serial(os.path.join(evidence, "serial.log"),
                                          since=serial.get("offset", 0))
        # guest launch log
        if launch_log_guest:
            try:
                gtail = platform.guest.read_guest_file(launch_log_guest, 20000)
                if gtail.strip():
                    append_text(os.path.join(evidence, "launch-guest.log"),
                                "--- %s %s ---\n%s\n" % (utc_now(), launch_log_guest, gtail))
            except Exception:
                pass
        audio = platform.audio_probe(evidence, app["appid"])
        v["audio"] = {"disposition": audio.get("disposition"), "measured_at": audio.get("measured_at")}
        metrics = {}
        if win.get("ok"):
            # give process 1.2s then re-check liveness
            time.sleep(1.2)
            procs = find_game_procs(platform, app)
            metrics = game_process_metrics(platform, procs)
        else:
            procs = []
        checks = {
            "method": method,
            "direct_cmd": direct_cmd or None,
            "steam_prep": steam_prep,
            "steam_ui_click": ui_click,
            "prelaunch_stats": pre_stats,
            "first_frame_found": bool(win.get("ok")),
            "launch_elapsed_s": win.get("elapsed_s"),
            "first_frame_stats": win.get("stats"),
            "frame_diff_vs_pre": win.get("diff_vs_pre"),
            "window_changed": bool(win.get("diff_vs_pre", {}).get("distinct")) if win.get("ok") else False,
            "screenshot_nonblack": bool(win.get("stats") and not win["stats"]["is_black"]),
            "screenshot": win.get("screenshot"),
            "ocr_text": win.get("ocr_text", ""),
            "process_alive": bool(procs),
            "pids": [p["pid"] for p in procs],
            "processes": [p["cmd"][:200] for p in procs],
            "rss_kb": metrics.get("rss_kb"),
            "threads": metrics.get("threads"),
            "serial_capture": {"connected": serial.get("connected"), "bytes": serial.get("bytes"),
                               "meta": (serial.get("meta") or "")[-800:]},
            "serial_faults": {"match_count": scan["match_count"], "lines": scan["lines"]},
            "serial_clean": scan["match_count"] == 0,
            "audio_disposition": audio.get("disposition"),
        }
        update_perf(evidence, app["appid"], {
            "launch_to_first_frame_s": win.get("elapsed_s") if win.get("ok") else None,
            "launch_method": method,
            "rss_kb_at_launch": metrics.get("rss_kb"),
            "threads_at_launch": metrics.get("threads"),
            "first_frame_at": utc_now() if win.get("ok") else None,
            "first_frame_stats": win.get("stats"),
            "launch_process_details": metrics.get("process_details", []),
        })
        failed = []
        if not win.get("ok"):
            failed.append("no non-black changed frame with game process within %ss" % timeout)
        if win.get("ok") and not checks["screenshot_nonblack"]:
            failed.append("screenshot black")
        if not checks["process_alive"]:
            failed.append("game process not alive")
        if not checks["serial_clean"]:
            failed.append("serial faults: %d" % scan["match_count"])
        if not checks["serial_capture"]["connected"]:
            failed.append("serial capture not connected")
        detail = "launched via %s; first frame in %ss" % (method, win.get("elapsed_s")) if not failed else \
            "launch failed: " + "; ".join(failed)
        if failed:
            return phase_fail(evidence, v, name, detail, checks=checks, extra={"launch_window": win})
        return phase_pass(evidence, v, name, detail, checks=checks, extra={"launch_window": win}, t0=t0)
    finally:
        if serial_cap:
            try:
                platform.serial_stop(serial_cap, evidence=evidence, phase=name)
            except Exception:
                pass
        shutil.rmtree(scratch, ignore_errors=True)


# --------------------------------------------------------------------------
# phase: play
# --------------------------------------------------------------------------
DEFAULT_PLAY_ACTIONS = [
    # relative seconds, action
    {"at": 2.0, "type": "click", "x": 960, "y": 600},
    {"at": 5.0, "type": "key", "keys": ["ret"]},
    {"at": 10.0, "type": "key", "keys": ["spc"]},
    {"at": 18.0, "type": "key", "keys": ["down"]},
    {"at": 22.0, "type": "key", "keys": ["ret"]},
    {"at": 32.0, "type": "key", "keys": ["right"]},
    {"at": 40.0, "type": "key", "keys": ["ret"]},
]


def make_play_schedule(duration, input_script=None):
    if input_script:
        data = read_json(input_script)
        if not isinstance(data, list):
            raise SystemExit("--input-script must contain a JSON list of actions")
        actions = []
        for i, a in enumerate(data):
            a = dict(a)
            a.setdefault("at", 2.0 + i * 3.0)
            actions.append(a)
        return sorted(actions, key=lambda a: float(a.get("at", 0)))
    actions = list(DEFAULT_PLAY_ACTIONS)
    # continue gentle input cycling for long play sessions
    t = 55.0
    cycle = [
        {"type": "key", "keys": ["ret"]},
        {"type": "click", "x": 940, "y": 580},
        {"type": "key", "keys": ["down"]},
        {"type": "key", "keys": ["ret"]},
        {"type": "key", "keys": ["spc"]},
    ]
    idx = 0
    while t < duration - 2:
        a = dict(cycle[idx % len(cycle)])
        a["at"] = t
        actions.append(a)
        idx += 1
        t += 30.0
    return sorted(actions, key=lambda a: float(a.get("at", 0)))


def perform_input(platform, evidence, phase, action):
    typ = action.get("type")
    if typ == "click":
        x, y = int(action.get("x", 960)), int(action.get("y", 540))
        platform.click(x, y, settle=float(action.get("settle", 0.35)))
        replay_event(evidence, phase, "click", x=x, y=y)
    elif typ == "move":
        x, y = int(action["x"]), int(action["y"])
        platform.move(x, y)
        replay_event(evidence, phase, "move", x=x, y=y)
    elif typ == "key":
        keys = action.get("keys")
        if isinstance(keys, str):
            keys = [keys]
        plat_keys = []
        for k in keys:
            parts = []
            for ch in k.split("+"):
                if len(ch) == 1 and ch in KEYMAP:
                    parts.append(KEYMAP[ch])
                elif ch == " ":
                    parts.append("spc")
                else:
                    parts.append(ch)
            plat_keys.append("+".join(parts))
        platform.key(plat_keys, sleep=float(action.get("sleep", 0.12)))
        replay_event(evidence, phase, "key", keys=plat_keys)
    elif typ == "type":
        text = action.get("text", "")
        platform.type_text(text)
        replay_event(evidence, phase, "type", text=text)
    elif typ == "drag":
        platform.drag(int(action["x1"]), int(action["y1"]), int(action["x2"]), int(action["y2"]))
        replay_event(evidence, phase, "drag", x1=action["x1"], y1=action["y1"],
                     x2=action["x2"], y2=action["y2"])
    else:
        replay_event(evidence, phase, "noop", action=action)


def phase_play(args, platform, app, evidence, v):
    name = "play"
    t0 = time.time()
    missing = _prereq_check(v, ("install", "launch"))
    if missing:
        return phase_fail(evidence, v, name,
                          "prerequisite phases not PASS: %s (run install and launch first)" % ", ".join(missing))
    req_seconds = getattr(args, "play_seconds", PLAY_REQUIRED_SECONDS)
    if req_seconds is None:
        req_seconds = PLAY_REQUIRED_SECONDS
    req_seconds = float(req_seconds)
    short_play = req_seconds < PLAY_REQUIRED_SECONDS
    scratch = tempfile.mkdtemp(prefix="hgos-play-")
    serial_cap = None
    try:
        procs0 = find_game_procs(platform, app)
        if not procs0:
            return phase_fail(evidence, v, name,
                              "game process is not running at play start; run launch phase first")
        schedule = make_play_schedule(req_seconds, getattr(args, "input_script", None))
        serial_cap = platform.serial_start("play-%s" % app["appid"], evidence=evidence)
        if not serial_cap.get("connected"):
            return phase_fail(evidence, v, name,
                              "serial capture unavailable: %s" % serial_cap.get("error", "not connected"))

        start = time.time()
        end_time = start + req_seconds
        # screenshot times: start, after early inputs, mid, end
        shot_times = [0.0, min(6.0, req_seconds * 0.3), req_seconds * 0.5, max(0.0, req_seconds - 0.5)]
        shot_times = sorted(set(round(x, 2) for x in shot_times))
        shots = []  # list dict ppm path, t, stats, diff_vs_base
        shot_names = ["10_play_start.png", "11_play_after_input.png",
                      "12_play_mid.png", "13_play_end.png"]
        next_shot_i = 0
        next_proc_check = start
        next_metrics = start
        alive_samples = 0
        dead_samples = 0
        last_alive = start
        metrics_samples = []
        actions = [a for a in schedule if float(a.get("at", 0)) < req_seconds]
        ai = 0
        base_ppm = None
        baseline_stats = None
        first_shot = None
        while True:
            now = time.time()
            elapsed = now - start
            if elapsed >= req_seconds:
                break
            # actions
            while ai < len(actions) and elapsed >= float(actions[ai]["at"]):
                try:
                    perform_input(platform, evidence, name, actions[ai])
                except Exception as e:
                    replay_event(evidence, name, "input_error", step=actions[ai], error=str(e))
                ai += 1
            # process check every 8s
            if now >= next_proc_check:
                procs = find_game_procs(platform, app)
                if procs:
                    alive_samples += 1
                    last_alive = time.time()
                else:
                    dead_samples += 1
                next_proc_check = now + 8.0
            # per-process metrics every ~30s
            if now >= next_metrics:
                p = find_game_procs(platform, app)
                if p:
                    m = game_process_metrics(platform, p[0:1])
                    metrics_samples.append({"t": round(elapsed, 1), "rss_kb": m.get("rss_kb"),
                                            "threads": m.get("threads"), "pids": [x["pid"] for x in p]})
                next_metrics = now + max(15.0, min(45.0, req_seconds / 5.0))
            # screenshots
            if next_shot_i < len(shot_times) and elapsed >= shot_times[next_shot_i]:
                ppm = os.path.join(scratch, "play_%d.ppm" % next_shot_i)
                try:
                    platform.shot(ppm)
                    st = image_stats(ppm)
                    if base_ppm is None:
                        base_ppm = ppm
                        baseline_stats = st
                        diff = {"changed_fraction": 0.0, "mean_abs_diff": 0.0, "distinct": False}
                    else:
                        diff = frame_diff(base_ppm, ppm)
                    name_i = shot_names[min(next_shot_i, len(shot_names) - 1)]
                    if next_shot_i >= len(shot_names):
                        name_i = "14_play_%ds.png" % int(elapsed)
                    png_path = os.path.join(evidence, name_i)
                    ppm_to_png(ppm, png_path)
                    ocr = ocr_text(png_path) if next_shot_i in (0, 1) else None
                    rec = record_screenshot(evidence, name, name_i, name_i, st, ppm,
                                            diff=diff if base_ppm else None, ocr=ocr,
                                            extra={"t_s": round(elapsed, 2)})
                    shots.append({"t": round(elapsed, 2), "file": name_i, "ppm": ppm,
                                  "stats": st, "diff_vs_base": diff, "record": rec})
                    if first_shot is None:
                        first_shot = shots[-1]
                    log_command(evidence, "qmp screenshot %s at t=%ss" % (name_i, round(elapsed, 1)),
                                note="mean_luma=%s" % st["mean_luma"])
                except Exception as e:
                    replay_event(evidence, name, "screenshot_error", error=str(e))
                next_shot_i += 1
            # short tick so input/screenshot deadlines stay accurate
            time.sleep(0.2)
        duration_actual = time.time() - start
        # final process liveness check
        final_procs = find_game_procs(platform, app)
        final_metrics = game_process_metrics(platform, final_procs) if final_procs else {}
        if final_procs:
            alive_samples += 1
            last_alive = time.time()
        else:
            dead_samples += 1
        # ensure at least two screenshots (start + end) exist
        if len(shots) < 2 and req_seconds >= 1:
            ppm = os.path.join(scratch, "play_final.ppm")
            platform.shot(ppm)
            st = image_stats(ppm)
            fn = "13_play_end.png"
            png_path = os.path.join(evidence, fn)
            ppm_to_png(ppm, png_path)
            diff = frame_diff(base_ppm, ppm) if base_ppm else None
            ocr = ocr_text(png_path)
            rec = record_screenshot(evidence, name, fn, fn, st, ppm, diff=diff, ocr=ocr,
                                    extra={"t_s": round(duration_actual, 2)})
            shots.append({"t": round(duration_actual, 2), "file": fn, "ppm": ppm,
                          "stats": st, "diff_vs_base": diff, "record": rec})
        serial = platform.serial_stop(serial_cap, evidence=evidence, phase=name)
        serial_cap = None
        scan = platform.scan_serial(os.path.join(evidence, "serial.log"),
                                          since=serial.get("offset", 0))
        audio = platform.audio_probe(evidence, app["appid"])
        v["audio"] = {"disposition": audio.get("disposition"), "measured_at": audio.get("measured_at")}
        # pairwise distinct frames among captured screenshots
        distinct_pairs = 0
        total_pairs = 0
        max_diff = 0.0
        for i in range(len(shots)):
            for j in range(i + 1, len(shots)):
                total_pairs += 1
                try:
                    d = frame_diff(shots[i]["ppm"], shots[j]["ppm"])
                except Exception:
                    continue
                max_diff = max(max_diff, d.get("changed_fraction", 0.0))
                if d.get("distinct"):
                    distinct_pairs += 1
        distinct_frames = len({s["file"] for s in shots if s.get("diff_vs_base", {}).get("distinct")}) + 1
        rss_vals = [m["rss_kb"] for m in metrics_samples if m.get("rss_kb")] + \
                   ([final_metrics.get("rss_kb")] if final_metrics.get("rss_kb") else [])
        thr_vals = [m["threads"] for m in metrics_samples if m.get("threads")] + \
                   ([final_metrics.get("threads")] if final_metrics.get("threads") else [])
        checks = {
            "requested_seconds": req_seconds,
            "required_seconds": PLAY_REQUIRED_SECONDS,
            "duration_actual_s": round(duration_actual, 2),
            "short_play": short_play,
            "process_alive_start": True,
            "process_alive_end": bool(final_procs),
            "alive_samples": alive_samples,
            "dead_samples": dead_samples,
            "max_time_without_process_s": round(max(0.0, time.time() - last_alive - 1), 2)
                if not final_procs else 0.0,
            "final_pids": [p["pid"] for p in final_procs],
            "screenshots": [{"file": s["file"], "t": s["t"], "stats": s["stats"]} for s in shots],
            "screenshot_count": len(shots),
            "distinct_pairs": distinct_pairs,
            "pair_count": total_pairs,
            "max_changed_fraction": round(max_diff, 5),
            "two_distinct_screenshots": distinct_pairs > 0,
            "input_actions_planned": len(actions),
            "input_actions_sent": ai,
            "serial_capture": {"connected": serial.get("connected"), "bytes": serial.get("bytes")},
            "serial_faults": {"match_count": scan["match_count"], "lines": scan["lines"]},
            "serial_clean": scan["match_count"] == 0,
            "audio_disposition": audio.get("disposition"),
            "metrics_samples": metrics_samples,
        }
        update_perf(evidence, app["appid"], {
            "play": {
                "duration_s": round(duration_actual, 2),
                "rss_kb_max": max(rss_vals) if rss_vals else None,
                "threads_max": max(thr_vals) if thr_vals else None,
                "metrics_samples": metrics_samples,
                "screenshot_times_s": [s["t"] for s in shots],
                "max_changed_fraction": round(max_diff, 5),
                "alive_samples": alive_samples,
                "dead_samples": dead_samples,
                "completed_at": utc_now(),
            }
        })
        failed = []
        if short_play:
            failed.append("play seconds %.0f < %d required (smoke only; not a PASS)"
                          % (req_seconds, PLAY_REQUIRED_SECONDS))
        if not final_procs:
            failed.append("game process not alive at end")
        if dead_samples:
            failed.append("game process missing in %d liveness checks" % dead_samples)
        if not checks["two_distinct_screenshots"]:
            failed.append("fewer than 2 distinct screenshots (frame diff)")
        if not checks["serial_clean"]:
            failed.append("serial faults: %d" % scan["match_count"])
        if not checks["serial_capture"]["connected"]:
            failed.append("serial capture not connected")
        detail = "alive %ss; %d screenshots (%d distinct pairs); %d inputs" % (
            round(duration_actual, 1), len(shots), distinct_pairs, ai)
        if failed:
            return phase_fail(evidence, v, name, "play failed: " + "; ".join(failed),
                              checks=checks, extra={"smoke_only": short_play})
        return phase_pass(evidence, v, name, detail, checks=checks, t0=t0)
    finally:
        if serial_cap:
            try:
                platform.serial_stop(serial_cap, evidence=evidence, phase=name)
            except Exception:
                pass
        shutil.rmtree(scratch, ignore_errors=True)


# --------------------------------------------------------------------------
# phase: save
# --------------------------------------------------------------------------
SAVE_LOCATOR_PY = r'''#!/usr/bin/env python3
import glob, hashlib, json, os, sys, time
P = json.loads(sys.argv[1])
appid = int(P["appid"])
installdir = P["installdir"]
title = P.get("title") or installdir
extra = P.get("save_path") or ""
HOME = "/home/hobby"
STEAM = os.path.join(HOME, ".local/share/Steam")
COMMON = os.path.join(STEAM, "steamapps/common", installdir)
now = time.time()
recent_window = float(P.get("recent_hours", 12)) * 3600.0

def norm(s):
    return "".join(ch for ch in s.lower() if ch.isalnum())

needles = [norm(installdir), norm(title), str(appid)]
needles = [n for n in needles if len(n) >= 3 or n.isdigit()]

cands = {}
def add(path, reason, prune=True):
    path = os.path.normpath(path)
    if not os.path.exists(path):
        return
    if path not in cands:
        cands[path] = reason

def is_save_like(name):
    n = name.lower()
    return any(k in n for k in ("save", "saved", "profile", "userdata", "slot"))

# 1. explicit paths
for p in [x for x in extra.split(":") if x.strip()]:
    add(p.strip(), "explicit --save-path")

# 2. Steam API data
for p in glob.glob(os.path.join(STEAM, "steamapps/compatdata", str(appid))):
    add(p, "steam-appid-compatdata")
for p in glob.glob(os.path.join(STEAM, "userdata/*", str(appid))):
    add(p, "steam-userdata-appid")

# 3. known per-home roots: name matches title/installdir/appid, or save-like + recent
scan_roots = [
    (HOME, 1),
    (os.path.join(HOME, ".config"), 2),
    (os.path.join(HOME, ".local/share"), 2),
    (os.path.join(HOME, ".var/app"), 3),
    (os.path.join(HOME, ".renpy"), 2),
]
skip_dirs = set()
for s in ("Steam", ".local/share/Steam", ".cache", ".mozilla", "snap"):
    skip_dirs.add(os.path.normpath(os.path.join(HOME, s)))

def matches_needle(name):
    n = norm(name)
    return any(needle in n for needle in needles)

def walk_root(root, maxdepth):
    root = os.path.normpath(root)
    if not os.path.isdir(root):
        return
    base_depth = root.count(os.sep)
    for dirpath, dirnames, filenames in os.walk(root, topdown=True, followlinks=False):
        depth = dirpath.count(os.sep) - base_depth
        normdir = os.path.normpath(dirpath)
        if normdir in skip_dirs or (normdir == os.path.normpath(HOME) and False):
            dirnames[:] = []
            continue
        # prune big Steam / cache trees
        pruned = []
        for d in dirnames:
            full = os.path.normpath(os.path.join(dirpath, d))
            if full in skip_dirs:
                continue
            if normdir == os.path.normpath(os.path.join(HOME, ".local/share")) and d == "Steam":
                continue
            if d in ("cache", "Cache", "logs", "shadercache", "depotcache",
                     "steamrt64", "steamrt32", "ubuntu12_32", "ubuntu12_64",
                     "package", "clientui", "resource", "graphics", "htmlcache"):
                continue
            pruned.append(d)
        dirnames[:] = pruned if depth < maxdepth else []
        # candidate rules
        for name in list(dirnames) + filenames:
            full = os.path.normpath(os.path.join(dirpath, name))
            try:
                st = os.lstat(full)
            except OSError:
                continue
            age = now - st.st_mtime
            if matches_needle(name):
                add(full, "name-matches-title")
            elif is_save_like(name) and age < recent_window and depth <= maxdepth:
                add(full, "save-like-recent")

# 4. game dir: only save-like subpaths (never walk the whole game tree)
if os.path.isdir(COMMON):
    try:
        for e in os.scandir(COMMON):
            if e.is_dir(follow_symlinks=False) and is_save_like(e.name):
                add(e.path, "game-dir-save-like")
    except OSError:
        pass
    for rel in ("game/saves", "saves", "save", "SaveGames", "SaveData"):
        p = os.path.join(COMMON, rel)
        if os.path.exists(p):
            add(p, "game-dir-known-%s" % rel)
    # Ren'Py / Unity save-like files at top two levels
    for p in glob.glob(os.path.join(COMMON, "*/*.sav")) + glob.glob(os.path.join(COMMON, "*/*.save")):
        add(p, "game-dir-save-ext")
    for p in glob.glob(os.path.join(HOME, ".renpy", "*")):
        if matches_needle(os.path.basename(p)) or is_save_like(os.path.basename(p)):
            add(p, "renpy")

# 5. home root itself if it contains a save dir matching title
for p in glob.glob(os.path.join(HOME, "*")):
    b = os.path.basename(p)
    if matches_needle(b) or is_save_like(b):
        try:
            age = now - os.stat(p).st_mtime
        except OSError:
            continue
        if matches_needle(b) or age < recent_window:
            add(p, "home-root-match")

def digest_path(path):
    if os.path.isfile(path):
        files = [path]
        base = os.path.dirname(path)
    elif os.path.isdir(path):
        files = []
        base = path
        for dp, dns, fns in os.walk(path, followlinks=False):
            for fn in fns:
                files.append(os.path.join(dp, fn))
    else:
        return {"kind": "other", "files": 0, "bytes": 0, "digest": None, "mtime": None}
    files.sort()
    h = hashlib.sha256()
    total = 0
    maxmtime = 0
    for fp in files:
        rel = os.path.relpath(fp, base)
        try:
            st = os.lstat(fp)
        except OSError:
            continue
        total += st.st_size
        maxmtime = max(maxmtime, st.st_mtime)
        content = "-"
        if os.path.islink(fp):
            content = "L:" + os.readlink(fp)
            h.update(("L\t%s\t%s\n" % (rel, content)).encode("utf-8", "replace"))
            continue
        if st.st_size <= 1024 * 1024:
            try:
                hh = hashlib.sha256()
                with open(fp, "rb") as f:
                    while True:
                        b = f.read(65536)
                        if not b:
                            break
                        hh.update(b)
                content = hh.hexdigest()
            except OSError:
                content = "-"
        h.update(("F\t%s\t%d\t%s\n" % (rel, st.st_size, content)).encode("utf-8", "replace"))
    return {"kind": "dir" if os.path.isdir(path) else "file",
            "files": len(files), "bytes": total, "digest": h.hexdigest(),
            "mtime": maxmtime}

out_paths = []
for p in sorted(cands):
    info = digest_path(p)
    info["path"] = p
    info["reason"] = cands[p]
    info["exists"] = os.path.exists(p)
    out_paths.append(info)
print(json.dumps({"ok": True, "appid": appid, "found": len(out_paths) > 0,
                  "scanned_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
                  "paths": out_paths}))
'''


def locate_saves(platform, app, save_path="", recent_hours=12):
    payload = json.dumps({"appid": int(app["appid"]), "installdir": app["installdir"],
                          "title": app.get("name", ""), "save_path": save_path or "",
                          "recent_hours": recent_hours})
    platform.guest.put_text(SAVE_LOCATOR_PY, "/tmp/hgos-save-locator.py", 0o755)
    r = platform.guest.run("python3 /tmp/hgos-save-locator.py %s" % shlex.quote(payload), timeout=90)
    for line in reversed(r["out"].strip().splitlines()):
        if line.startswith("{"):
            try:
                return json.loads(line)
            except ValueError:
                continue
    raise GuestError("save locator returned no JSON: %s" % r["out"][-400:])


def check_install_intact(platform, app, manifest):
    exes = [{"path": e["path"], "sha256": e.get("sha256")} for e in app.get("exes", [])
            if e.get("exists") and e.get("sha256")]
    payload = json.dumps({"appid": int(app["appid"]), "installdir": app["installdir"], "exes": exes})
    # /tmp is tmpfs and is cleared by the save-phase reboot; re-upload the
    # content-assert helper before running it.
    platform.guest.put_text(GUEST_ASSERT_PY, "/tmp/hgos-install-assert.py", 0o755)
    out = platform.guest.run("python3 /tmp/hgos-install-assert.py %s" % shlex.quote(payload),
                             timeout=120)
    ga = None
    for line in reversed(out["out"].strip().splitlines()):
        if line.startswith("{"):
            try:
                ga = json.loads(line)
                break
            except ValueError:
                pass
    if ga is None:
        raise GuestError("content assert returned no JSON")
    content = manifest.get("content", {})
    return {
        "content_digest_match": bool(ga.get("content")) and ga["content"].get("digest") == content.get("source_digest"),
        "content_files_match": bool(ga.get("content")) and ga["content"].get("files") == content.get("source_files"),
        "content_bytes_match": bool(ga.get("content")) and ga["content"].get("bytes") == content.get("source_bytes"),
        "acf_stateflags_installed": (ga.get("acf_fields") or {}).get("StateFlags") == "4",
        "acf_buildid_match": (ga.get("acf_fields") or {}).get("buildid") == str(app.get("buildid", "")),
        "launch_exes_sha256_match": bool(ga.get("exes")) and all(e.get("match") for e in ga.get("exes", []))
            if app.get("exes") else True,
        "details": ga,
    }


def compare_save_snapshots(pre, post):
    pre_paths = {p["path"]: p for p in pre.get("paths", [])}
    post_paths = {p["path"]: p for p in post.get("paths", [])}
    present = []
    missing = []
    changed = []
    same = []
    for path, info in pre_paths.items():
        if path in post_paths and post_paths[path].get("exists"):
            present.append(path)
            if post_paths[path].get("digest") == info.get("digest"):
                same.append(path)
            else:
                changed.append(path)
        else:
            missing.append(path)
    return {
        "pre_count": len(pre_paths),
        "post_count": len(post_paths),
        "present": present,
        "missing": missing,
        "digest_same": same,
        "digest_changed": changed,
        "all_present": bool(pre_paths) and not missing,
        "pre_digests": {p: pre_paths[p].get("digest") for p in pre_paths},
        "post_digests": {p: post_paths.get(p, {}).get("digest") for p in pre_paths},
    }


def phase_save(args, platform, app, evidence, v):
    name = "save"
    t0 = time.time()
    missing = _prereq_check(v, ("install", "launch", "play"))
    if missing:
        return phase_fail(evidence, v, name,
                          "prerequisite phases not PASS: %s (save requires install+launch+play)" % ", ".join(missing))
    manifest = read_json(os.path.join(evidence, "manifest.json")) or {}
    serial_cap = None
    scratch = tempfile.mkdtemp(prefix="hgos-save-")
    try:
        # 1. locate saves before reboot
        try:
            pre = locate_saves(platform, app, getattr(args, "save_path", "") or "")
        except Exception as e:
            return phase_fail(evidence, v, name, "save locator failed: %s" % e)
        write_json(os.path.join(evidence, "save-pre.json"), pre)
        log_command(evidence, "save-locator pre-reboot", note="found=%d paths" % len(pre.get("paths", [])))
        if not pre.get("found"):
            return phase_fail(evidence, v, name,
                              "no save/prefix artifacts located before reboot; play/save the game or pass --save-path",
                              checks={"save_pre": pre})
        pre_paths_summary = [{"path": p["path"], "reason": p.get("reason"),
                               "files": p.get("files"), "bytes": p.get("bytes")} for p in pre["paths"]]

        # 2. serial capture + reboot
        serial_cap = platform.serial_start("save-%s" % app["appid"], evidence=evidence)
        if not serial_cap.get("connected"):
            return phase_fail(evidence, v, name,
                              "serial capture unavailable: %s" % serial_cap.get("error", "not connected"))
        reboot = platform.reboot_guest(timeout=getattr(args, "reboot_timeout", 300), evidence=evidence)
        if not reboot.get("ping_up", {}).get("ok"):
            return phase_fail(evidence, v, name, "VM did not come back after reboot",
                              checks={"reboot": reboot})
        # Let boot-time session writes finish before the VM is stopped for
        # e2fsck; stopping a clone mid-boot leaves the ext4 image with false
        # positive errors on a slow (qcow2/CIFS) disk.
        settle = float(os.environ.get("HGOS_SAVE_SETTLE_S", "75"))
        if settle > 0:
            time.sleep(settle)
        # Do not block 180 s for an autostart that HobbyOS does not perform;
        # Steam-method save phases start the client via ensure_steam() below.
        steam_up = platform.wait_steam(timeout=8)
        log_command(evidence, "wait-steam after reboot", note=json.dumps(steam_up))

        # 3. e2fsck on a copy of the disk (stops/starts VM cleanly around the copy)
        fsck = platform.host_e2fsck(evidence, timeout=1800)
        if not fsck.get("ping_up", {}).get("ok"):
            return phase_fail(evidence, v, name, "VM did not come back after e2fsck",
                              checks={"reboot": reboot, "fsck": fsck})
        steam_after_fsck = fsck.get("steam_up") or {"ok": False}

        # 4. relaunch + screenshot
        method = getattr(args, "method", "") or (v["phases"]["launch"].get("checks", {}).get("method") or "steam")
        direct_cmd = getattr(args, "direct", "") or (v["phases"]["launch"].get("checks", {}).get("direct_cmd") or "")
        if method == "direct" and not direct_cmd:
            return phase_fail(evidence, v, name, "launch phase used --direct but save has no --direct command",
                              checks={"reboot": reboot, "fsck": fsck})
        steam_prep = None
        if method in ("steam", "steam-ui"):
            steam_prep = ensure_steam(platform, evidence, timeout=150)
            if not steam_prep.get("ok"):
                return phase_fail(evidence, v, name,
                                  "Steam not running after reboot/fsck and could not be started: %s" % steam_prep,
                                  checks={"reboot": reboot, "fsck": fsck, "steam_prep": steam_prep})
            if method == "steam-ui":
                time.sleep(2.5)
        pre_ppm = _take_ppm(platform, scratch, "post_reboot_desktop")
        pre_stats = image_stats(pre_ppm)
        png_desktop = "19_save_reboot_desktop.png"
        ppm_to_png(pre_ppm, os.path.join(evidence, png_desktop))
        record_screenshot(evidence, name, png_desktop, png_desktop, pre_stats, pre_ppm,
                          ocr=ocr_text(os.path.join(evidence, png_desktop)),
                          extra={"note": "desktop after reboot+fsck before relaunch"})

        launch_tag = "save-launch-%s" % app["appid"]
        ui_click = None
        if method in ("steam", "direct"):
            platform.guest.start_job(launch_tag, launch_script(app, method, direct_cmd), interpreter="bash")
        elif method == "steam-ui":
            ui_wait = 15.0 if (steam_prep or {}).get("already_running") else 180.0
            ui_click = click_steam_ui_play(platform, app, evidence, scratch, name,
                                           wait_s=ui_wait, pre_ppm_out=pre_ppm)
            if ui_click is None:
                return phase_fail(evidence, v, name,
                                  "steam-ui: could not locate a Play button by OCR after reboot (see %s/screenshots.md)" % evidence,
                                  checks={"reboot": reboot, "fsck": fsck, "method": "steam-ui",
                                          "steam_prep_after_reboot": steam_prep})
        else:
            return phase_fail(evidence, v, name, "unsupported relaunch method %r for save phase" % method,
                              checks={"reboot": reboot, "fsck": fsck})
        win = wait_for_game_window(platform, app, evidence, pre_ppm,
                                   getattr(args, "launch_timeout", 180) or 180,
                                   launch_tag, "20_save_relaunch.png", name)
        time.sleep(2.0)
        relaunch_procs = find_game_procs(platform, app)

        # 5. post-reboot save snapshot
        try:
            post = locate_saves(platform, app, getattr(args, "save_path", "") or "")
        except Exception as e:
            post = {"ok": False, "error": str(e), "paths": []}
        write_json(os.path.join(evidence, "save-post.json"), post)
        cmp = compare_save_snapshots(pre, post)

        # 6. game content integrity after reboot
        try:
            intact = check_install_intact(platform, app, manifest)
        except Exception as e:
            intact = {"error": str(e), "content_digest_match": False}

        # 7. serial stop + scan
        serial = platform.serial_stop(serial_cap, evidence=evidence, phase=name)
        serial_cap = None
        scan = platform.scan_serial(os.path.join(evidence, "serial.log"),
                                          since=serial.get("offset", 0))
        audio = platform.audio_probe(evidence, app["appid"])
        v["audio"] = {"disposition": audio.get("disposition"), "measured_at": audio.get("measured_at")}

        checks = {
            "save_paths_pre": pre_paths_summary,
            "save_paths_pre_count": len(pre.get("paths", [])),
            "save_persistence": cmp,
            "reboot": reboot,
            "steam_up_after_reboot": steam_up,
            "steam_up_after_fsck": steam_after_fsck,
            "e2fsck": {"rc": fsck.get("rc"), "ok": fsck.get("ok"), "disk": fsck.get("disk"),
                       "method": fsck.get("method"), "copy_rc": fsck.get("copy_rc"),
                       "copy_seconds": fsck.get("copy_seconds"), "duration_s": fsck.get("duration_s")},
            "relaunch_method": method,
            "steam_prep_after_reboot": steam_prep,
            "relaunch_steam_ui_click": ui_click,
            "relaunch_first_frame_found": bool(win.get("ok")),
            "relaunch_elapsed_s": win.get("elapsed_s"),
            "relaunch_stats": win.get("stats"),
            "relaunch_diff_vs_pre": win.get("diff_vs_pre"),
            "relaunch_screenshot_nonblack": bool(win.get("stats") and not win["stats"]["is_black"]),
            "relaunch_screenshot": win.get("screenshot"),
            "relaunch_process_alive": bool(relaunch_procs),
            "relaunch_pids": [p["pid"] for p in relaunch_procs],
            "content_intact_after_reboot": intact,
            "content_intact": all(bool(intact.get(k)) for k in
                                  ("content_digest_match", "content_files_match", "content_bytes_match",
                                   "acf_stateflags_installed", "acf_buildid_match", "launch_exes_sha256_match")),
            "serial_capture": {"connected": serial.get("connected"), "bytes": serial.get("bytes")},
            "serial_faults": {"match_count": scan["match_count"], "lines": scan["lines"]},
            "serial_clean": scan["match_count"] == 0,
            "audio_disposition": audio.get("disposition"),
        }
        update_perf(evidence, app["appid"], {
            "save": {
                "reboot_total_s": reboot.get("total_s"),
                "ping_down_after_s": reboot.get("ping_down_after_s"),
                "ping_up_after_s": reboot.get("ping_up_after_s"),
                "reboot_method": reboot.get("method"),
                "e2fsck_rc": fsck.get("rc"),
                "e2fsck_duration_s": fsck.get("duration_s"),
                "relaunch_to_first_frame_s": win.get("elapsed_s") if win.get("ok") else None,
                "completed_at": utc_now(),
            }
        })
        failed = []
        if not cmp["all_present"]:
            failed.append("save paths missing after reboot: %s" % (cmp["missing"] or "none found"))
        if not fsck.get("ok"):
            failed.append("e2fsck rc=%s (expected 0)" % fsck.get("rc"))
        if not win.get("ok"):
            failed.append("relaunch did not reach a non-black changed frame")
        if not relaunch_procs:
            failed.append("relaunch game process not alive")
        if not checks["content_intact"]:
            failed.append("installed game content/acf changed or not intact after reboot")
        if not checks["serial_clean"]:
            failed.append("serial faults: %d" % scan["match_count"])
        if not checks["serial_capture"]["connected"]:
            failed.append("serial capture not connected")
        detail = "rebooted (%s) + e2fsck rc=%s + relaunch %ss; %d save paths persisted" % (
            reboot.get("method"), fsck.get("rc"), win.get("elapsed_s"), len(cmp["present"]))
        if failed:
            return phase_fail(evidence, v, name, "save failed: " + "; ".join(failed), checks=checks)
        return phase_pass(evidence, v, name, detail, checks=checks, t0=t0)
    finally:
        if serial_cap:
            try:
                platform.serial_stop(serial_cap, evidence=evidence, phase=name)
            except Exception:
                pass
        shutil.rmtree(scratch, ignore_errors=True)


# --------------------------------------------------------------------------
# CLI
# --------------------------------------------------------------------------
def add_common_args(p):
    p.add_argument("--appid", required=True)
    p.add_argument("--evidence", required=True)
    p.add_argument("--inventory", default=DEFAULT_INVENTORY)
    p.add_argument("--nas", default=DEFAULT_NAS)
    p.add_argument("--vm", default="214")
    p.add_argument("--clone", default="")
    p.add_argument("--c2-host", dest="c2_host", default="")
    p.add_argument("--guest-url", dest="guest_url", default="")


def main(argv=None):
    ap = argparse.ArgumentParser(description="HobbyOS Steam-games gate harness")
    sub = ap.add_subparsers(dest="cmd", required=True)

    for name in ("phase-install", "phase-launch", "phase-play", "phase-save"):
        p = sub.add_parser(name)
        add_common_args(p)
        p.add_argument("--direct", default="")
        p.add_argument("--method", default="", choices=["", "steam", "steam-ui", "direct"])
        p.add_argument("--launch-timeout", dest="launch_timeout", type=float, default=180.0)
        p.add_argument("--play-seconds", dest="play_seconds", type=float, default=300.0)
        p.add_argument("--input-script", dest="input_script", default="")
        p.add_argument("--save-path", dest="save_path", default="")
        p.add_argument("--reboot-timeout", dest="reboot_timeout", type=float, default=300.0)
        p.add_argument("--skip-install-check", dest="skip_install_check", action="store_true")
        p.add_argument("--replace", action="store_true")
        p.add_argument("--force", action="store_true")
        p.add_argument("--timeout", type=float, default=7200.0)
        p.add_argument("--port", type=int, default=0)
        p.add_argument("--ws-ip", dest="ws_ip", default="")

    p = sub.add_parser("ping")
    add_common_args(p)
    p = sub.add_parser("shot")
    add_common_args(p)
    p.add_argument("--out", required=True)
    p = sub.add_parser("click")
    add_common_args(p)
    p.add_argument("--x", type=int, required=True)
    p.add_argument("--y", type=int, required=True)
    p = sub.add_parser("key")
    add_common_args(p)
    p.add_argument("--qcode", required=True)
    p = sub.add_parser("guest-run")
    add_common_args(p)
    p.add_argument("--script", required=True)
    p.add_argument("--t", type=float, default=60)
    p = sub.add_parser("audio-probe")
    add_common_args(p)
    p = sub.add_parser("block-external")
    add_common_args(p)
    p.add_argument("--reason", required=True)
    p.add_argument("--evidence-file", dest="evidence_file", required=True)
    p.add_argument("--retest-trigger", dest="retest_trigger", required=True)
    p.add_argument("--summary", default="")
    p = sub.add_parser("show-verdict")
    add_common_args(p)

    args = ap.parse_args(argv)
    platform = make_platform(args)
    app = resolve_app(args.inventory, args.appid)
    evidence = os.path.abspath(args.evidence)

    if args.cmd == "ping":
        print(json.dumps({"ping": platform.guest.ping(), "guest_url": platform.guest.base_url}))
        return 0
    if args.cmd == "shot":
        platform.shot(args.out)
        print(json.dumps(image_stats(args.out)))
        return 0
    if args.cmd == "click":
        platform.click(args.x, args.y)
        print("clicked")
        return 0
    if args.cmd == "key":
        platform.key(args.qcode)
        print("key sent")
        return 0
    if args.cmd == "guest-run":
        r = platform.guest.run(args.script, timeout=args.t)
        print(r["out"])
        return r["code"]
    if args.cmd == "audio-probe":
        doc = platform.audio_probe(evidence, app["appid"])
        print(json.dumps({"disposition": doc["disposition"]}))
        return 0
    if args.cmd == "show-verdict":
        print(json.dumps(read_json(os.path.join(evidence, "verdict.json")), indent=2, sort_keys=True))
        return 0
    if args.cmd == "block-external":
        v = ensure_verdict(evidence, app, platform)
        blocker = {
            "type": "external",
            "reason": args.reason,
            "evidence": args.evidence_file,
            "retest_trigger": args.retest_trigger,
            "recorded_at": utc_now(),
            "summary": args.summary,
        }
        v.setdefault("blockers", []).append(blocker)
        save_verdict(evidence, v)
        print(json.dumps({"verdict": v["verdict"], "blocker": blocker}, indent=2))
        return 0

    v = ensure_verdict(evidence, app, platform)
    os.makedirs(evidence, exist_ok=True)
    log_command(evidence, "run_game.py %s appid=%s vm=%s clone=%s" % (
        args.cmd, app["appid"], platform.vm, platform.cfg.get("clone_dir") or "-"),
        env={"PYTHON": sys.version.split()[0]})
    if args.cmd == "phase-install":
        try:
            return phase_install(args, platform, app, evidence, v)
        except Exception as e:
            return phase_fail(evidence, v, "install", "unhandled exception: %s" % e)
    if args.cmd == "phase-launch":
        try:
            return phase_launch(args, platform, app, evidence, v)
        except Exception as e:
            return phase_fail(evidence, v, "launch", "unhandled exception: %s" % e)
    if args.cmd == "phase-play":
        try:
            return phase_play(args, platform, app, evidence, v)
        except Exception as e:
            return phase_fail(evidence, v, "play", "unhandled exception: %s" % e)
    if args.cmd == "phase-save":
        try:
            return phase_save(args, platform, app, evidence, v)
        except Exception as e:
            return phase_fail(evidence, v, "save", "unhandled exception: %s" % e)
    return 2


if __name__ == "__main__":
    sys.exit(main())
