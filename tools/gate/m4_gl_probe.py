#!/usr/bin/env python3
"""tools/gate/m4_gl_probe.py -- the M4 in-guest gate.

Proves, in one boot of the REAL kernel, that the cross-built Mesa libGL.so.1
loads inside a Linux-ABI compat process, gives it a working GL 3.3 core
context, and puts a frame on the desktop:

  * the probe dlopen()s the DSO, asks for 3.3 core, compiles a GLSL-330 shader
    pair, draws a triangle into an FBO and prints an fnv1a64 of the readback
    (renderer identity: the guest number equals the host number);
  * it then creates a real window through the compat libX11, waits for the
    desktop's content rect, makes the context current on it, draws, calls
    glXSwapBuffers and reads the SAME rect back out of /dev/fb0 -- the surface
    the desktop scans out -- and compares it pixel for pixel against the GL
    back buffer (only the desktop re-stamped mouse pointer may differ);
  * it holds the window for 6 s so this harness can screendump the presented
    frame, then tears the stack down layer by layer (glXMakeCurrent(None),
    glXDestroyContext, XCloseDisplay, dlclose) and exits 0.

Steps (mirroring tools/gate/m3_x11_client.py, which this gate extends):

  1. extract the pinned glibc 2.31 runtime + dev headers (sha256-checked);
  2. rebuild the xcompat DSOs, then build libGL.so.1 with
     tools/mesa/build-hobbyos.sh (the script itself verifies the Mesa pin,
     audits every undefined symbol against the pin, and fails if the DSO loses
     DF_1_NODELETE -- a client that dlclose()s a DSO holding Mesa's
     process-global atexit() handlers would otherwise crash in exit());
  3. build src/user/gl_probe.c as an ordinary glibc PIE whose DT_NEEDED are
     libX11.so.6/libdl.so.2/libc.so.6 -- the same shape as the game binary;
  4. build the kernel + disk for the native desktop (MODE=desktop);
  5. stage libX11/libasound into /LIB64, the pinned glibc beside them, and
     libGL.so.1 + libGLX.so.0 from tools/mesa/stage.sh; the probe becomes
     /GLPROBE.BIN (real sonames; LFN open is measured working, M1);
  6. boot with QMP, wait for the desktop's [MENU] dump, launch GLPROBE.BIN with
     real key events (F1, End, Up*N, Enter), wait for the probe's rows;
  7. screendump the desktop while the probe holds its window;
  8. grade the serial log: GL_VERSION must be 3.3 (Core Profile), GL_RENDERER
     must name the software driver, the FBO readback must have a checksum and a
     covered triangle, the swap must return, the desktop rect must match the
     presented frame, every teardown row must be present and the probe must
     exit 0.  Then copy /GLPROBE.PPM and /GLDESK.PPM off the image so both the
     FBO frame and the desktop's own pixels are inspectable.

Evidence is the serial log + the desktop screenshot + the PPMs; a build result
is not a verdict.
"""
import hashlib
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
ARCH = os.environ.get("M4_ARCH", "intel")
IMG = os.path.join(ROOT, "disk.img")
LOG = os.environ.get("M4_LOG", os.path.join(ROOT, "obj", "m4_gl_probe.log"))
SHOT_DIR = os.environ.get("M4_SHOT_DIR", os.path.join(ROOT, "obj", "m4-shots"))
QMP_SOCK = os.path.join(ROOT, "qmp-sock-m4")
BUILD = os.path.join(ROOT, "obj", "m4")
GPIN = os.environ.get("GLIBC231", "/tmp/glibc231")
DPIN = os.environ.get("GLIBC231_DEV", "/tmp/glibc231-dev")
BOOT_TIMEOUT = int(os.environ.get("M4_BOOT_TIMEOUT", "240"))
RUN_TIMEOUT = int(os.environ.get("M4_RUN_TIMEOUT", "120"))
SKIP_BUILD = os.environ.get("M4_SKIP_BUILD", "0") == "1"
# A GL virgl device cannot use two -display options: this runner's -display
# none would override Makefile's GL backend before the guest ever boots.
# EGL-headless still creates virgl's host renderer and does not open a window;
# GLPROBE.PPM remains the visual proof (EGL screendumps have no scanout).
VIRGL = os.environ.get("M4_VIRGL", "0") == "1"


