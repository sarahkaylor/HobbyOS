#!/usr/bin/env bash
# tools/steam/test_steam_login.sh — Wave 3 Live Steam Bootstrapper, Updater & Login E2E Harness.
#
# Boots HobbyOS x86_64 KVM (IceWM + XHOBBY.BIN) with Debian 13 multiarch Steam
# rootfs, ensures official steam-launcher is installed, launches unmodified
# /usr/bin/steam as uid=1000 (hobby), monitors progress every 10s, enforces a
# strict 30s zero-progress stall cutoff, captures QMP screendump PNGs, and
# dumps kernel/Steam diagnostics on pass or failure.
#
# Usage:
#   bash tools/steam/test_steam_login.sh --disk PATH [options]
#
# Options:
#   --disk PATH            Bootable HobbyOS GPT disk.img
#   --deb PATH_OR_URL      Steam .deb URL or local file if not yet installed
#   --out DIR              Output artifact directory (default: /var/tmp/steam-x64-e2e/run)
#   --ram-mb N             Guest RAM in MiB (default: 8192)
#   --smp N                Guest vCPUs (default: 4)
#   --timeout SEC          Total QEMU runtime budget in seconds (default: 480)
#   --stall-sec N          Zero-progress stall timeout in seconds (default: 30)
#   --force-steamrt64      Set STEAM_FORCE_CLIENT=steamrt64 instead of default client
#   --keep-disk            Preserve work.disk.img after run
#   -h, --help             Show this help
set -euo pipefail

DISK=""
DEB_SRC="https://cdn.fastly.steamstatic.com/client/installer/steam.deb"
OUT_DIR="/var/tmp/steam-x64-e2e/run"
RAM_MB=8192
SMP=4
TIMEOUT=480
STALL_SEC=30
FORCE_STEAMRT64=0
KEEP_DISK=0

usage() {
  sed -n '2,23p' "$0" | sed 's/^# \{0,1\}//'
  exit "${1:-0}"
}

while [ $# -gt 0 ]; do
  case "$1" in
    --disk) DISK="$2"; shift 2 ;;
    --deb) DEB_SRC="$2"; shift 2 ;;
    --out) OUT_DIR="$2"; shift 2 ;;
    --ram-mb) RAM_MB="$2"; shift 2 ;;
    --smp) SMP="$2"; shift 2 ;;
    --timeout) TIMEOUT="$2"; shift 2 ;;
    --stall-sec) STALL_SEC="$2"; shift 2 ;;
    --force-steamrt64) FORCE_STEAMRT64=1; shift ;;
    --keep-disk) KEEP_DISK=1; shift ;;
    -h|--help) usage 0 ;;
    *) echo "test_steam_login: unknown option: $1" >&2; usage 2 ;;
  esac
done

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
export PATH="/usr/sbin:/sbin:/opt/homebrew/opt/e2fsprogs/sbin:/opt/homebrew/sbin:$PATH"
mkdir -p "$OUT_DIR"

log() { printf '[S2] %s\n' "$*"; }
fail() { printf '[S2] FAIL: %s\n' "$*" >&2; exit 1; }

[ -n "$DISK" ] && [ -f "$DISK" ] || fail "--disk PATH is required and must exist"

WORK_DISK="$OUT_DIR/work.disk.img"
cp --sparse=always -f "$DISK" "$WORK_DISK"
trap '[ "$KEEP_DISK" -eq 1 ] || rm -f "$WORK_DISK"' EXIT

DEB_GUEST_ARG="$DEB_SRC"
if [ -f "$DEB_SRC" ]; then
  DEB_GUEST_ARG="/var/tmp/staged_steam.deb"
fi

RUNNER_SH="$OUT_DIR/hobbyos-s2-run.sh"
cat > "$RUNNER_SH" <<EOF
#!/usr/bin/env bash
set -uo pipefail
export DEBIAN_FRONTEND=noninteractive
export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
export DISPLAY="\${DISPLAY:-:0}"

echo "[S2] guest runner started (uid=\$(id -u))"

# Wait for session env from hobbyos-session-services.sh so DISPLAY=:0 and IceWM are ready
for i in \$(seq 1 40); do
  [ -r /run/user/1000/hobbyos-session.env ] && break
  sleep 0.5
done
if [ -r /run/user/1000/hobbyos-session.env ]; then
  set -a
  . /run/user/1000/hobbyos-session.env
  set +a
fi

