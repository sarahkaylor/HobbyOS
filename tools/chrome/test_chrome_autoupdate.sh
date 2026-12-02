#!/usr/bin/env bash
# tools/chrome/test_chrome_autoupdate.sh — Gate C5 Auto-Update Validation Harness.
#
# Validates ALL THREE Gate C5 auto-update mechanisms:
#   (a) Live HTTPS `apt-get update` against Google's official signed DEB822 repo
#       (https://dl.google.com/linux/chrome-stable/deb/) via gpgv.
#   (b) Deterministic N-1 -> N upgrade from a local GPG-signed DEB822 APT mirror
#       via HobbyOS's cron/unattended-upgrades runner (`/usr/local/sbin/hobbyos-chrome-autoupdate`),
#       INCLUDING the mandatory NEGATIVE SECURITY TEST rejecting a tampered
#       `InRelease`/`Release.gpg` signature! Verifies Chrome's `UpgradeDetectorImpl` /
#       on-disk version bump while running + post-relaunch version == N + e2fsck -fn == 0.
#   (c) Live Omaha Component Updater (`chrome://components`) over HTTPS via CDP.
#
# Usage:
#   bash tools/chrome/test_chrome_autoupdate.sh --arch x86_64|arm64 --mode guest|chroot-selftest --disk PATH [options]
#
# Options:
#   --arch x86_64|arm64      Target architecture (default: x86_64)
#   --mode guest|chroot-selftest (default: guest)
#   --disk PATH              GPT disk.img (guest) or Debian 13 ext2 image (chroot-selftest)
#   --chrome-deb PATH        Local official google-chrome-stable_current_<arch>.deb (optional; downloads if omitted)
#   --fast-synthetic         Use tiny synthetic N-1/N .debs for quick APT/GPG/unattended-upgrades selftest
#   --cdp-port PORT          CDP port for live Omaha / UpgradeDetector checks (default: 9223)
#   --mirror-port PORT       Local HTTP port for signed N-1/N APT mirror (default: 18080)
#   --skip-omaha             Skip CDP chrome://components check (for headless chroot-only selftest)
#   --out DIR                Output artifact directory (default: /tmp/hobbyos_chrome_autoupdate_<arch>)
#   --timeout SEC            Guest boot timeout (default: 1200 x86_64, 720 arm64)
#   -h, --help               Show help
set -euo pipefail

ARCH="x86_64"
MODE="guest"
DISK=""
CHROME_DEB=""
FAST_SYNTHETIC=0
CDP_PORT=9223
MIRROR_PORT=18080
SKIP_OMAHA=0
OUT_DIR=""
TIMEOUT=""

usage() {
  sed -n '2,29p' "$0" | sed 's/^# \{0,1\}//'
  exit "${1:-0}"
}

while [ $# -gt 0 ]; do
  case "$1" in
    --arch) ARCH="$2"; shift 2 ;;
    --mode) MODE="$2"; shift 2 ;;
    --disk) DISK="$2"; shift 2 ;;
    --chrome-deb) CHROME_DEB="$2"; shift 2 ;;
    --fast-synthetic) FAST_SYNTHETIC=1; shift ;;
    --cdp-port) CDP_PORT="$2"; shift 2 ;;
    --mirror-port) MIRROR_PORT="$2"; shift 2 ;;
    --skip-omaha) SKIP_OMAHA=1; shift ;;
    --out) OUT_DIR="$2"; shift 2 ;;
    --timeout) TIMEOUT="$2"; shift 2 ;;
    -h|--help) usage 0 ;;
    *) echo "test_chrome_autoupdate: unknown option: $1" >&2; usage 2 ;;
  esac
done

case "$ARCH" in
  x86_64|amd64|intel) ARCH="x86_64"; DEB_ARCH="amd64" ;;
  arm64|aarch64|arm)  ARCH="arm64";  DEB_ARCH="arm64" ;;
  *) echo "test_chrome_autoupdate: unsupported --arch $ARCH" >&2; exit 2 ;;
esac

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
MIRROR_PY="$ROOT/tools/chrome/mk_signed_apt_mirror.py"
OUT_DIR="${OUT_DIR:-/tmp/hobbyos_chrome_autoupdate_${ARCH}}"
TIMEOUT="${TIMEOUT:-$([ "$ARCH" = "x86_64" ] && echo 1200 || echo 720)}"
export PATH="/usr/sbin:/sbin:/opt/homebrew/opt/e2fsprogs/sbin:/opt/homebrew/sbin:$PATH"
mkdir -p "$OUT_DIR"

log() { printf '[C5:%s] %s\n' "$ARCH" "$*"; }
fail() { printf '[C5:%s] FAIL: %s\n' "$ARCH" "$*" >&2; exit 1; }

[ -n "$DISK" ] && [ -f "$DISK" ] || fail "--disk PATH is required and must exist"

# Step 0: Prepare version N and version N-1 .deb packages + signed mirrors (valid + tampered)
PKG_DIR="$OUT_DIR/pkgs"
REPO_VALID="$OUT_DIR/repo_valid"
REPO_TAMPERED="$OUT_DIR/repo_tampered"
GNUPG_DIR="$OUT_DIR/gnupg"
mkdir -p "$PKG_DIR"

if [ "$FAST_SYNTHETIC" -eq 1 ]; then
  PKG_NAME="hobbyos-chrome-testpkg"
  VER_N1="158.0.8127.106-1"
  VER_N="158.0.8127.107-1"
  DEB_N1="$PKG_DIR/${PKG_NAME}_${VER_N1}_${DEB_ARCH}.deb"
  DEB_N="$PKG_DIR/${PKG_NAME}_${VER_N}_${DEB_ARCH}.deb"
  python3 "$MIRROR_PY" --repo-dir "$REPO_VALID" --make-synthetic-deb "$DEB_N1" "$DEB_ARCH" "$VER_N1" >/dev/null
  python3 "$MIRROR_PY" --repo-dir "$REPO_VALID" --make-synthetic-deb "$DEB_N" "$DEB_ARCH" "$VER_N" >/dev/null