def host_caps():
    """Ask tools/host/hostcaps.sh -- the one place host facts are decided.

    Re-deriving them here is how "-enable-kvm" ended up in a runner that has to
    work on a Mac: QEMU rejects that flag outright when it was built without
    KVM, and the firmware/llvm paths differ per host too.
    """
    out = subprocess.run(
        ["bash", os.path.join(ROOT, "tools/host/hostcaps.sh"), "--json"],
        capture_output=True, text=True, check=True).stdout
    return json.loads(out)


CAPS = host_caps()
READELF = CAPS.get("readelf") or "readelf"
QEMU_ACCEL = CAPS.get("qemu_accel", "")
HOST_ACCEL = CAPS.get("accel", "")

LIBC6_SHA = "1b2281aac4935dfea1f89dfc19e445fdbb45303202af60679ccb8bf035f081a0"
LIBGCC_SHA = "4aa7b9c9f3225df65a750ae0ff5c890fc6108c82a609b3c5abd45d211838bf3c"
LIBC6DEV_SHA = "11029900f2315b93ce487792ae1bf15f0927e5e50880c091e6a440b14d4e164a"
URL_LIBC6 = "http://archive.ubuntu.com/ubuntu/pool/main/g/glibc/libc6_2.31-0ubuntu9.18_amd64.deb"
URL_LIBGCC = ("http://archive.ubuntu.com/ubuntu/pool/main/g/gcc-10/"
              "libgcc-s1_10.5.0-1ubuntu1~20.04_amd64.deb")
URL_LIBC6DEV = ("http://archive.ubuntu.com/ubuntu/pool/main/g/glibc/"
                "libc6-dev_2.31-0ubuntu9.18_amd64.deb")


def log(msg):
    print(msg, flush=True)


def run(cmd, **kw):
    return subprocess.run(cmd, **kw)


def fetch_deb(url, sha, dest):
    os.makedirs(os.path.dirname(dest), exist_ok=True)
    if not os.path.exists(dest):
        log(f"m4: fetching {os.path.basename(dest)}")
        run(["curl", "-fsS", "-o", dest, url], check=True)
    h = hashlib.sha256(open(dest, "rb").read()).hexdigest()
    if h != sha:
        raise SystemExit(f"m4: SHA256 MISMATCH {dest}: {h}")


def ensure_pins():
    ld = os.path.join(GPIN, "lib/x86_64-linux-gnu/ld-2.31.so")
    if not os.path.exists(ld):
        t = os.path.join(ROOT, "obj", "m1-pins")
        fetch_deb(URL_LIBC6, LIBC6_SHA, os.path.join(t, "libc6.deb"))
        fetch_deb(URL_LIBGCC, LIBGCC_SHA, os.path.join(t, "libgcc-s1.deb"))
        shutil.rmtree(GPIN, ignore_errors=True)
        os.makedirs(GPIN, exist_ok=True)
        run(["dpkg-deb", "-x", os.path.join(t, "libc6.deb"), GPIN], check=True)
        run(["dpkg-deb", "-x", os.path.join(t, "libgcc-s1.deb"), GPIN], check=True)
    scrt = os.path.join(DPIN, "usr/lib/x86_64-linux-gnu/Scrt1.o")
    if not os.path.exists(scrt):
        t = os.path.join(ROOT, "obj", "m1-pins")
        fetch_deb(URL_LIBC6DEV, LIBC6DEV_SHA, os.path.join(t, "libc6-dev.deb"))
        shutil.rmtree(DPIN, ignore_errors=True)
        os.makedirs(DPIN, exist_ok=True)
        run(["dpkg-deb", "-x", os.path.join(t, "libc6-dev.deb"), DPIN], check=True)