if ! dpkg-query -W steam-launcher >/dev/null 2>&1; then
  DEB_FILE="/tmp/steam_latest.deb"
  if [ -f "${DEB_GUEST_ARG}" ]; then
    echo "[S2] installing staged steam.deb: ${DEB_GUEST_ARG}"
    cp -f "${DEB_GUEST_ARG}" "\$DEB_FILE"
  else
    echo "[S2] downloading steam.deb via HTTPS: ${DEB_GUEST_ARG}"
    curl -fSL --retry 3 --retry-delay 2 "${DEB_GUEST_ARG}" -o "\$DEB_FILE" >/tmp/s2_curl.log 2>&1 &
    CURLPID=\$!
    while kill -0 "\$CURLPID" 2>/dev/null; do
      DEB_B="\$(stat -c '%s' "\$DEB_FILE" 2>/dev/null || echo 0)"
      echo "[S2-APT] deb_b=\$DEB_B"
      sleep 5
    done
    wait "\$CURLPID"
  fi
  apt-get update -o Acquire::AllowInsecureRepositories=false >/tmp/s2_apt_update.log 2>&1 &
  APTPID=\$!
  while kill -0 "\$APTPID" 2>/dev/null; do
    LISTS_B="\$(du -sb /var/lib/apt/lists 2>/dev/null | awk '{print \$1}' || echo 0)"
    CACHE_B="\$(du -sb /var/cache/apt 2>/dev/null | awk '{print \$1}' || echo 0)"
    echo "[S2-APT] lists_b=\$LISTS_B cache_b=\$CACHE_B"
    sleep 5
  done
  wait "\$APTPID"
  echo "[S2] XTERM_INSTALL_ACTIVE"
  : > /tmp/s2_apt_install.log
  rm -f /tmp/s2_apt_done
  cat > /tmp/s2_apt_install.sh <<'XEOF'
#!/usr/bin/env bash
set -o pipefail
echo "$ apt-get install -y /tmp/steam_latest.deb"
DEBIAN_FRONTEND=noninteractive apt-get install -y /tmp/steam_latest.deb 2>&1 | tee /tmp/s2_apt_install.log
rc=\${PIPESTATUS[0]}
echo "[S2-XTERM] apt_rc=\$rc"
touch /tmp/s2_apt_done
sleep 6
exit "\$rc"
XEOF
  chmod 0755 /tmp/s2_apt_install.sh
  xterm -T "HobbyOS Steam Install" -geometry 105x30+40+40 -bg "#141820" -fg "#e6edf3" \
    -e /tmp/s2_apt_install.sh &
  XTPID=\$!
  FIN_LOGGED=0
  while kill -0 "\$XTPID" 2>/dev/null; do
    if [ "\$FIN_LOGGED" -eq 0 ] && [ -f /tmp/s2_apt_done ]; then
      echo "[S2] XTERM_INSTALL_FINISHING"
      FIN_LOGGED=1
    fi
    CACHE_B="\$(du -sb /var/cache/apt 2>/dev/null | awk '{print \$1}' || echo 0)"
    echo "[S2-APT] xterm_install_bytes=\$(stat -c '%s' /tmp/s2_apt_install.log 2>/dev/null || echo 0) cache_b=\$CACHE_B"
    sleep 4
  done
  wait "\$XTPID"
  cat /tmp/s2_apt_install.log || true
  rm -f "\$DEB_FILE" /tmp/s2_apt_install.sh /tmp/s2_apt_done
  dpkg --verify steam-launcher
  # Sync steam-stable.list added by steam-launcher and satisfy steamdeps non-interactively
  : > /tmp/s2_apt_sync.log
  apt-get update -o Dir::Etc::sourcelist="sources.list.d/steam-stable.list" -o Dir::Etc::sourceparts="-" -o APT::Get::List-Cleanup="0" >/tmp/s2_apt_sync.log 2>&1 &
  SAPTPID=\$!
  while kill -0 "\$SAPTPID" 2>/dev/null; do
    SYNC_B="\$(stat -c '%s' /tmp/s2_apt_sync.log 2>/dev/null || echo 0)"
    CACHE_B="\$(du -sb /var/cache/apt 2>/dev/null | awk '{print \$1}' || echo 0)"
    LISTS_B="\$(du -sb /var/lib/apt/lists 2>/dev/null | awk '{print \$1}' || echo 0)"
    echo "[S2-APT] steam_list_sync log_b=\$SYNC_B lists_b=\$LISTS_B cache_b=\$CACHE_B"
    sleep 5
  done
  wait "\$SAPTPID" || true
  echo "[S2] pre-installing steamdeps and 32-bit Update UI runtime packages"
  : > /tmp/s2_steamdeps.log
  DEBIAN_FRONTEND=noninteractive apt-get install -y --no-remove -oAPT::Get::AutomaticRemove=false libegl1:i386 libfreetype6:i386 libfontconfig1:i386 libgtk-3-0t64:i386 x11-utils steam-libs-amd64 steam-libs-i386 > /tmp/s2_steamdeps.log 2>&1 &
  SDPID=\$!
  while kill -0 "\$SDPID" 2>/dev/null; do
    SD_B="\$(stat -c '%s' /tmp/s2_steamdeps.log 2>/dev/null || echo 0)"
    CACHE_B="\$(du -sb /var/cache/apt 2>/dev/null | awk '{print \$1}' || echo 0)"
    echo "[S2-APT] steamdeps_bytes=\$SD_B cache_b=\$CACHE_B"
    sleep 5
  done
  wait "\$SDPID" || true
  tail -n 20 /tmp/s2_steamdeps.log || true