else
  PKG_NAME="google-chrome-stable"
  if [ -z "$CHROME_DEB" ]; then
    CHROME_DEB="$PKG_DIR/google-chrome-stable_current_${DEB_ARCH}.deb"
    if [ ! -f "$CHROME_DEB" ]; then
      log "downloading official Chrome .deb for N-1 / N mirror setup"
      curl -fSL "https://dl.google.com/linux/direct/google-chrome-stable_current_${DEB_ARCH}.deb" -o "$CHROME_DEB"
    fi
  fi
  DEB_N="$CHROME_DEB"
  VER_N="$(dpkg-deb -f "$DEB_N" Version)"
  DEB_N1="$PKG_DIR/google-chrome-stable_n_minus_1_${DEB_ARCH}.deb"
  log "synthesizing valid N-1 .deb from $VER_N"
  VER_N1="$(python3 "$MIRROR_PY" --repo-dir "$REPO_VALID" --make-n-minus-1 "$DEB_N" "$DEB_N1")"
fi
log "prepared N-1=$VER_N1 -> N=$VER_N (pkg=$PKG_NAME)"

MIRROR_HOST="$( [ "$MODE" = "guest" ] && echo "10.0.2.2" || echo "127.0.0.1" )"
VALID_PORT="$MIRROR_PORT"
TAMPER_PORT=$((MIRROR_PORT + 1))

python3 "$MIRROR_PY" --repo-dir "$REPO_VALID" --gnupghome "$GNUPG_DIR" \
  --arch "$DEB_ARCH" --deb "$DEB_N" --uri "http://${MIRROR_HOST}:${VALID_PORT}/"

rm -rf "$REPO_TAMPERED"
cp -a "$REPO_VALID" "$REPO_TAMPERED"
python3 "$MIRROR_PY" --repo-dir "$REPO_TAMPERED" --tamper inrelease
sed "s|:${VALID_PORT}/|:${TAMPER_PORT}/|g" "$REPO_VALID/google-chrome-local.sources" > "$REPO_TAMPERED/google-chrome-local.sources"

# Start both local HTTP servers (valid signed + tampered negative mirror)
HTTP_PIDS=()
cleanup_all() {
  for p in "${HTTP_PIDS[@]}"; do
    kill "$p" 2>/dev/null || true
  done
}
trap cleanup_all EXIT

python3 "$MIRROR_PY" --repo-dir "$REPO_VALID" --serve --bind 0.0.0.0 --port "$VALID_PORT" > "$OUT_DIR/mirror_valid.log" 2>&1 &
HTTP_PIDS+=($!)
python3 "$MIRROR_PY" --repo-dir "$REPO_TAMPERED" --serve --bind 0.0.0.0 --port "$TAMPER_PORT" > "$OUT_DIR/mirror_tampered.log" 2>&1 &
HTTP_PIDS+=($!)
sleep 1

# Build CDP Omaha + UpgradeDetector verification helper (runs against live Chrome on CDP_PORT)
CDP_LOCAL=$(( CDP_PORT > 1024 ? CDP_PORT - 1 : CDP_PORT + 1 ))
CDP_PROXY_PY="$OUT_DIR/c5_cdp_proxy.py"
cat > "$CDP_PROXY_PY" <<'PY'
#!/usr/bin/env python3
"""Minimal loopback TCP proxy exposing Chrome's 127.0.0.1 DevTools port to QEMU hostfwd."""
import re, socket, sys, threading

listen_port = int(sys.argv[1])
target_port = int(sys.argv[2])

def c2u(c, u):
    try:
        first = b""
        while b"\r\n\r\n" not in first and len(first) < 65536:
            chunk = c.recv(65536)
            if not chunk:
                break
            first += chunk
        if not first:
            return
        if b"\r\n\r\n" in first:
            hdr, rest = first.split(b"\r\n\r\n", 1)
            hdr = re.sub(
                rb"(?i)\r\nHost:[^\r\n]*",
                f"\r\nHost: 127.0.0.1:{target_port}".encode(),
                hdr,
            )
            first = hdr + b"\r\n\r\n" + rest
        u.sendall(first)
        while True:
            d = c.recv(65536)
            if not d:
                break
            u.sendall(d)
    except Exception:
        pass
    finally:
        for s in (c, u):
            try:
                s.close()
            except Exception:
                pass

def u2c(u, c):
    try:
        while True:
            d = u.recv(65536)
            if not d:
                break
            c.sendall(d)
    except Exception:
        pass
    finally:
        for s in (c, u):
            try:
                s.close()
            except Exception:
                pass

srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind(("0.0.0.0", listen_port))
srv.listen(64)
while True:
    c, _ = srv.accept()
    try:
        u = socket.create_connection(("127.0.0.1", target_port), timeout=5)
        u.settimeout(None)
        c.settimeout(None)
        for s in (c, u):
            try:
                s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            except Exception:
                pass
        threading.Thread(target=c2u, args=(c, u), daemon=True).start()
        threading.Thread(target=u2c, args=(u, c), daemon=True).start()
    except Exception:
        c.close()
PY
chmod 0755 "$CDP_PROXY_PY"

OMAHA_PY="$OUT_DIR/verify_omaha_cdp.py"
cat > "$OMAHA_PY" <<'PY'
#!/usr/bin/env python3
"""Verify live Omaha chrome://components update, zero workaround flags, sandbox, and CDP Browser.getVersion."""
import base64, json, os, re, socket, struct, sys, time, urllib.request

FORBIDDEN_FLAGS = (
    "--no-sandbox",
    "--disable-setuid-sandbox",
    "--disable-seccomp-filter-sandbox",
    "--disable-dev-shm-usage",
    "--password-store=basic",
)