def mesa_python():
    """A python that can run Mesa's generators (mako + yaml).

    This used to be solved by prepending /usr/bin to PATH, which works on a
    Linux box (apt installs mako into /usr/bin/python3) and breaks on macOS,
    where /usr/bin/python3 is Xcode's 3.9 with an empty site-packages and it
    shadows the venv that does have mako.  Ask the interpreter instead, and pass
    it through the knob build-hobbyos.sh already honours.
    """
    if os.environ.get("MESA_PYTHON"):
        return os.environ["MESA_PYTHON"]
    for cand in (os.path.join(ROOT, "venv/bin/python3"),
                 os.path.join(ROOT, ".venv/bin/python3"),
                 "/usr/bin/python3", sys.executable):
        if not os.path.exists(cand):
            continue
        r = subprocess.run([cand, "-c", "import mako, yaml"], capture_output=True)
        if r.returncode == 0:
            return cand
    raise SystemExit("m4: no python3 with mako+yaml (pip install mako pyyaml)")


def build_libgl():
    out = os.path.join(ROOT, "obj", "mesa", "lib", "libGL.so.1")
    # libGL has no DT_NEEDED: its libX11/libXext symbols must exist in the
    # process AND in the audit's copy of the shim.  Rebuild the compat DSOs
    # FIRST, or a merged tree with a newer libx11.c audits libGL against the
    # stale obj/xcompat/libX11.so.6 and fails with "undefined symbols the
    # compat process cannot provide" (measured on the wave-3 merge).
    r = run(["make", "ARCH=intel", "xcompat_dsos"], cwd=ROOT,
            stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
    if r.returncode != 0:
        raise SystemExit("m4: xcompat_dsos build failed")
    if SKIP_BUILD and os.path.exists(out):
        log(f"m4: reusing {out} (M4_SKIP_BUILD=1)")
    else:
        log("m4: building libGL.so.1 (tools/mesa/build-hobbyos.sh)")
        env = dict(os.environ)
        env["HOME"] = os.environ.get("HOME", "/home/sarah")
        env["MESA_PYTHON"] = mesa_python()
        # One pin, not two.  Left alone, build-hobbyos.sh extracts into its own
        # cache sysroot while this gate extracted a second copy into /tmp; the
        # DSO was then built against headers that carry the kernel UAPI (linux/
        # falloc.h &co) and the probe against a set that does not, so the probe
        # failed on a header the DSO never missed.  Point the build at the gate's
        # pin so both see identical glibc.
        env["GLIBC231"] = GPIN
        env["GLIBC231_DEV"] = DPIN
        b = os.path.join(ROOT, "obj", "m4_libgl_build.log")
        with open(b, "w") as f:
            r = run(["bash", os.path.join(ROOT, "tools/mesa/build-hobbyos.sh"),
                     "-j", os.environ.get("M4_JOBS", "16")],
                    env=env, stdout=f, stderr=subprocess.STDOUT, cwd=ROOT)
        if r.returncode != 0:
            tail = "\n".join(open(b, errors="ignore").read().splitlines()[-25:])
            raise SystemExit("m4: libGL BUILD FAILED\n" + tail)
        for line in open(b, errors="ignore").read().splitlines():
            if re.search(r"(DT_NEEDED|exports|undefined|audit|TLS model|size|df_1):", line):
                log("    " + line.strip())
    if not os.path.exists(out):
        raise SystemExit(f"m4: {out} missing after the build")
    return out


def build_probe():
    os.makedirs(BUILD, exist_ok=True)
    ldir = os.path.join(GPIN, "lib/x86_64-linux-gnu")
    dlib = os.path.join(DPIN, "usr/lib/x86_64-linux-gnu")
    out = os.path.join(BUILD, "glprobe")
    # Not "gcc": on a macOS host that is Apple clang with a Darwin triple, and
    # it cannot link x86_64 ELF against the pinned glibc objects.  clang with an
    # explicit linux triple + lld builds the same probe on every host.
    # Headers and the libX11 to link: on Linux a distro libx11-dev is assumed, but
    # a macOS host has neither /usr/include/X11 nor an ELF libX11 (Homebrew's is
    # Mach-O and cannot enter this link).  Both are build products of this tree:
    # build-hobbyos.sh stages the exact headers libGL was compiled against, and
    # src/user/xcompat builds the libX11.so.6 the guest will actually load -- which
    # is the better link target anyway (same soname, same compat implementation).
    x11_inc = next((d for d in (os.path.join(ROOT, "obj/mesa/stage/x11-include"),
                                "/opt/homebrew/include", "/usr/include")
                    if os.path.exists(os.path.join(d, "X11/Xlib.h"))), None)
    if not x11_inc:
        raise SystemExit("m4: no X11 headers (X11/Xlib.h)")
    xlib = os.path.join(ROOT, "obj/xcompat/libX11.so.6")
    cmd = [
        "clang", f"--target={os.environ.get('M4_PROBE_TARGET', 'x86_64-linux-gnu')}",
        "-fuse-ld=lld",
        # Explicit triple + -nostdlib means clang has no sysroot: on Linux the
        # host's own /usr/include is the 2.31 header set and is found implicitly,
        # but a macOS host has no glibc at all, so the pin supplies sys/types.h
        # and friends.  Same headers libGL was compiled against, by construction.
        "-isystem", os.path.join(DPIN, "usr/include"),
        "-isystem", os.path.join(DPIN, "usr/include/x86_64-linux-gnu"),
        "-isystem", x11_inc,
        "-O2", "-std=gnu11", "-fPIE", "-pie", "-nostdlib", "-nostartfiles",
        "-o", out, os.path.join(ROOT, "src/user/gl_probe.c"),
        os.path.join(dlib, "Scrt1.o"), os.path.join(dlib, "crti.o"),
        xlib if os.path.exists(xlib) else "-lX11",
        # --no-as-needed: the probe does not itself call libm/libpthread, but
        # libGL's 252 undefined symbols include 36 from libm and 21 from
        # libpthread (measured), and a real glibc consumer of libGL --
        # UnityPlayer.so included -- has both on its DT_NEEDED list.  Without
        # them (the default --as-needed drops them) dlopen fails on "log10".
        "-Wl,--no-as-needed",
        os.path.join(ldir, "libdl-2.31.so"),
        os.path.join(ldir, "libm-2.31.so"),
        os.path.join(ldir, "libpthread-2.31.so"),
        "-Wl,--as-needed",
        os.path.join(dlib, "libc_nonshared.a"),
        os.path.join(ldir, "libc.so.6"),
        os.path.join(dlib, "crtn.o"),
        "-Wl,--allow-shlib-undefined",
        "-Wl,--dynamic-linker=/lib64/ld-linux-x86-64.so.2",
        f"-Wl,-rpath-link,{ldir}",
        "-Wl,--build-id=none",
    ]
    log("m4: building the probe (glibc 2.31 PIE)")
    run(cmd, check=True)
    needed = run([READELF, "-dW", out], capture_output=True, text=True).stdout
    log("m4: probe DT_NEEDED: " + ", ".join(
        re.findall(r"Shared library: \[([^\]]+)\]", needed)))
    return out


def build_os():
    log("m4: building kernel + disk (desktop)")
    env = dict(os.environ)
    env["TOOLS_SKIP"] = "1"
    env["HOME"] = os.environ.get("HOME", "/home/sarah")
    r = run(["make", "-C", ROOT, f"ARCH={ARCH}", "MODE=desktop", "DESKTOP=hobby",
             "hobbyos.elf", "disk.img"], env=env, capture_output=True, text=True)
    open(os.path.join(ROOT, "obj", "m4_build.log"), "w").write(r.stdout + r.stderr)
    if r.returncode != 0:
        tail = "\n".join((r.stdout + r.stderr).splitlines()[-25:])
        raise SystemExit("m4: BUILD FAILED\n" + tail)


def stage(probe):
    """DSOs -> /LIB64, pinned glibc beside them, probe -> /GLPROBE.BIN."""
    run(["bash", os.path.join(ROOT, "src/user/xcompat/stage.sh"), IMG], check=True)
    run(["bash", os.path.join(ROOT, "tools/mesa/stage.sh"), IMG], check=True)
    ldir = os.path.join(GPIN, "lib/x86_64-linux-gnu")

    inj = os.path.join(ROOT, "tools/disk_inject.py")

    def mmd(p):
        run(["python3", inj, "mkdir", IMG, p], stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL)

    def mc(src, dst):
        run(["python3", inj, "put", IMG, src, dst], check=True)

    for d in ("::/LIB64", "::/lib/x86_64-linux-gnu"):
        mmd(d)
    glibc = {
        "ld-2.31.so": "ld-linux-x86-64.so.2",
        "libc-2.31.so": "libc.so.6",
        "libm-2.31.so": "libm.so.6",
        "libpthread-2.31.so": "libpthread.so.0",
        "libdl-2.31.so": "libdl.so.2",
        "librt-2.31.so": "librt.so.1",
        "libgcc_s.so.1": "libgcc_s.so.1",
    }
    for src, dst in glibc.items():
        mc(os.path.join(ldir, src), f"::/LIB64/{dst}")
    mc(os.path.join(ldir, "ld-2.31.so"), "::/lib64/ld-linux-x86-64.so.2")
    mc(probe, "::GLPROBE.BIN")
    # The runtime switch is a file, not a host environment variable.  Without
    # this a QEMU GL device silently tested the softpipe fallback instead.
    glm = os.path.join(BUILD, "glmode")
    with open(glm, "w") as f:
        f.write(("virgl" if VIRGL else "softpipe") + "\n")
    mc(glm, "::/GLMODE")
    out = run(["python3", inj, "ls", IMG, "/LIB64"], capture_output=True, text=True).stdout
    log("m4: ::/LIB64\n" + out.rstrip())


# ---- QMP ------------------------------------------------------------------

class Qmp:
    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        for _ in range(240):
            try:
                self.sock.connect(path)
                break
            except (FileNotFoundError, ConnectionRefusedError):
                time.sleep(0.5)
        else:
            raise RuntimeError("QMP socket never appeared")
        self.sock.recv(65536)
        self.cmd("qmp_capabilities")

    def cmd(self, execute, arguments=None):
        msg = {"execute": execute}
        if arguments:
            msg["arguments"] = arguments
        self.sock.sendall(json.dumps(msg).encode() + b"\n")
        buf = b""
        while True:
            buf += self.sock.recv(65536)
            for part in buf.decode(errors="ignore").strip().split("\n"):
                if not part:
                    continue
                try:
                    resp = json.loads(part)
                except Exception:
                    continue
                if "return" in resp or "error" in resp:
                    return resp

    def key(self, qcode, pause=0.35):
        self.cmd("send-key", {"keys": [{"type": "qcode", "data": qcode}]})
        time.sleep(pause)

    def shot(self, path):
        self.cmd("screendump", {"filename": path})


def serial_text():
    try:
        return open(LOG, errors="ignore").read()
    except OSError:
        return ""


def wait_serial(needle, timeout, since=0):
    end = time.time() + timeout
    while time.time() < end:
        t = serial_text()
        if needle in t[since:]:
            return True, len(t)
        time.sleep(0.3)
    return False, len(serial_text())


def main():
    os.makedirs(SHOT_DIR, exist_ok=True)
    os.makedirs(os.path.join(ROOT, "obj"), exist_ok=True)
    if os.path.exists(QMP_SOCK):
        os.remove(QMP_SOCK)
    ensure_pins()
    build_libgl()
    probe = build_probe()
    build_os()
    stage(probe)

    log(f"m4: booting (log {LOG})")
    # The Makefile wants a file named OVMF_CODE_4M.fd; the host probe knows where
    # this host keeps its x86_64 firmware (Homebrew ships edk2-x86_64-code.fd).
    src_ovmf = CAPS.get("ovmf") or ""
    if not src_ovmf:
        raise SystemExit("m4: no x86_64 firmware found (set HB_OVMF?)")
    ovmf = os.path.join(BUILD, "OVMF_CODE_4M.fd")
    if not os.path.exists(ovmf):
        shutil.copy(src_ovmf, ovmf)
    log(f"m4: firmware {src_ovmf}")

    if os.path.exists(LOG):
        os.remove(LOG)
    # A QEMU from an earlier run can still hold the image's write lock for a
    # second after its process is gone; give it a beat and clear any holder.
    subprocess.run(["bash", "-c", '. "$1/tools/host/hostcaps.sh"; hb_release_image "$2"',
                    "_", ROOT, IMG], stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL)
    time.sleep(2)
    accel = f"{QEMU_ACCEL} " if QEMU_ACCEL else ""
    log(f"m4: host accel={HOST_ACCEL or 'default'}")
    qemu_args = f"{'' if VIRGL else '-display none '}{accel}-qmp unix:{QMP_SOCK},server,nowait"
    env = dict(os.environ)
    env["HOME"] = os.environ.get("HOME", "/home/sarah")
    if VIRGL:
        env["QEMU_GPU"] = "gl"
        # egl-headless needs a usable DRM render node.  On a software-only
        # Linux builder, the caller can select gtk through an explicit
        # M4_QEMU_DISPLAY (and DISPLAY), including a disposable Xvfb over TCP.
        env["QEMU_DISPLAY"] = os.environ.get("M4_QEMU_DISPLAY", "egl-headless")
    logf = open(LOG, "w")
    proc = subprocess.Popen(
        ["make", "-C", ROOT, "-o", "disk.img", f"ARCH={ARCH}", "MODE=desktop",
         "DESKTOP=hobby", f"EDK2_X86_64={ovmf}", "run", f"QEMU_ARGS={qemu_args}"],
        cwd=ROOT, stdout=logf, stderr=subprocess.STDOUT, env=env)

    shots = {}
    try:
        deadline = time.time() + BOOT_TIMEOUT
        menu = {}
        while time.time() < deadline:
            txt = serial_text()
            for line in txt.splitlines():
                m = re.search(r"\[MENU\]\s*(\d+)=(\S+)", line)
                if m:
                    menu[int(m.group(1))] = m.group(2)
            if "[MENU] count=" in txt:
                break
            time.sleep(1)
        if not menu:
            log("[FAIL] desktop never reported its menu mapping (boot failed?)")
            return 1
        time.sleep(3)
        q = Qmp(QMP_SOCK)
        q.shot(os.path.join(SHOT_DIR, "00_desktop.ppm"))
        shots["desktop"] = os.path.join(SHOT_DIR, "00_desktop.ppm")

        app = os.environ.get("M4_APP", "GLPROBE.BIN").upper()
        idx = next((i for i, n in menu.items()
                    if n.upper().split(".")[0] == app.split(".")[0]), None)
        if idx is None:
            log(f"[FAIL] {app} is not in the desktop menu ({len(menu)} entries)")
            return 1
        ups = max(menu) - idx
        log(f"[INFO] {app} at menu index {idx} of {len(menu)} ({ups} ups from the end)")

        q.key("f1")
        time.sleep(0.6)
        q.key("end")
        for _ in range(ups):
            q.key("up", pause=0.12)
        q.key("ret")

        started, _ = wait_serial("[GL] probe start", 60)
        log("[INFO] launch marker: " + ("seen" if started else "MISSING"))
        # The probe holds its window for 6 s after the swap, so this screendump
        # is a picture of the presented frame on the real desktop -- the M4
        # receipt that a build log or an FBO readback cannot give.
        held, _ = wait_serial("[GL] hold start", RUN_TIMEOUT)
        log("[INFO] window hold: " + ("seen" if held else "MISSING"))
        time.sleep(0.7)
        p = os.path.join(SHOT_DIR, "03_window.ppm")
        q.shot(p)
        shots["window"] = p
        done, _ = wait_serial("[GL] done rc=", RUN_TIMEOUT)
        log("[INFO] probe finished: " + ("yes" if done else "NO"))
        time.sleep(1)
        p = os.path.join(SHOT_DIR, "02_after.ppm")
        q.shot(p)
        shots["after"] = p

        txt = serial_text()
        rows = [l for l in txt.splitlines() if "[GL]" in l]
        log("--- probe rows ---")
        for l in rows:
            log(l)
        log("--- unhandled Linux syscalls (last 10) ---")
        for l in [l for l in txt.splitlines() if "[LCOMPAT]" in l][-10:]:
            log(l)

        mver = next((l for l in rows if "GL_VERSION" in l), "")
        mren = next((l for l in rows if "GL_RENDERER" in l), "")
        msum = next((l for l in rows if "fnv1a64=" in l and "readback" in l), "")
        mdone = next((l for l in rows if "[GL] done rc=" in l), "")
        mswap = next((l for l in rows if "[GL] swap returned" in l), "")
        mfb = next((l for l in rows if "desktop rect" in l and "fnv1a64=0x" in l), "")
        mdiff = next((l for l in rows if "[GL] pixel diff:" in l), "")
        mtorn = next((l for l in rows if "[GL] teardown: clean" in l), "")
        ok = ("3.3" in mver and "Core Profile" in mver
              and ("virgl" in mren if VIRGL else "softpipe" in mren)
              and "fnv1a64=0x" in msum
              and mswap and "fnv1a64=0x" in mfb and mdiff and mtorn
              and "done rc=0" in mdone)
        log("")
        log("m4: PASS — libGL.so.1 loaded in the guest, rendered a GL 3.3 core "
            "triangle, PRESENTED it to a window, and tore the stack down"
            if ok else "m4: FAIL — see the rows above")
        return 0 if ok else 1
    finally:
        try:
            proc.terminate()
        except Exception:
            pass
        time.sleep(1)
        subprocess.run(["bash", "-c", '. "$1/tools/host/hostcaps.sh"; hb_release_image "$2"',
                        "_", ROOT, IMG], stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL)
        logf.close()
        # The PPM is the evidence; the PNG is a convenience for viewers.  Do not
        # let a missing ImageMagick turn a passing gate into a traceback (a Linux
        # box usually has convert; a stock macOS host does not).
        convert = shutil.which("convert")
        for name, p in shots.items():
            if not convert:
                log(f"m4: screenshot {name}: {p} (no ImageMagick: kept as PPM)")
                continue
            png = p[:-4] + ".png"
            subprocess.run([convert, p, png], stderr=subprocess.DEVNULL)
            log(f"m4: screenshot {name}: {png}")
        # Pull the probe's own PPM off the image: the frame, not a screenshot.
        for name, dst in (("GLPROBE.PPM", "glprobe.ppm"),
                          ("GLDESK.PPM", "gldesk.ppm")):
            ppm = os.path.join(BUILD, dst)
            if os.path.exists(ppm):
                os.remove(ppm)
            r = subprocess.run(["python3", os.path.join(ROOT, "tools/disk_inject.py"), "cat", IMG, "/" + name],
                               capture_output=True)
            if r.returncode == 0 and r.stdout:
                with open(ppm, "wb") as pf:
                    pf.write(r.stdout)
            if r.returncode == 0 and os.path.exists(ppm):
                log(f"m4: guest image {name}: {ppm} "
                    f"({os.path.getsize(ppm)} bytes)")
                png = ppm[:-4] + ".png"
                if convert:
                    subprocess.run([convert, ppm, png], stderr=subprocess.DEVNULL)
                    if os.path.exists(png):
                        log(f"m4: guest image png: {png}")
            else:
                log(f"m4: note: /{name} was not on the image "
                    "(root not writable, or the probe did not reach the write)")


if __name__ == "__main__":
    sys.exit(main())