else
  if [ ! -d /var/lib/apt/lists ] || [ -z "\$(ls -A /var/lib/apt/lists 2>/dev/null | grep -v lock | grep -v partial || true)" ]; then
    echo "[S2] refreshing apt lists for steamdeps"
    apt-get update -o Acquire::AllowInsecureRepositories=false >/tmp/s2_apt_update.log 2>&1 &
    APTPID=\$!
    while kill -0 "\$APTPID" 2>/dev/null; do
      LISTS_B="\$(du -sb /var/lib/apt/lists 2>/dev/null | awk '{print \$1}' || echo 0)"
      CACHE_B="\$(du -sb /var/cache/apt 2>/dev/null | awk '{print \$1}' || echo 0)"
      echo "[S2-APT] lists_b=\$LISTS_B cache_b=\$CACHE_B"
      sleep 5
    done
    wait "\$APTPID"
  fi
  MISSING_UI_PKGS=""
  for p in libegl1:i386 libfreetype6:i386 libfontconfig1:i386 libgtk-3-0t64:i386 x11-utils; do
    dpkg-query -W -f='\${Status}\n' "\$p" 2>/dev/null | grep -q "install ok installed" || MISSING_UI_PKGS="\$MISSING_UI_PKGS \$p"
  done
  if [ -n "\$MISSING_UI_PKGS" ]; then
    echo "[S2] installing missing 32-bit Update UI packages:\$MISSING_UI_PKGS"
    : > /tmp/s2_steamdeps.log
    DEBIAN_FRONTEND=noninteractive apt-get install -y --no-remove -oAPT::Get::AutomaticRemove=false \$MISSING_UI_PKGS > /tmp/s2_steamdeps.log 2>&1 &
    SDPID=\$!
    while kill -0 "\$SDPID" 2>/dev/null; do
      SD_B="\$(stat -c '%s' /tmp/s2_steamdeps.log 2>/dev/null || echo 0)"
      CACHE_B="\$(du -sb /var/cache/apt 2>/dev/null | awk '{print \$1}' || echo 0)"
      echo "[S2-APT] steamdeps_bytes=\$SD_B cache_b=\$CACHE_B"
      sleep 5
    done
    wait "\$SDPID" || true
    tail -n 20 /tmp/s2_steamdeps.log || true
  fi
fi

if [ -e /usr/lib/i386-linux-gnu/libGLX.so.0 ] && [ ! -e /usr/lib/i386-linux-gnu/libGLX.so ]; then
  ln -sf libGLX.so.0 /usr/lib/i386-linux-gnu/libGLX.so
fi

echo "[S2] steam-launcher=\$(dpkg-query -W -f='\${Version}' steam-launcher)"

mkdir -p /home/hobby/.local/share/Steam /home/hobby/.steam /run/user/1000
chown -R 1000:1000 /home/hobby /run/user/1000

STEAM_OUT="/tmp/steam_guest_stdout.log"
: > "\$STEAM_OUT"
chown 1000:1000 "\$STEAM_OUT"

EXTRA_ENV=""
if [ "${FORCE_STEAMRT64}" = "1" ]; then
  EXTRA_ENV="STEAM_FORCE_CLIENT=steamrt64"
fi

echo "[S2] launching /usr/bin/steam as hobby (DISPLAY=\$DISPLAY LIBGL_ALWAYS_SOFTWARE=1 \$EXTRA_ENV)"
/usr/local/bin/hobbyos-run-as-hobby /usr/bin/env \
  HOME=/home/hobby USER=hobby LOGNAME=hobby DISPLAY="\$DISPLAY" \
  LIBGL_ALWAYS_SOFTWARE=1 \
  XDG_RUNTIME_DIR=/run/user/1000 \
  DBUS_SESSION_BUS_ADDRESS="\${DBUS_SESSION_BUS_ADDRESS:-unix:path=/run/user/1000/bus}" \
  \$EXTRA_ENV \
  /usr/bin/steam > "\$STEAM_OUT" 2>&1 &
STEAM_PID=\$!
echo "[S2] STEAM_LAUNCHED pid=\$STEAM_PID"

cat > /tmp/s2_x11_wins.py <<'PYEOF'
import os, socket, struct

disp = os.environ.get("DISPLAY", ":0")
dnum = 0
if ":" in disp:
    try:
        dnum = int(disp.split(":")[-1].split(".")[0])
    except Exception:
        dnum = 0