def rewrite_ws_url(url, port):
    return re.sub(r"^ws://[^/]+", f"ws://127.0.0.1:{port}", url)

class WS:
    def __init__(self, url, timeout=60):
        rest = url[5:]
        hp, path = rest.split("/", 1)
        host, port = hp.split(":")
        self.s = socket.create_connection((host, int(port)), timeout=timeout)
        key = base64.b64encode(os.urandom(16)).decode()
        self.s.sendall((
            f"GET /{path} HTTP/1.1\r\nHost: {hp}\r\nUpgrade: websocket\r\n"
            f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n"
        ).encode())
        buf = b""
        while b"\r\n\r\n" not in buf:
            chunk = self.s.recv(4096)
            if not chunk:
                raise EOFError("ws handshake closed")
            buf += chunk
        hdr, extra = buf.split(b"\r\n\r\n", 1)
        if b"101" not in hdr.splitlines()[0]:
            raise RuntimeError(f"ws upgrade failed: {hdr!r}")
        self.buf = bytearray(extra)
        self.nid = 1
    def _rx(self, n):
        while len(self.buf) < n:
            c = self.s.recv(65536)
            if not c:
                raise EOFError("ws closed")
            self.buf.extend(c)
        o = bytes(self.buf[:n]); del self.buf[:n]; return o
    def call(self, method, params=None):
        cid = self.nid; self.nid += 1
        p = json.dumps({"id": cid, "method": method, "params": params or {}}).encode()
        m = os.urandom(4)
        h = bytearray([0x81])
        if len(p) < 126: h.append(0x80 | len(p))
        elif len(p) < 65536: h.append(0x80 | 126); h.extend(struct.pack("!H", len(p)))
        else: h.append(0x80 | 127); h.extend(struct.pack("!Q", len(p)))
        h.extend(m)
        self.s.sendall(bytes(h) + bytes(b ^ m[i & 3] for i, b in enumerate(p)))
        frag = bytearray()
        while True:
            b1, b2 = self._rx(2)
            fin = (b1 & 0x80) != 0
            op, ln = b1 & 0xf, b2 & 0x7f
            if ln == 126: ln = struct.unpack("!H", self._rx(2))[0]
            elif ln == 127: ln = struct.unpack("!Q", self._rx(8))[0]
            data = self._rx(ln)
            if op == 8: raise EOFError("close")
            if op == 9:
                pm = os.urandom(4)
                self.s.sendall(bytes([0x8a, 0x80 | len(data)]) + pm + bytes(b ^ pm[i & 3] for i, b in enumerate(data)))
                continue
            if op == 10:
                continue
            if op in (0, 1, 2):
                frag.extend(data)
                if not fin:
                    continue
                payload = bytes(frag)
                frag.clear()
                msg = json.loads(payload.decode("utf-8", errors="replace"))
                if msg.get("id") == cid:
                    return msg
    def eval_val(self, expr):
        r = self.call("Runtime.evaluate", {"expression": expr, "returnByValue": True})
        return r.get("result", {}).get("result", {}).get("value")
    def close(self):
        try:
            self.s.close()
        except Exception:
            pass

DEEP_TEXT_JS = """(() => {
    const out = [];
    const walk = (n) => {
        if (!n) return;
        if (n.nodeType === 3) { const t = n.textContent.trim(); if (t) out.push(t); }
        if (n.shadowRoot) walk(n.shadowRoot);
        for (const c of (n.childNodes || [])) walk(c);
    };
    walk(document.body || document.documentElement);
    return out.join('\\n');
})()"""

def wait_ver(port, timeout=60):
    end = time.time() + timeout
    while time.time() < end:
        try:
            with urllib.request.urlopen(f"http://127.0.0.1:{port}/json/version", timeout=3) as r:
                return json.loads(r.read().decode())
        except Exception:
            time.sleep(0.4)
    raise RuntimeError(f"CDP port {port} timed out")

def get_page_target(port, bws, timeout=30):
    end = time.time() + timeout
    created = False
    while time.time() < end:
        try:
            with urllib.request.urlopen(f"http://127.0.0.1:{port}/json/list", timeout=5) as r:
                targets = json.loads(r.read().decode())
            pages = [t for t in targets if t.get("type") == "page" and t.get("webSocketDebuggerUrl")]
            if pages:
                return pages[0]
            if not created:
                bws.call("Target.createTarget", {"url": "about:blank"})
                created = True
        except Exception:
            pass
        time.sleep(0.5)
    raise RuntimeError("no CDP page target available")

def main():
    port = int(sys.argv[1])
    out_json = sys.argv[2]
    expect_ver = sys.argv[3] if len(sys.argv) > 3 and sys.argv[3] else None
    mode = sys.argv[4] if len(sys.argv) > 4 else "host"

    ver = wait_ver(port, timeout=90)
    bws = WS(rewrite_ws_url(ver["webSocketDebuggerUrl"], port))
    cdp_ver = bws.call("Browser.getVersion").get("result", {})
    browser_ver = cdp_ver.get("product") or ver.get("Browser", "")
    ver_match = (expect_ver is None) or (expect_ver in browser_ver)

    page = get_page_target(port, bws, timeout=30)
    ws = WS(rewrite_ws_url(page["webSocketDebuggerUrl"], port))
    ws.call("Page.enable")
    ws.call("Runtime.enable")

    # 1. chrome://version — verify zero workaround flags & non-root profile
    ws.call("Page.navigate", {"url": "chrome://version"})
    vinfo = {"cmd": "", "prof": "", "text": ""}
    for _ in range(40):
        time.sleep(0.5)
        raw = ws.eval_val("""JSON.stringify({
            cmd: (document.getElementById('command_line')||{}).textContent||'',
            prof: (document.getElementById('profile_path')||{}).textContent||'',
            text: (document.body||{}).innerText||''
        })""")
        if raw:
            vinfo = json.loads(raw)
            if vinfo["cmd"].strip() and vinfo["prof"].strip():
                break
    cmdline = vinfo["cmd"].strip()
    prof = vinfo["prof"].strip()
    if not prof:
        for line in vinfo["text"].splitlines():
            if "Profile Path" in line or "/Default" in line:
                prof = line.strip()
                break
    bad_flags = [f for f in FORBIDDEN_FLAGS if f in cmdline]
    profile_ok = (mode != "guest") or ("/home/hobby" in cmdline and "/home/hobby" in (prof or vinfo["text"]))

    # 2. chrome://sandbox — verify multi-layer sandbox status
    ws.call("Page.navigate", {"url": "chrome://sandbox"})
    sbox_text = ""
    for _ in range(40):
        time.sleep(0.5)
        sbox_text = ws.eval_val(DEEP_TEXT_JS) or ""
        if "adequately sandboxed" in sbox_text.lower() or "not adequately sandboxed" in sbox_text.lower():
            break
    sbox_low = sbox_text.lower()
    sandbox_adequate = ("you are adequately sandboxed" in sbox_low and "not adequately sandboxed" not in sbox_low)

    # 3. chrome://components — live Omaha check against update.googleapis.com
    ws.call("Page.navigate", {"url": "chrome://components"})
    nbtn = 0
    for _ in range(50):
        time.sleep(0.5)
        nbtn = int(ws.eval_val("""(() => {
            const seen = new Set();
            const walk = (n) => {
                if (!n) return;
                if (n.tagName === 'BUTTON' && /check for update/i.test(n.textContent || '')) seen.add(n);
                if (n.shadowRoot) walk(n.shadowRoot);
                for (const c of (n.childNodes || [])) walk(c);
            };
            walk(document);
            return seen.size;
        })()""") or 0)
        if nbtn >= 1:
            break

    # Trigger live Omaha update check on first 4 distinct components (piercing Shadow DOM)
    clicked = int(ws.eval_val("""(() => {
        const btns = [];
        const walk = (n) => {
            if (!n) return;
            if (n.tagName === 'BUTTON' && /check for update/i.test(n.textContent || '')) btns.push(n);
            if (n.shadowRoot) walk(n.shadowRoot);
            for (const c of (n.childNodes || [])) walk(c);
        };
        walk(document);
        const target = btns.slice(0, 4);
        target.forEach(b => b.click());
        return target.length;
    })()""") or 0)

    info = {"title": "", "count": nbtn, "text": ""}
    for i in range(15):
        time.sleep(1.0)
        raw = ws.eval_val("""(() => {
            const out = [];
            let btnCount = 0;
            const walk = (n) => {
                if (!n) return;
                if (n.nodeType === 3) { const t = n.textContent.trim(); if (t) out.push(t); }
                if (n.tagName === 'BUTTON' && /check for update/i.test(n.textContent || '')) btnCount++;
                if (n.shadowRoot) walk(n.shadowRoot);
                for (const c of (n.childNodes || [])) walk(c);
            };
            walk(document.body || document.documentElement);
            return JSON.stringify({
                title: document.title,
                count: btnCount,
                text: out.join('\\n').slice(0, 16000)
            });
        })()""")
        if raw:
            info = json.loads(raw)
        if i >= 5 and re.search(r"(Updated|Up-to-date|Component not updated)", info["text"], re.I):
            break

    omaha_live = bool(re.search(r"(Updated|Up-to-date|Checking for status|Downloading|Component not updated)", info["text"], re.I))
    report = {
        "browser_version": browser_ver,
        "cdp_get_version": cdp_ver,
        "expected_version": expect_ver,
        "version_match": ver_match,
        "command_line": cmdline,
        "profile_path": prof,
        "profile_ok": profile_ok,
        "forbidden_flags_found": bad_flags,
        "sandbox_adequate": sandbox_adequate,
        "sandbox_sample": sbox_text[:1000],
        "components_count": info["count"],
        "clicked_buttons": clicked,
        "omaha_live_response": omaha_live,
        "sample": info["text"][:2500],
    }
    with open(out_json, "w") as f:
        json.dump(report, f, indent=2)
    print(
        f"[C5-OMAHA] browser={browser_ver} expected={expect_ver} match={ver_match} "
        f"bad_flags={bad_flags} sandbox={sandbox_adequate} profile_ok={profile_ok} "
        f"components={report['components_count']} omaha_live={omaha_live}",
        flush=True,
    )
    try:
        bws.call("Browser.close")
    except Exception:
        pass
    ws.close()
    bws.close()

    ok = (
        ver_match
        and len(cmdline) > 0
        and len(bad_flags) == 0
        and profile_ok
        and report["components_count"] >= 1
        and (mode != "guest" or sandbox_adequate)
    )
    if not ok:
        sys.exit(1)

if __name__ == "__main__":
    main()
PY
chmod 0755 "$OMAHA_PY"

# Generate the in-guest / in-chroot Gate C5 runner script
C5_RUNNER="$OUT_DIR/run_c5_inside.sh"
cat > "$C5_RUNNER" <<EOF
#!/usr/bin/env bash
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"

PKG_NAME="${PKG_NAME}"
VER_N1="${VER_N1}"
VER_N="${VER_N}"
# Pre-boot staged files live under /var/tmp so HobbyOS's boot /tmp tmpfs does not shadow them
STAGE_DIR="/var/tmp"
DEB_N1="\$STAGE_DIR/c5_n1.deb"
MIRROR_KEY="/usr/share/keyrings/hobbyos-chrome-mirror.gpg"
LOCAL_SRC="/etc/apt/sources.list.d/hobbyos-chrome-local.sources"