sock = None
for addr in (f"/tmp/.X11-unix/X{dnum}", f"\0/tmp/.X11-unix/X{dnum}"):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(2.0)
    try:
        s.connect(addr)
        sock = s
        break
    except Exception:
        s.close()

if sock is None:
    raise SystemExit(0)

def recv_exact(n):
    buf = bytearray()
    while len(buf) < n:
        c = sock.recv(n - len(buf))
        if not c:
            raise EOFError()
        buf.extend(c)
    return bytes(buf)

def read_reply():
    while True:
        rep = recv_exact(32)
        if rep[0] in (0, 1):
            return rep

try:
    sock.sendall(struct.pack("<BxHHHH2x", ord("l"), 11, 0, 0, 0))
    hdr = recv_exact(8)
    status, _, _, _, extra_words = struct.unpack("<BBHHH", hdr)
    body = recv_exact(extra_words * 4)
    if status != 1:
        raise SystemExit(0)
    vlen = struct.unpack("<H", body[16:18])[0]
    nfmt = body[21]
    off = 32 + ((vlen + 3) & ~3) + nfmt * 8
    root_wid = struct.unpack("<I", body[off:off+4])[0]

    def intern_atom(name):
        b = name.encode("ascii")
        pad = (-len(b)) & 3
        words = 2 + (len(b) + pad) // 4
        sock.sendall(struct.pack("<BBHH2x", 16, 0, words, len(b)) + b + b"\x00" * pad)
        rep = read_reply()
        return 0 if rep[0] == 0 else struct.unpack("<8xI20x", rep)[0]

    def get_prop(wid, prop):
        if not prop:
            return ""
        sock.sendall(struct.pack("<BBHIIIII", 20, 0, 6, wid, prop, 0, 0, 1024))
        rep = read_reply()
        if rep[0] == 0:
            return ""
        fmt, rep_len, _, _, val_len = struct.unpack("<xB2xIIII12x", rep)
        extra = recv_exact(rep_len * 4) if rep_len else b""
        if fmt != 8 or not val_len:
            return ""
        return extra[:val_len].decode("utf-8", errors="replace").rstrip("\x00")

    def query_tree(wid):
        sock.sendall(struct.pack("<BBHI", 15, 0, 2, wid))
        rep = read_reply()
        if rep[0] == 0:
            return []
        rep_len, nchild = struct.unpack("<4xI8xH14x", rep)
        extra = recv_exact(rep_len * 4) if rep_len else b""
        return list(struct.unpack(f"<{nchild}I", extra[:nchild * 4]))

    net_wm_name = intern_atom("_NET_WM_NAME")
    stack = [root_wid]
    seen = set()
    while stack and len(seen) < 512:
        w = stack.pop(0)
        if w in seen:
            continue
        seen.add(w)
        t = get_prop(w, net_wm_name) or get_prop(w, 39)
        if t:
            print(f'0x{w:x} "{t}"')
        stack.extend(query_tree(w))
finally:
    sock.close()
PYEOF

UPD_SEEN=0
UPD_WIN_SEEN=0
LOGIN_SEEN=0
LAST_LOG_LINES=0
LAST_CON_LINES=0
ITER=0

list_steam_procs() {
  local _out="" _cf _c _p
  for _cf in /proc/[0-9]*/comm; do
    [ -r "\$_cf" ] || continue
    IFS= read -r _c < "\$_cf" 2>/dev/null || continue
    case "\$_c" in
      *steam*|*bwrap*|*pressure*|*pv-*|*srt-*|*zenity*|*cef*)
        _p="\${_cf#/proc/}"; _p="\${_p%/comm}"
        _out="\${_out}\${_p}:\${_c},"
        ;;
    esac
  done
  printf '%s' "\$_out"
}