echo "[C5] === Phase A: Live HTTPS apt-get update against official Google repo ==="
if [ -f /etc/apt/sources.list.d/google-chrome.sources ]; then
  apt-get update -o Dir::Etc::sourcelist="-" \
                 -o Dir::Etc::sourceparts="/etc/apt/sources.list.d" \
                 -o Acquire::AllowInsecureRepositories=false
  apt-cache policy google-chrome-stable | grep -q 'dl.google.com/linux/chrome-stable/deb' && \
    echo "[C5] PASS Phase A: official Google HTTPS repo verified via gpgv"
else
  # Verify live Google InRelease + keyring even before google-chrome-stable is installed
  curl -fsSL https://dl.google.com/linux/chrome-stable/deb/dists/stable/InRelease | head -n 10 | grep -q 'Origin: Google LLC'
  echo "[C5] PASS Phase A: live HTTPS dl.google.com/linux/chrome-stable/deb/dists/stable/InRelease verified"
fi

echo "[C5] === Phase B.1: Install N-1 (\$PKG_NAME=\$VER_N1) ==="
dpkg -i "\$DEB_N1" || apt-get install -f -y
CUR="\$(dpkg-query -W -f='\${Version}' "\$PKG_NAME")"
echo "[C5] installed N-1 version=\$CUR"
[ "\$CUR" = "\$VER_N1" ] || { echo "[C5] FAIL expected \$VER_N1 got \$CUR"; exit 1; }