while true; do
  ITER=\$((ITER + 1))
  ALIVE=0
  kill -0 "\$STEAM_PID" 2>/dev/null && ALIVE=1

  STEAM_KB="\$(df -k /home/hobby/.local/share/Steam 2>/dev/null | awk 'NR==2 {print \$3}' || echo 0)"
  STDOUT_B="\$(stat -c '%s' "\$STEAM_OUT" 2>/dev/null || echo 0)"
  LOGS_B="\$(stat -c '%s' /home/hobby/.local/share/Steam/logs/*.txt 2>/dev/null | awk '{s+=\$1} END {print s+0}' || echo 0)"
  PROCS="\$(list_steam_procs)"
  _RAW_WINS=""
  if command -v xwininfo >/dev/null 2>&1; then
    _RAW_WINS="\$(DISPLAY="\${DISPLAY:-:0}" xwininfo -root -tree 2>/dev/null | grep -iE 'steam|sign in|updating|zenity|error|login|cef|transport' || true)"
  fi
  if [ -z "\$_RAW_WINS" ] && command -v python3 >/dev/null 2>&1; then
    _RAW_WINS="\$(DISPLAY="\${DISPLAY:-:0}" python3 /tmp/s2_x11_wins.py 2>/dev/null | grep -iE 'steam|sign in|updating|zenity|error|login|cef|transport' || true)"
  fi
  WINS="\$(printf '%s\n' "\$_RAW_WINS" | sed 's/^[[:space:]]*//; s/  */ /g' | tr '\n' '|' | cut -c1-600 || true)"

  echo "[S2-MON] t=\${ITER}0s alive=\$ALIVE steam_kb=\$STEAM_KB stdout_b=\$STDOUT_B logs_b=\$LOGS_B procs=[\$PROCS] wins=[\$WINS]"

  CUR_LINES="\$(wc -l < "\$STEAM_OUT" 2>/dev/null || echo 0)"
  if [ "\$CUR_LINES" -gt "\$LAST_LOG_LINES" ]; then
    sed -n "\$((LAST_LOG_LINES + 1)),\${CUR_LINES}p" "\$STEAM_OUT" | head -n 40 | while IFS= read -r l; do
      printf '[STEAM-OUT] %s\n' "\$l"
    done
    LAST_LOG_LINES="\$CUR_LINES"
  fi

  CON_LOG="/home/hobby/.local/share/Steam/logs/console-linux.txt"
  if [ -f "\$CON_LOG" ]; then
    CUR_CON="\$(wc -l < "\$CON_LOG" 2>/dev/null || echo 0)"
    if [ "\$CUR_CON" -gt "\$LAST_CON_LINES" ]; then
      sed -n "\$((LAST_CON_LINES + 1)),\${CUR_CON}p" "\$CON_LOG" | grep -v 'Add pending download:' | head -n 30 | while IFS= read -r l; do
        printf '[STEAM-OUT] %s\n' "\$l"
      done
      LAST_CON_LINES="\$CUR_CON"
    fi
  fi

  if [ "\$UPD_SEEN" -eq 0 ] && { printf '%s\n' "\$_RAW_WINS" | grep -qi 'updating steam' || grep -qiE 'Updating Steam|Using update UI: (glx|xwin|sdl)' "\$STEAM_OUT" "\$CON_LOG" 2>/dev/null; }; then
    echo "[S2] UPDATER_WINDOW_REACHED"
    UPD_SEEN=1
  fi
  if [ "\$UPD_WIN_SEEN" -eq 0 ] && [ "\$LOGIN_SEEN" -eq 0 ] && printf '%s\n' "\$_RAW_WINS" | grep -qiE 'updating steam|"Steam"'; then
    echo "[S2] UPDATER_X11_MAPPED"
    UPD_WIN_SEEN=1
  fi
  if [ "\$LOGIN_SEEN" -eq 0 ] && printf '%s\n' "\$_RAW_WINS" | grep -qiE 'sign in to steam|steam login'; then
    echo "[S2] LOGIN_SCREEN_REACHED"
    LOGIN_SEEN=1
    for _w in 1 2 3 4 5 6 7 8 9; do
      if grep -q 'ConnectionCompleted()' /home/hobby/.local/share/Steam/logs/connection_log.txt 2>/dev/null; then
        break
      fi
      echo "[S2] LOGIN_PAINT_WAIT cm=\$_w"
      sleep 5
    done
    for _w in 1 2; do
      echo "[S2] LOGIN_PAINT_WAIT qr=\$_w"
      sleep 5
    done
    echo "[S2] LOGIN_PAINT_READY"
    sleep 4
    break
  fi

  if [ "\$ALIVE" -eq 0 ] && [ -z "\$PROCS" ]; then
    echo "[S2] STEAM_EXITED"
    for lf in /home/hobby/.local/share/Steam/logs/*.txt; do
      [ -f "\$lf" ] || continue
      echo "=== LOG \$lf ==="
      tail -n 30 "\$lf" || true
    done
    break
  fi
  sleep 10
done

# Gracefully terminate any remaining Steam/CEF processes so ext2 unmounts cleanly
kill -TERM "\$STEAM_PID" 2>/dev/null || true
for _entry in \$(list_steam_procs | tr ',' ' '); do
  _pid="\${_entry%%:*}"
  [ -n "\$_pid" ] && kill -TERM "\$_pid" 2>/dev/null || true
done
for _i in 1 2 3 4 5 6 7 8; do
  [ -z "\$(list_steam_procs)" ] && ! kill -0 "\$STEAM_PID" 2>/dev/null && break
  sleep 1
done
for _entry in \$(list_steam_procs | tr ',' ' '); do
  _pid="\${_entry%%:*}"
  [ -n "\$_pid" ] && kill -KILL "\$_pid" 2>/dev/null || true
done
rm -f /tmp/s2_x11_wins.py
sync
echo "[S2] RUNNER_DONE login=\$LOGIN_SEEN upd=\$UPD_SEEN"
python3 -c 'import ctypes; libc=ctypes.CDLL(None); libc.sync(); libc.syscall(169, 0xfee1dead, 672274793, 0x4321fedc, 0)' 2>/dev/null || true
EOF
chmod 0755 "$RUNNER_SH"

# Inject into GPT Partition 2 cleanly with sparse zero skipping
P2_TMP="$OUT_DIR/.p2_edit.ext2"
START_B="$(python3 - "$WORK_DISK" "$P2_TMP" <<'PY'
import struct, sys
src, dst = sys.argv[1], sys.argv[2]
with open(src, "rb") as sf:
    sf.seek(2 * 512 + 128 + 32)
    first_lba, last_lba = struct.unpack("<QQ", sf.read(16))
    start_b = first_lba * 512
    total_b = (last_lba - first_lba + 1) * 512
    sf.seek(start_b)
    with open(dst, "wb") as df:
        df.truncate(total_b)
        pos = 0
        while pos < total_b:
            chunk = sf.read(min(4 * 1024 * 1024, total_b - pos))
            if not chunk:
                break
            if any(chunk):
                df.seek(pos)
                df.write(chunk)
            pos += len(chunk)
print(start_b)
PY
)"

cat > "$OUT_DIR/xstart_s2.txt" <<'EOF'
@root /bin/bash /var/tmp/hobbyos-s2-run.sh
EOF

CMDS="$OUT_DIR/.dbg.cmds"
{
  printf 'rm "XSTART.TXT"\nwrite "%s" "XSTART.TXT"\nsif "XSTART.TXT" mode 0100644\n' "$OUT_DIR/xstart_s2.txt"
  printf 'rm "var/tmp/hobbyos-s2-run.sh"\nwrite "%s" "var/tmp/hobbyos-s2-run.sh"\nsif "var/tmp/hobbyos-s2-run.sh" mode 0100755\n' "$RUNNER_SH"
  if [ -f "$DEB_SRC" ]; then
    printf 'rm "var/tmp/staged_steam.deb"\nwrite "%s" "var/tmp/staged_steam.deb"\nsif "var/tmp/staged_steam.deb" mode 0100644\n' "$DEB_SRC"
  fi
} > "$CMDS"
debugfs -w -f "$CMDS" "$P2_TMP" >/dev/null 2>&1
e2fsck -fn "$P2_TMP" >/dev/null
python3 - "$P2_TMP" "$WORK_DISK" "$START_B" <<'PY'
import sys
p2, gpt, start_b = sys.argv[1], sys.argv[2], int(sys.argv[3])
with open(p2, "rb") as sf, open(gpt, "r+b") as df:
    pos = 0
    while True:
        chunk = sf.read(4 * 1024 * 1024)
        if not chunk:
            break
        if any(chunk):
            df.seek(start_b + pos)
            df.write(chunk)
        pos += len(chunk)
PY
rm -f "$P2_TMP" "$CMDS"

FW_CODE="" FW_VARS=""
for c in "$HOME/.local/share/OVMF/OVMF_CODE_4M.fd" /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/OVMF/OVMF_CODE.fd; do
  [ -f "$c" ] && { FW_CODE="$c"; break; }
done
[ -n "$FW_CODE" ] || fail "OVMF_CODE_4M.fd not found"
for v in /usr/share/OVMF/OVMF_VARS_4M.fd "$(dirname "$FW_CODE")/OVMF_VARS_4M.fd"; do
  [ -f "$v" ] && { FW_VARS="$v"; break; }
done

FW_CODE_COPY="$OUT_DIR/ovmf_code.fd"
cp -f "$FW_CODE" "$FW_CODE_COPY"
PFLASH_ARGS=(-drive "if=pflash,format=raw,unit=0,file=$FW_CODE_COPY")
if [ -n "$FW_VARS" ]; then
  FW_VARS_COPY="$OUT_DIR/ovmf_vars.fd"
  cp -f "$FW_VARS" "$FW_VARS_COPY"
  PFLASH_ARGS+=(-drive "if=pflash,format=raw,unit=1,file=$FW_VARS_COPY")
fi

SERIAL_LOG="$OUT_DIR/serial.log"
QMP_SOCK="$OUT_DIR/qemu.qmp"
rm -f "$SERIAL_LOG" "$QMP_SOCK"

QCMD=(qemu-system-x86_64 -M q35,vmport=on -smp "$SMP" -m "${RAM_MB}M"
      "${PFLASH_ARGS[@]}"
      -display none -serial "file:$SERIAL_LOG"
      -device pcie-root-port,id=pcie.1,bus=pcie.0,slot=1
      -drive "file=$WORK_DISK,format=raw,id=disk0,if=none"
      -device nvme,drive=disk0,serial=1234,bus=pcie.1
      -netdev user,id=net0
      -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56
      -device virtio-tablet-pci
      -action shutdown=poweroff
      -qmp "unix:$QMP_SOCK,server,nowait")
[ -e /dev/kvm ] && [ "${SKIP_KVM:-0}" != "1" ] && QCMD+=(-enable-kvm -cpu host)

capture_png() {
  local png_out="$1"
  local ppm_tmp="${png_out%.png}.ppm"
  if python3 "$ROOT/tools/steam/qmp_shot.py" "$QMP_SOCK" "$ppm_tmp" >/dev/null 2>&1; then
    python3 - "$ppm_tmp" "$png_out" <<'PY'
import sys
from PIL import Image
Image.open(sys.argv[1]).save(sys.argv[2])
PY
    rm -f "$ppm_tmp"
    return 0
  fi
  return 1
}

log "starting QEMU (smp=$SMP ram=${RAM_MB}M timeout=${TIMEOUT}s stall=${STALL_SEC}s)"
"${QCMD[@]}" > "$OUT_DIR/qemu.out" 2> "$OUT_DIR/qemu.err" &
QPID=$!

START_TS="$(date +%s)"
DEADLINE=$(( START_TS + TIMEOUT ))
LAST_PROG_TS="$START_TS"
LAST_SIG=""
SHOT_IDX=0
LAST_SHOT_TS=0
XTERM_SHOT=0
UPD_SHOT=0
UPD_SHOT_TS=0
UPD_LATE_SHOT=0
UPD_WIN_SHOT=0
LOGIN_HOST=0
LOGIN_PAINT_SHOT=0
VERDICT="TIMEOUT"

while [ "$(date +%s)" -lt "$DEADLINE" ]; do
  NOW="$(date +%s)"
  if [ -f "$SERIAL_LOG" ]; then
    # Track progress signature via serial size + latest [S2-MON] line
    SZ="$(stat -c '%s' "$SERIAL_LOG" 2>/dev/null || echo 0)"
    MON_LINE="$(grep -aE '^\[X\] .*\[(S2-MON|S2-APT)\]' "$SERIAL_LOG" | tail -n 1 || true)"
    SIG=""
    if [ -n "$MON_LINE" ]; then
      # Strip changing t=... and any prefix so identical state triggers the 30s stall detector
      SIG="$(printf '%s' "$MON_LINE" | sed 's/.*\(\[S2-\)/\1/; s/t=[0-9]*s //')"
    else
      SIG="boot:$SZ"
    fi

    # Reset stall clock whenever Steam state/bytes/procs/wins or [S2]/[STEAM-OUT] lines advance
    if [ -n "$MON_LINE" ]; then
      STEAM_EVT_BYTES="$(grep -aE '^\[X\] \[(S2|STEAM-OUT)\]' "$SERIAL_LOG" | wc -c || echo 0)"
      FULL_SIG="${SIG}|${STEAM_EVT_BYTES}"
    else
      FULL_SIG="${SIG}"
    fi
    if [ "$FULL_SIG" != "$LAST_SIG" ]; then
      LAST_SIG="$FULL_SIG"
      LAST_PROG_TS="$NOW"
    fi

    if [ "$XTERM_SHOT" -eq 0 ] && grep -aq 'XTERM_INSTALL_FINISHING' "$SERIAL_LOG"; then
      if capture_png "$OUT_DIR/xterm_install.png"; then
        cp -f "$OUT_DIR/xterm_install.png" "$OUT_DIR/latest.png"
        log "captured $OUT_DIR/xterm_install.png"
        XTERM_SHOT=1
      fi
    fi

    if [ "$UPD_SHOT" -eq 0 ] && grep -aq '\[S2\] UPDATER_WINDOW_REACHED' "$SERIAL_LOG"; then
      if capture_png "$OUT_DIR/steam_updater.png"; then
        cp -f "$OUT_DIR/steam_updater.png" "$OUT_DIR/latest.png"
        log "captured $OUT_DIR/steam_updater.png"
        UPD_SHOT=1
        UPD_SHOT_TS="$NOW"
      fi
    fi
    if [ "$UPD_SHOT" -eq 1 ] && [ "$UPD_LATE_SHOT" -eq 0 ] && [ "$LOGIN_HOST" -eq 0 ] && [ $(( NOW - UPD_SHOT_TS )) -ge 8 ]; then
      if capture_png "$OUT_DIR/steam_updater_late.png"; then
        cp -f "$OUT_DIR/steam_updater_late.png" "$OUT_DIR/latest.png"
        log "captured $OUT_DIR/steam_updater_late.png"
      fi
      UPD_LATE_SHOT=1
    fi
    if [ "$UPD_WIN_SHOT" -eq 0 ] && [ "$LOGIN_HOST" -eq 0 ] && grep -aq '\[S2\] UPDATER_X11_MAPPED' "$SERIAL_LOG"; then
      if capture_png "$OUT_DIR/steam_updater_win.png"; then
        cp -f "$OUT_DIR/steam_updater_win.png" "$OUT_DIR/latest.png"
        log "captured $OUT_DIR/steam_updater_win.png"
      fi
      UPD_WIN_SHOT=1
    fi

    if [ $(( NOW - LAST_SHOT_TS )) -ge 15 ] && grep -aq "XSTART: spawned" "$SERIAL_LOG"; then
      SHOT_PATH="$(printf '%s/shot_%02d.png' "$OUT_DIR" "$SHOT_IDX")"
      if capture_png "$SHOT_PATH"; then
        cp -f "$SHOT_PATH" "$OUT_DIR/latest.png"
        log "captured $SHOT_PATH"
        SHOT_IDX=$((SHOT_IDX + 1))
      fi
      LAST_SHOT_TS="$NOW"
    fi

    if [ "$LOGIN_HOST" -eq 0 ] && grep -aq '\[S2\] LOGIN_SCREEN_REACHED' "$SERIAL_LOG"; then
      LOGIN_HOST=1
      LAST_PROG_TS="$NOW"
      capture_png "$OUT_DIR/steam_login.png" && cp -f "$OUT_DIR/steam_login.png" "$OUT_DIR/latest.png" || true
    fi
    if [ "$LOGIN_PAINT_SHOT" -eq 0 ] && grep -aq '\[S2\] LOGIN_PAINT_READY' "$SERIAL_LOG"; then
      if capture_png "$OUT_DIR/steam_login.png"; then
        cp -f "$OUT_DIR/steam_login.png" "$OUT_DIR/latest.png"
        log "captured post-10s $OUT_DIR/steam_login.png"
      fi
      LOGIN_PAINT_SHOT=1
      LAST_PROG_TS="$NOW"
    fi
    if grep -aq '\[S2\] RUNNER_DONE' "$SERIAL_LOG"; then
      if [ "$LOGIN_HOST" -eq 1 ]; then
        if [ "$LOGIN_PAINT_SHOT" -eq 0 ]; then
          capture_png "$OUT_DIR/steam_login.png" || true
        fi
        VERDICT="LOGIN_SCREEN_REACHED"
      else
        capture_png "$OUT_DIR/steam_exit.png" || true
        VERDICT="STEAM_EXITED"
      fi
      for _ in $(seq 1 15); do
        kill -0 "$QPID" 2>/dev/null || break
        sleep 1
      done
      break
    fi
    if grep -aqE 'KERNEL PANIC|\[KERNEL\] FATAL|PXE-E16' "$SERIAL_LOG"; then
      capture_png "$OUT_DIR/steam_fault.png" || true
      VERDICT="KERNEL_FAULT"
      break
    fi
    if [ $(( NOW - LAST_PROG_TS )) -ge "$STALL_SEC" ]; then
      capture_png "$OUT_DIR/steam_stall.png" || true
      VERDICT="STALL_${STALL_SEC}S"
      break
    fi
  fi
  if ! kill -0 "$QPID" 2>/dev/null; then
    if [ "$LOGIN_HOST" -eq 1 ] || grep -aq '\[S2\] LOGIN_SCREEN_REACHED' "$SERIAL_LOG" 2>/dev/null; then
      VERDICT="LOGIN_SCREEN_REACHED"
    elif grep -aq '\[S2\] STEAM_EXITED' "$SERIAL_LOG" 2>/dev/null; then
      VERDICT="STEAM_EXITED"
    else
      VERDICT="QEMU_EXITED"
    fi
    break
  fi
  sleep 2
done

if kill -0 "$QPID" 2>/dev/null; then
  kill -TERM "$QPID" 2>/dev/null || true
  for _ in 1 2 3 4 5; do
    kill -0 "$QPID" 2>/dev/null || break
    sleep 1
  done
  kill -KILL "$QPID" 2>/dev/null || true
fi
wait "$QPID" 2>/dev/null || true

log "VERDICT=$VERDICT"
log "--- [S2] / [STEAM-OUT] / [S2-MON] ---"
grep -aE '\[S2\]|\[S2-MON\]|\[STEAM-OUT\]|=== LOG' "$SERIAL_LOG" | tail -n 100 || true
log "--- [LCOMPAT] / [LCOMPAT32] ENOSYS ---"
grep -aE '\[LCOMPAT\]|\[LCOMPAT32\]' "$SERIAL_LOG" | grep -iE 'ENOSYS|fail|refus|err|unsupported' | sort -u | head -n 60 || true
log "--- faults / panics / non-zero exits ---"
grep -aE 'KERNEL PANIC|\[KERNEL\] FATAL|memory fault|page fault|\[EXITPC\].*code=0x[^0]' "$SERIAL_LOG" | tail -n 40 || true

if [ "$VERDICT" = "LOGIN_SCREEN_REACHED" ]; then
  exit 0
fi
exit 1