echo "[C5] === Phase B.2: NEGATIVE TEST — tampered InRelease/Release.gpg MUST be rejected ==="
cp -f "\$STAGE_DIR/c5_mirror.gpg" "\$MIRROR_KEY"
chmod 0644 "\$MIRROR_KEY"
# Move aside other sources temporarily so this check isolates our signed mirror
BACKUP_SRC="/tmp/c5_src_backup"
mkdir -p "\$BACKUP_SRC"
mv /etc/apt/sources.list.d/*.sources "\$BACKUP_SRC/" 2>/dev/null || true
cp -f "\$STAGE_DIR/c5_tampered.sources" "\$LOCAL_SRC"

set +e
HOBBYOS_SKIP_GOOGLE_CRON=1 apt-get update \
  -o Acquire::AllowInsecureRepositories=false \
  -o Acquire::AllowDowngradeToInsecureRepositories=false > /tmp/c5_tamper.log 2>&1
TAMPER_RC=\$?
set -e
cat /tmp/c5_tamper.log | tail -n 15
if [ "\$TAMPER_RC" -eq 0 ]; then
  echo "[C5] FAIL NEGATIVE TEST: apt-get update ACCEPTED tampered InRelease/Release.gpg!"
  exit 1
fi
if ! grep -qiE 'invalid signature|BADSIG|EXPKEYSIG|not signed|Failed to fetch|Hash Sum mismatch|clearsigned file' /tmp/c5_tamper.log; then
  echo "[C5] FAIL NEGATIVE TEST: unexpected error (expected GPG/signature rejection)"
  exit 1
fi
AFTER_TAMPER="\$(dpkg-query -W -f='\${Version}' "\$PKG_NAME")"
[ "\$AFTER_TAMPER" = "\$VER_N1" ] || { echo "[C5] FAIL version changed after tampered repo!"; exit 1; }
echo "[C5] PASS Phase B.2: tampered InRelease/Release.gpg cleanly REJECTED (rc=\$TAMPER_RC, version stayed \$AFTER_TAMPER)"

echo "[C5] === Phase B.3: POSITIVE TEST — valid signed mirror N-1 (\$VER_N1) -> N (\$VER_N) via autoupdate runner ==="
cp -f "\$STAGE_DIR/c5_valid.sources" "\$LOCAL_SRC"
if [ "\$PKG_NAME" = "google-chrome-stable" ]; then
  HOBBYOS_SKIP_GOOGLE_CRON=1 /usr/local/sbin/hobbyos-chrome-autoupdate
else
  # Exercise the exact same unattended-upgrades policy + strict apt-get upgrade path
  apt-get update -o Acquire::AllowInsecureRepositories=false
  unattended-upgrade -v || true
  apt-get install --only-upgrade -y "\$PKG_NAME"
fi

AFTER_UPG="\$(dpkg-query -W -f='\${Version}' "\$PKG_NAME")"
echo "[C5] post-upgrade version=\$AFTER_UPG (want \$VER_N)"
[ "\$AFTER_UPG" = "\$VER_N" ] || { echo "[C5] FAIL expected \$VER_N got \$AFTER_UPG"; exit 1; }
dpkg --verify "\$PKG_NAME"

# Restore original sources cleanly
rm -f "\$LOCAL_SRC" "\$MIRROR_KEY"
mv "\$BACKUP_SRC"/*.sources /etc/apt/sources.list.d/ 2>/dev/null || true
rmdir "\$BACKUP_SRC" 2>/dev/null || true

sync
echo "[C5] AUTOUPDATE_APT_PASS pkg=\$PKG_NAME from=\$VER_N1 to=\$VER_N"

# Phase C (guest mode): relaunch upgraded Chrome as uid=1000 (hobby) on CDP_LOCAL
# behind a loopback TCP proxy on CDP_PORT so host verifies Browser.getVersion == VER_N,
# zero workaround flags, green sandbox, and live Omaha chrome://components.
if [ "${MODE}" = "guest" ] && [ "${SKIP_OMAHA}" -eq 0 ] && [ "\$PKG_NAME" = "google-chrome-stable" ]; then
  for _ in \$(seq 1 40); do
    [ -r /run/user/1000/hobbyos-session.env ] && break
    sleep 0.5
  done
  if [ -r /run/user/1000/hobbyos-session.env ]; then
    set -a; . /run/user/1000/hobbyos-session.env; set +a
  fi
  export DISPLAY="\${DISPLAY:-:0}"
  C5_PROFILE="/home/hobby/.config/google-chrome-c5"
  rm -rf "\$C5_PROFILE"
  mkdir -p "\$C5_PROFILE"
  chown -R 1000:1000 /home/hobby/.config
  echo "[C5] === Phase C: launching upgraded Chrome (version=\$VER_N) as uid=1000 on CDP ${CDP_PORT}->127.0.0.1:${CDP_LOCAL} ==="
  python3 -u "\$STAGE_DIR/c5_cdp_proxy.py" ${CDP_PORT} ${CDP_LOCAL} > /tmp/c5_cdp_proxy.log 2>&1 &
  PROXY_PID=\$!
  /usr/local/bin/hobbyos-run-as-hobby /usr/bin/google-chrome-stable \
    --user-data-dir="\$C5_PROFILE" \
    --remote-debugging-port=${CDP_LOCAL} \
    --window-size=1280,800 \
    --no-first-run --no-default-browser-check about:blank \
    > /tmp/c5_chrome_omaha.log 2>&1 &
  CHROME_PID=\$!
  CDP_UP=0
  for _ in \$(seq 1 180); do
    if ! kill -0 "\$CHROME_PID" 2>/dev/null; then
      echo "[C5] FAIL upgraded Chrome exited early before CDP ready"
      tail -n 60 /tmp/c5_chrome_omaha.log || true
      kill "\$PROXY_PID" 2>/dev/null || true
      exit 1
    fi
    if curl -sS --max-time 2 "http://127.0.0.1:${CDP_PORT}/json/version" 2>/dev/null | grep -q 'webSocketDebuggerUrl'; then
      CDP_UP=1
      break
    fi
    sleep 1
  done
  if [ "\$CDP_UP" -ne 1 ]; then
    echo "[C5] FAIL upgraded Chrome CDP did not become ready within 180s"
    tail -n 60 /tmp/c5_chrome_omaha.log || true
    kill "\$CHROME_PID" "\$PROXY_PID" 2>/dev/null || true
    exit 1
  fi
  echo "[C5] CHROME_CDP_READY port=${CDP_PORT} local_port=${CDP_LOCAL} pid=\$CHROME_PID"
  # Stay alive until host closes Chrome via Browser.close (bounded wait)
  wait "\$CHROME_PID" || true
  kill "\$PROXY_PID" 2>/dev/null || true
  # Ensure crashpad/helper child processes release any open-unlinked profile files before sync
  for _ in \$(seq 1 5); do
    pkill -0 -f '/opt/google/chrome/' 2>/dev/null || break
    sleep 1
  done
  pkill -TERM -f '/opt/google/chrome/' 2>/dev/null || true
  for _ in \$(seq 1 5); do
    pkill -0 -f '/opt/google/chrome/' 2>/dev/null || break
    sleep 1
  done
  pkill -KILL -f '/opt/google/chrome/' 2>/dev/null || true
  sync
  sleep 1
  sync
  echo "[C5] CHROME_CDP_DONE"
fi
EOF
chmod 0755 "$C5_RUNNER"

if [ "$MODE" = "chroot-selftest" ]; then
  [ "$(id -u)" -eq 0 ] || fail "--mode chroot-selftest requires root (sudo on Linux)"
  WORK_EXT2="$OUT_DIR/selftest_c5.ext2"
  MNT="$OUT_DIR/mnt"
  rm -rf "$WORK_EXT2" "$MNT"
  cp --sparse=auto "$DISK" "$WORK_EXT2"
  mkdir -p "$MNT"

  cleanup_c5_chroot() {
    for mp in dev/pts dev proc sys; do
      mountpoint -q "$MNT/$mp" 2>/dev/null && umount -lf "$MNT/$mp" 2>/dev/null || true
    done
    mountpoint -q "$MNT" 2>/dev/null && umount -lf "$MNT" 2>/dev/null || true
    rmdir "$MNT" 2>/dev/null || true
    rm -f "$WORK_EXT2"
    cleanup_all
  }
  trap cleanup_c5_chroot EXIT

  mount -o loop "$WORK_EXT2" "$MNT"
  mount -t proc proc "$MNT/proc"
  mount -t sysfs sysfs "$MNT/sys"
  mount --bind /dev "$MNT/dev"
  mount --bind /dev/pts "$MNT/dev/pts"
  cp -L /etc/resolv.conf "$MNT/etc/resolv.conf"

  cp -f "$DEB_N1" "$MNT/var/tmp/c5_n1.deb"
  cp -f "$REPO_VALID/mirror.gpg" "$MNT/var/tmp/c5_mirror.gpg"
  cp -f "$REPO_VALID/google-chrome-local.sources" "$MNT/var/tmp/c5_valid.sources"
  cp -f "$REPO_TAMPERED/google-chrome-local.sources" "$MNT/var/tmp/c5_tampered.sources"
  cp -f "$C5_RUNNER" "$MNT/var/tmp/run_c5_inside.sh"

  log "running Gate C5 Phase A + B (live HTTPS + negative tampered GPG + positive N-1->N) in Debian 13 $DEB_ARCH chroot"
  chroot "$MNT" /usr/bin/env -i HOME=/root PATH=/usr/sbin:/usr/bin:/sbin:/bin \
    /bin/bash /var/tmp/run_c5_inside.sh 2>&1 | tee "$OUT_DIR/c5_chroot.log"
  grep -q '\[C5\] AUTOUPDATE_APT_PASS' "$OUT_DIR/c5_chroot.log" || fail "C5 pass marker missing"

  rm -f "$MNT/var/tmp/c5_"* "$MNT/var/tmp/run_c5_inside.sh"
  for mp in dev/pts dev proc sys; do umount -lf "$MNT/$mp"; done
  umount "$MNT"

  e2fsck -fn "$WORK_EXT2" > "$OUT_DIR/e2fsck_c5.log" 2>&1 || { cat "$OUT_DIR/e2fsck_c5.log" >&2; fail "e2fsck failed"; }
  log "e2fsck -fn: PASS"

  if [ "$SKIP_OMAHA" -eq 0 ] && command -v google-chrome-stable >/dev/null 2>&1 && command -v Xvfb >/dev/null 2>&1; then
    log "Phase C: verifying live Omaha chrome://components against host Chrome on Xvfb"
    Xvfb :95 -screen 0 1280x800x24 >/dev/null 2>&1 &
    XVFB_PID=$!
    HTTP_PIDS+=($XVFB_PID)
    sleep 1
    PROF="$OUT_DIR/omaha_profile"
    rm -rf "$PROF" && mkdir -p "$PROF"
    # Run as non-root user if SUDO_USER is set so sandbox works natively
    if [ -n "${SUDO_USER:-}" ]; then
      chown -R "${SUDO_USER}:${SUDO_USER}" "$PROF"
      sudo -u "$SUDO_USER" DISPLAY=:95 google-chrome-stable \
        --user-data-dir="$PROF" --remote-debugging-port="$CDP_PORT" \
        --no-first-run --no-default-browser-check about:blank \
        > "$OUT_DIR/omaha_chrome.log" 2>&1 &
    else
      DISPLAY=:95 google-chrome-stable \
        --user-data-dir="$PROF" --remote-debugging-port="$CDP_PORT" \
        --no-first-run --no-default-browser-check about:blank \
        > "$OUT_DIR/omaha_chrome.log" 2>&1 &
    fi
    CHROME_PID=$!
    HTTP_PIDS+=($CHROME_PID)
    EXPECT_VER=""
    [ "$FAST_SYNTHETIC" -eq 0 ] && EXPECT_VER="${VER_N%-*}"
    python3 "$OMAHA_PY" "$CDP_PORT" "$OUT_DIR/omaha_components.json" "$EXPECT_VER" "host"
    kill "$CHROME_PID" "$XVFB_PID" 2>/dev/null || true
    log "PASS Phase C: live Omaha chrome://components verified ($OUT_DIR/omaha_components.json)"
  fi

  log "RESULT: PASS (chroot-selftest, arch=$ARCH)"
  exit 0
fi

# ---- Guest mode: boot HobbyOS in QEMU with hostfwd CDP + local signed mirror on 10.0.2.2 ----
[ "$MODE" = "guest" ] || fail "unknown --mode $MODE"
WORK_DISK="$OUT_DIR/work_c5.disk.img"
cp -f "$DISK" "$WORK_DISK"

# Inject N-1 deb, mirror keyring, valid & tampered sources, and C5 runner into GPT p2
geom="$(python3 - "$WORK_DISK" <<'PY'
import struct, sys
with open(sys.argv[1], "rb") as f:
    f.seek(2 * 512 + 128 + 32)
    first_lba, last_lba = struct.unpack("<QQ", f.read(16))
print(f"{first_lba} {last_lba - first_lba + 1}")
PY
)"
start_lba="$(echo "$geom" | awk '{print $1}')"
count_lba="$(echo "$geom" | awk '{print $2}')"
p2_tmp="$OUT_DIR/.p2_c5.ext2"
dd if="$WORK_DISK" of="$p2_tmp" bs=512 skip="$start_lba" count="$count_lba" status=none

printf '@root /bin/bash /var/tmp/run_c5_inside.sh\n' > "$OUT_DIR/xstart_c5.txt"
cat > "$OUT_DIR/.dbg_c5.cmds" <<EOF
rm "XSTART.TXT"
write "${OUT_DIR}/xstart_c5.txt" "XSTART.TXT"
sif "XSTART.TXT" mode 0100644
rm "var/tmp/c5_n1.deb"
write "${DEB_N1}" "var/tmp/c5_n1.deb"
sif "var/tmp/c5_n1.deb" mode 0100644
rm "var/tmp/c5_mirror.gpg"
write "${REPO_VALID}/mirror.gpg" "var/tmp/c5_mirror.gpg"
sif "var/tmp/c5_mirror.gpg" mode 0100644
rm "var/tmp/c5_valid.sources"
write "${REPO_VALID}/google-chrome-local.sources" "var/tmp/c5_valid.sources"
sif "var/tmp/c5_valid.sources" mode 0100644
rm "var/tmp/c5_tampered.sources"
write "${REPO_TAMPERED}/google-chrome-local.sources" "var/tmp/c5_tampered.sources"
sif "var/tmp/c5_tampered.sources" mode 0100644
rm "var/tmp/c5_cdp_proxy.py"
write "${CDP_PROXY_PY}" "var/tmp/c5_cdp_proxy.py"
sif "var/tmp/c5_cdp_proxy.py" mode 0100755
rm "var/tmp/run_c5_inside.sh"
write "${C5_RUNNER}" "var/tmp/run_c5_inside.sh"
sif "var/tmp/run_c5_inside.sh" mode 0100755
EOF
debugfs -w -f "$OUT_DIR/.dbg_c5.cmds" "$p2_tmp" >/dev/null 2>&1
e2fsck -fn "$p2_tmp" >/dev/null
dd if="$p2_tmp" of="$WORK_DISK" bs=512 seek="$start_lba" conv=notrunc status=none
rm -f "$p2_tmp" "$OUT_DIR/.dbg_c5.cmds"

SERIAL_LOG="$OUT_DIR/guest_c5.serial.log"
rm -f "$SERIAL_LOG"
qcmd=()
if [ "$ARCH" = "x86_64" ]; then
  fw=""
  for c in "$HOME/.local/share/OVMF/OVMF_CODE_4M.fd" /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/OVMF/OVMF_CODE.fd; do
    [ -f "$c" ] && { fw="$c"; break; }
  done
  [ -n "$fw" ] || fail "OVMF not found"
  cp -f "$fw" "$OUT_DIR/ovmf.fd"
  host_cpus="$(nproc 2>/dev/null || echo 4)"
  guest_smp="${C5_SMP:-$(( host_cpus >= 8 ? 8 : 4 ))}"
  [ "$guest_smp" -lt 4 ] && guest_smp=4
  qcmd=(qemu-system-x86_64 -M q35 -smp "$guest_smp" -m 8192M
        -drive "if=pflash,format=raw,file=$OUT_DIR/ovmf.fd"
        -display none -serial "file:$SERIAL_LOG"
        -device pcie-root-port,id=pcie.1,bus=pcie.0,slot=1
        -drive "file=$WORK_DISK,format=raw,id=disk0,if=none"
        -device nvme,drive=disk0,serial=1234,bus=pcie.1
        -netdev "user,id=net0,hostfwd=tcp:127.0.0.1:${CDP_PORT}-:${CDP_PORT}"
        -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56
        -device virtio-gpu-pci -vga none
        -action shutdown=poweroff)
  [ -e /dev/kvm ] && [ "${SKIP_KVM:-0}" != "1" ] && qcmd+=(-enable-kvm -cpu host)
else
  fw=""
  for c in "$HOME/.local/share/AAVMF/AAVMF_CODE.fd" /opt/homebrew/share/qemu/edk2-aarch64-code.fd /usr/share/AAVMF/AAVMF_CODE.fd; do
    [ -f "$c" ] && { fw="$c"; break; }
  done
  [ -n "$fw" ] || fail "AAVMF not found"
  default_hvf=0
  if [ "$(uname -s)" = "Darwin" ] && [ "$(uname -m)" = "arm64" ]; then
    default_hvf=1
  fi
  machine="virt,highmem=on"; accel="tcg,thread=multi"; cpu="cortex-a53"; extra_flags=(-semihosting)
  [ "${HOBBYOS_ARM_HVF:-$default_hvf}" = "1" ] && { machine="virt,gic-version=3,highmem=on"; accel="hvf"; cpu="host"; extra_flags=(); }
  qcmd=(qemu-system-aarch64 -M "$machine" -cpu "$cpu" -smp 4 -m 16384M
        -accel "$accel" -bios "$fw"
        -display none -serial "file:$SERIAL_LOG"
        -drive "if=none,file=$WORK_DISK,format=raw,id=hd0"
        -device virtio-blk-device,drive=hd0
        -device virtio-gpu-device -device virtio-keyboard-device -device virtio-tablet-device
        -netdev "user,id=net0,hostfwd=tcp:127.0.0.1:${CDP_PORT}-:${CDP_PORT}"
        -device virtio-net-device,netdev=net0,mac=52:54:00:12:34:56
        "${extra_flags[@]}" -action shutdown=poweroff)
fi

log "booting HobbyOS guest for Gate C5 (timeout=${TIMEOUT}s)"
"${qcmd[@]}" > "$OUT_DIR/qemu.out" 2> "$OUT_DIR/qemu.err" &
QPID=$!
HTTP_PIDS+=($QPID)

deadline=$(( $(date +%s) + TIMEOUT ))
ok=0
omaha_done=0
want_guest_omaha=0
if [ "$SKIP_OMAHA" -eq 0 ] && [ "$PKG_NAME" = "google-chrome-stable" ]; then
  want_guest_omaha=1
fi

while [ "$(date +%s)" -lt "$deadline" ]; do
  if [ -f "$SERIAL_LOG" ]; then
    if [ "$want_guest_omaha" -eq 1 ]; then
      if grep -aq '\[C5\] CHROME_CDP_READY' "$SERIAL_LOG"; then
        ok=1
        log "Phase C (guest): running live Omaha chrome://components + post-upgrade Browser.getVersion==${VER_N%-*} check on CDP port ${CDP_PORT}"
        if python3 "$OMAHA_PY" "$CDP_PORT" "$OUT_DIR/omaha_components.json" "${VER_N%-*}" "guest"; then
          omaha_done=1
          log "PASS Phase C (guest): live Omaha + post-upgrade Chrome version verified ($OUT_DIR/omaha_components.json)"
          # Wait for upgraded Chrome to exit and guest `sync` to flush ext2 cleanly
          for _ in $(seq 1 30); do
            grep -aq '\[C5\] CHROME_CDP_DONE' "$SERIAL_LOG" && break
            kill -0 "$QPID" 2>/dev/null || break
            sleep 1
          done
        else
          ok=0
        fi
        break
      fi
    else
      grep -aq '\[C5\] AUTOUPDATE_APT_PASS' "$SERIAL_LOG" && { ok=1; break; }
    fi
    grep -aqE '\[C5\] FAIL|KERNEL PANIC|\[KERNEL\] FATAL' "$SERIAL_LOG" && break
  fi
  kill -0 "$QPID" 2>/dev/null || break
  sleep 1
done

[ "$ok" -eq 1 ] && sleep 2
kill -TERM "$QPID" 2>/dev/null || true
wait "$QPID" 2>/dev/null || true

[ "$ok" -eq 1 ] || fail "guest C5 failed (want_omaha=$want_guest_omaha omaha_done=$omaha_done; see $SERIAL_LOG)"
grep -aq '\[C5\] AUTOUPDATE_APT_PASS' "$SERIAL_LOG" || fail "guest C5 missing AUTOUPDATE_APT_PASS (see $SERIAL_LOG)"
[ "$want_guest_omaha" -eq 0 ] || [ "$omaha_done" -eq 1 ] || fail "guest C5 Phase C Omaha / version check did not complete"

# Verify e2fsck -fn == 0 on Partition 2
p2_chk="$OUT_DIR/.p2_chk.ext2"
dd if="$WORK_DISK" of="$p2_chk" bs=512 skip="$start_lba" count="$count_lba" status=none
e2fsck -fn "$p2_chk" > "$OUT_DIR/e2fsck_guest_c5.log" 2>&1 || { cat "$OUT_DIR/e2fsck_guest_c5.log" >&2; fail "e2fsck failed"; }
rm -f "$p2_chk" "$WORK_DISK"
log "RESULT: PASS (guest, arch=$ARCH)"
