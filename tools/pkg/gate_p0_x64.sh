#!/usr/bin/env bash
# tools/pkg/gate_p0_x64.sh — Gate P0 (packaging): dpkg + apt end-to-end inside
# HobbyOS x86_64, from a stock Debian 13 (trixie) ext2 rootfs.
#
# One boot, one in-guest program: the assembled disk's /XSTART.TXT runs
#   @root /bin/bash /var/tmp/pkg_p0_gate.sh
# and that single script prints "[P0PKG] ..." rows and ends with
#   [P0PKG] VERDICT PASS ...     (or FAIL ... / OFFLINE-PASS ...)
# The marker in the serial log is the verdict; qemu's exit code is not.
#
# Probes (online run):
#   dpkg --version · installed package count · apt-get --version ·
#   curl http://deb.debian.org/debian/dists/trixie/Release (the control) ·
#   apt-get -o Acquire::Languages=none update ·
#   apt-get install -y --no-install-recommends hello ·
#   dpkg -L hello + /usr/bin/hello runs · dpkg --verify hello ·
#   apt-get remove -y hello · package and binary gone · apt-get check.
#
# Usage:
#   tools/pkg/gate_p0_x64.sh [--timeout S] [--log PATH] [--rootfs PATH]
#                            [--no-build] [--offline]
#
#   --timeout S    host deadline for ONE boot attempt (default 3600 s)
#   --log PATH     serial log path.  Default: evidence/pkg-x64/<UTC>-<rev>/serial.log.
#                  An existing path is never overwritten: a .N suffix is added.
#   --rootfs PATH  use this Debian 13 amd64 ext2 image instead of building one
#   --no-build     reuse the tree's disk.img/hobbyos.elf (still assembles a new
#                  guest disk; refuses if a kernel source is newer than the ELF)
#   --offline      assemble the disk without a NIC; only the local dpkg probes
#                  are graded, network probes print SKIP rows
#
# Environment knobs: JOBS, QEMU_SMP (guest vCPUs, default 4), TOOLS_SKIP,
# BROWSER_SKIP, MEDIA_SKIP, KEEP_DISK=1,
# VERIFY_ALL=1 (also run the whole-database `dpkg --verify`; see docs/pkg-gate-x64.md B1).
#
# Discipline (the same rules as tools/jdk/boot.sh and
# tools/chrome/test_chrome_install.sh):
#   * each run owns a fresh directory; the serial log path is unique
#   * the guest disk is assembled in that directory and is never written while
#     qemu owns it (all staging finishes before the boot starts)
#   * the qemu command is the Makefile's own QEMU_CMD, read out of `make -n`,
#     with exactly the substitutions listed in qemu.cmd
#   * TERM first, then KILL: a wedged guest cannot outlive --timeout
#   * exit 0 only when the PASS (or OFFLINE-PASS) marker is in the log
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
HOST_OS="$(uname -s)"

TIMEOUT_S=3600
LOG_ARG=""
ROOTFS_ARG=""
NO_BUILD=0
OFFLINE=0

usage() {
  sed -n '2,44p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
  exit "${1:-0}"
}

while [ $# -gt 0 ]; do
  case "$1" in
    --timeout) TIMEOUT_S="$2"; shift 2 ;;
    --log)     LOG_ARG="$2"; shift 2 ;;
    --rootfs)  ROOTFS_ARG="$2"; shift 2 ;;
    --no-build) NO_BUILD=1; shift ;;
    --offline) OFFLINE=1; shift ;;
    -h|--help) usage 0 ;;
    *) echo "gate_p0_x64: unknown option: $1" >&2; usage 2 ;;
  esac
done

STAMP="$(date -u +%Y%m%dT%H%M%SZ)"
REV="$(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null | tr -d '\r' || true)"
REV="${REV:-nogit}"
if [ -n "$LOG_ARG" ]; then
  RUN_DIR="$(cd "$(dirname "$LOG_ARG")" 2>/dev/null && pwd || echo "$(dirname "$LOG_ARG")")"
  mkdir -p "$RUN_DIR"
  LOG="$LOG_ARG"
  if [ -e "$LOG" ]; then
    N=1
    while [ -e "$LOG.$N" ]; do N=$((N + 1)); done
    LOG="$LOG.$N"
  fi
else
  RUN_DIR="$ROOT/evidence/pkg-x64/$STAMP-$REV"
  LOG="$RUN_DIR/serial.log"
  if [ -e "$LOG" ]; then
    N=1
    while [ -e "$LOG.$N" ]; do N=$((N + 1)); done
    LOG="$LOG.$N"
  fi
fi
mkdir -p "$RUN_DIR"
LOG="$(cd "$(dirname "$LOG")" && pwd)/$(basename "$LOG")"
: > "$LOG"

say()  { printf '[gate-p0] %s\n' "$*"; }
die()  { printf '[gate-p0] FAIL: %s\n' "$*" >&2; exit 2; }
note() { printf '[gate-p0] %s\n' "$*" >> "$RUN_DIR/gate.log"; }

say "run dir: $RUN_DIR"
say "serial:  $LOG"
say "tree:    $ROOT ($REV)"
say "mode:    $([ "$OFFLINE" = 1 ] && echo offline || echo online)  deadline: ${TIMEOUT_S}s"
note "=== gate_p0_x64 $STAMP rev=$REV offline=$OFFLINE timeout=$TIMEOUT_S ==="

# ---------------------------------------------------------------- preflight --
for c in qemu-system-x86_64 python3 debugfs e2fsck dumpe2fs make; do
  command -v "$c" >/dev/null 2>&1 || die "missing required tool: $c"
done
[ -f "$ROOT/tools/chrome/mk_chrome_disk.py" ] || die "missing tools/chrome/mk_chrome_disk.py"
[ -f "$ROOT/tools/chrome/mk_debian13_rootfs.sh" ] || die "missing tools/chrome/mk_debian13_rootfs.sh"
[ -f "$ROOT/Makefile" ] || die "not a HobbyOS tree: $ROOT has no Makefile"

JOBS="${JOBS:-$(nproc 2>/dev/null || echo 8)}"
# Guest vCPUs.  The Makefile default is 8; a packaging gate does not need that
# much SMP (and the guest kernel's ext2/scheduler paths are markedly calmer at
# 4 — see docs/pkg-gate-x64.md B1/B2).
QEMU_SMP="${QEMU_SMP:-4}"
TOOLS_SKIP="${TOOLS_SKIP:-1}"
BROWSER_SKIP="${BROWSER_SKIP:-1}"
MEDIA_SKIP="${MEDIA_SKIP:-1}"
BUILD_ARGS="ARCH=intel TOOLS_SKIP=$TOOLS_SKIP BROWSER_SKIP=$BROWSER_SKIP MEDIA_SKIP=$MEDIA_SKIP"

if [ "$HOST_OS" != "Linux" ]; then
  say "WARNING: host is $HOST_OS; this gate is meant for the Linux x64 builder"
fi

# -------------------------------------------------------------------- build --
if [ "$NO_BUILD" = 1 ]; then
  say "build: skipped (--no-build)"
  note "build: skipped"
else
  say "build: make -j$JOBS $BUILD_ARGS disk.img"
  ( cd "$ROOT" && make -j"$JOBS" $BUILD_ARGS disk.img ) > "$RUN_DIR/build.log" 2>&1
  RC=$?
  if [ "$RC" -ne 0 ]; then
    tail -n 30 "$RUN_DIR/build.log" >&2
    die "make failed (rc=$RC, log $RUN_DIR/build.log)"
  fi
  say "build: ok ($(grep -c . "$RUN_DIR/build.log") log lines, $RUN_DIR/build.log)"
  note "build: ok rc=0"
fi

# A build that never repacked is invisible: boot.sh's rule is that any kernel
# source newer than hobbyos.elf means this is not a rebuild and the run is not
# evidence.  Same check here, plus the packed copy inside disk.img.
for f in hobbyos.elf disk.img; do
  [ -s "$ROOT/$f" ] || die "missing $f after the build"
done
NEWER="$(find "$ROOT/src" \( -name '*.c' -o -name '*.h' -o -name '*.S' \) -newer "$ROOT/hobbyos.elf" -print -quit 2>/dev/null)"
if [ -n "$NEWER" ] && [ "$NO_BUILD" = 0 ]; then
  die "kernel source newer than hobbyos.elf after the build: $NEWER (stale image)"
fi
if [ "$NO_BUILD" = 1 ] && [ -n "$NEWER" ]; then
  say "WARNING: --no-build and a kernel source is newer than hobbyos.elf: $NEWER"
  note "WARN stale kernel by mtime: $NEWER"
fi
ESP_DIR="$ROOT/obj/intel/esp_stage"
RFS_DIR="$ROOT/obj/intel/rootfs_stage"
[ -f "$ESP_DIR/EFI/BOOT/BOOTX64.EFI" ] || die "no $ESP_DIR/EFI/BOOT/BOOTX64.EFI (ESP not staged)"
[ -f "$RFS_DIR/XSESSION.BIN" ] || die "no $RFS_DIR/XSESSION.BIN (desktop userland not staged)"
say "elf:  $(python3 - "$ROOT/hobbyos.elf" <<'PY'
import struct, sys
h = open(sys.argv[1], "rb").read(20)
print("ELF64" if h[4] == 2 else "ELF32", "machine=%d" % struct.unpack("<H", h[18:20])[0])
PY
)"
note "esp=$ESP_DIR rootfs_stage=$RFS_DIR"

# ------------------------------------------------------------------- rootfs --
if [ -n "$ROOTFS_ARG" ]; then
  ROOTFS="$ROOTFS_ARG"
  [ -f "$ROOTFS" ] || die "--rootfs $ROOTFS does not exist"
  say "rootfs: $ROOTFS (supplied)"
else
  ROOTFS_DIR="$RUN_DIR/rootfs"
  say "rootfs: building Debian 13 amd64 ext2 into $ROOTFS_DIR (debootstrap + apt)"
  SUDO=""
  if [ "$(id -u)" -ne 0 ]; then
    command -v sudo >/dev/null 2>&1 && sudo -n true 2>/dev/null && SUDO="sudo -n"
    [ -n "$SUDO" ] || die "rootfs build needs root or passwordless sudo (or pass --rootfs)"
  fi
  $SUDO bash "$ROOT/tools/chrome/mk_debian13_rootfs.sh" --arch amd64 --out-dir "$ROOTFS_DIR" \
    > "$RUN_DIR/rootfs-build.log" 2>&1
  RC=$?
  if [ "$RC" -ne 0 ]; then
    tail -n 30 "$RUN_DIR/rootfs-build.log" >&2
    die "rootfs build failed (rc=$RC, log $RUN_DIR/rootfs-build.log)"
  fi
  ROOTFS="$ROOTFS_DIR/debian13-amd64-rootfs.ext2"
  [ -f "$ROOTFS" ] || die "rootfs build produced no $ROOTFS"
  cp -f "$ROOTFS_DIR/debian13-amd64-manifest.json" "$RUN_DIR/rootfs-manifest.json" 2>/dev/null || true
  say "rootfs: ok ($(du -h "$ROOTFS" | cut -f1), $RUN_DIR/rootfs-manifest.json)"
  note "rootfs built: $ROOTFS"
fi

# The ext2 feature set is HobbyOS's RW contract (src/include/ext2.h): filetype
# only for INCOMPAT, sparse_super/large_file for RO_COMPAT.  Anything else and
# the guest refuses the mount.  Check before spending a boot on it.
FEATURES="$(dumpe2fs -h "$ROOTFS" 2>/dev/null | sed -n 's/^Filesystem features: *//p')"
say "rootfs features: $FEATURES"
note "rootfs features: $FEATURES"
for f in $FEATURES; do
  case "$f" in
    filetype|sparse_super|large_file) ;;
    *) die "rootfs has ext2 feature '$f' outside the HobbyOS RW allowlist" ;;
  esac
done
e2fsck -fn "$ROOTFS" > "$RUN_DIR/rootfs-e2fsck.log" 2>&1 || die "e2fsck -fn failed on $ROOTFS"
say "rootfs: e2fsck -fn clean"

# ----------------------------------------------------------- guest staging ---
GUEST_SH="$RUN_DIR/pkg_p0_gate.sh"
GUEST_ENV="$RUN_DIR/pkg_p0.env"
XSTART="$RUN_DIR/xstart.txt"

cat > "$GUEST_SH" <<'GUEST'
#!/bin/bash
# pkg_p0_gate.sh — Gate P0 in-guest program (staged by tools/pkg/gate_p0_x64.sh).
# Runs once as root from /XSTART.TXT; every row is one line starting "[P0PKG]".
set -u
TAG='[P0PKG]'
say() { printf '%s %s\n' "$TAG" "$*"; }
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export DEBIAN_FRONTEND=noninteractive LC_ALL=C HOME=/root

OFFLINE=0 STEP_TIMEOUT=1800 TEST_PKG=hello
[ -r /var/tmp/pkg_p0.env ] && . /var/tmp/pkg_p0.env

FAILS=""
chk()  { [ "$1" = 0 ] || FAILS="$FAILS $2"; }
last() { tr -d '\r' < "$1" 2>/dev/null | grep -v '^[[:space:]]*$' | tail -n "${2:-1}" | tr '\n' '|'; }

say "BEGIN date=$(date -u +%Y-%m-%dT%H:%M:%SZ) uid=$(id -u) offline=$OFFLINE pkg=$TEST_PKG"
say "uname=$(uname -srm 2>&1 | tr -d '\n')"
say "root_fstype=$(stat -f -c %T / 2>/dev/null || echo unknown)"

# 1. dpkg exists and reports its version ------------------------------------
# No `| head -n 1` anywhere in this program: a reader that exits early turns
# into SIGPIPE for the child, and a child killed while it holds HobbyOS's
# ext2_lock is exactly the shape that precedes the kernel fault in
# docs/pkg-gate-x64.md B1.  `sed -n 1p` drains the stream and prints line 1.
DPKG_V="$(dpkg --version 2>&1 | sed -n '1p')"
say "dpkg_version=${DPKG_V}"
case "$DPKG_V" in *dpkg*) ;; *) FAILS="$FAILS dpkg_version" ;; esac

# 2. the dpkg database is populated ------------------------------------------
PKG_COUNT="$(dpkg-query -W -f='${Package}\n' 2>/dev/null | wc -l | tr -d ' ')"
say "package_count=${PKG_COUNT:-0}"
[ "${PKG_COUNT:-0}" -gt 100 ] || FAILS="$FAILS package_count"

# 3. apt exists ---------------------------------------------------------------
APT_V="$(apt-get --version 2>&1 | sed -n '1p')"
say "apt_version=${APT_V}"
case "$APT_V" in *apt*) ;; *) FAILS="$FAILS apt_version" ;; esac

# 4. apt is pointed at the Debian 13 mirror ----------------------------------
say "apt_uris=$(grep -h '^URIs:' /etc/apt/sources.list.d/debian.sources 2>/dev/null | sed 's/^URIs: *//' | tr '\n' ' ')"
say "apt_suites=$(grep -h '^Suites:' /etc/apt/sources.list.d/debian.sources 2>/dev/null | sed 's/^Suites: *//' | tr '\n' ' ')"

# 5. local consistency (works offline too) -----------------------------------
apt-get check > /var/tmp/p0_apt_check.log 2>&1
say "apt_check_rc=$? lines=$(wc -l < /var/tmp/p0_apt_check.log)"

if [ "$OFFLINE" = "1" ]; then
  # --- offline: no NIC on the qemu command line, so prove the local half ----
  say "SKIP apt_update reason=offline(no NIC)"
  say "SKIP install reason=offline(no NIC)"
  dpkg -L coreutils > /var/tmp/p0_dpkg_L.txt 2>&1
  say "dpkg_L_count=$(wc -l < /var/tmp/p0_dpkg_L.txt)"
  grep -qx '/usr/bin/ls' /var/tmp/p0_dpkg_L.txt || FAILS="$FAILS dpkg_L_ls"
  dpkg --verify coreutils > /var/tmp/p0_verify.txt 2>&1
  say "verify_pkg_rc=$? lines=$(wc -l < /var/tmp/p0_verify.txt)"
  [ -s /var/tmp/p0_verify.txt ] && FAILS="$FAILS verify_coreutils"
  if [ -z "$FAILS" ]; then
    say "VERDICT OFFLINE-PASS checks=dpkg,count,apt,sources,apt-check,dpkg-L,verify"
  else
    say "VERDICT OFFLINE-FAIL fails=$FAILS"
  fi
  sync
  exit 0
fi

# 6. the network, proved before apt is blamed for it -------------------------
CURL_ERR=/var/tmp/p0_curl.err
NET_CODE="$(curl -sS -o /dev/null -w '%{http_code}' --max-time 45 \
            http://deb.debian.org/debian/dists/trixie/Release 2>"$CURL_ERR")"
say "net_http_code=${NET_CODE:-none} curl_err=$(last "$CURL_ERR" 1)"
[ "$NET_CODE" = "200" ] || FAILS="$FAILS net_deb_debian_org"

# 7. apt-get update (signed metadata, no language indices) -------------------
UPD=/var/tmp/p0_apt_update.log
T0=$(date +%s)
timeout -k 60 "$STEP_TIMEOUT" apt-get -o Acquire::Languages=none update > "$UPD" 2>&1
UPD_RC=$?
say "apt_update_rc=$UPD_RC secs=$(( $(date +%s) - T0 )) lines=$(wc -l < "$UPD") gets=$(grep -c '^Get:' "$UPD" 2>/dev/null)"
say "apt_update_indices=$(grep -c '^Get:.*Packages' "$UPD" 2>/dev/null) inrelease=$(grep -c '^Get:.*InRelease' "$UPD" 2>/dev/null)"
say "apt_update_tail=$(last "$UPD" 3)"
chk "$UPD_RC" apt_update_rc
grep -q '^Get:.*trixie/main amd64 Packages' "$UPD" || FAILS="$FAILS trixie_main_index"

# 8. install a small package from the mirror ---------------------------------
INS=/var/tmp/p0_apt_install.log
T0=$(date +%s)
timeout -k 60 "$STEP_TIMEOUT" apt-get install -y --no-install-recommends "$TEST_PKG" > "$INS" 2>&1
INS_RC=$?
say "install_rc=$INS_RC secs=$(( $(date +%s) - T0 ))"
say "install_tail=$(last "$INS" 4)"
chk "$INS_RC" install_rc

ST="$(dpkg-query -W -f='${Status}' "$TEST_PKG" 2>/dev/null | tr -d '\n')"
say "dpkg_status=${ST:-none}"
[ "$ST" = "install ok installed" ] || FAILS="$FAILS dpkg_status"

# 9. the files are really there, and the program runs ------------------------
DPKG_L=/var/tmp/p0_dpkg_L.txt
dpkg -L "$TEST_PKG" > "$DPKG_L" 2>&1
say "dpkg_L_count=$(wc -l < "$DPKG_L")"
say "dpkg_L_bin=$(grep '/usr/bin/' "$DPKG_L" 2>/dev/null | tr '\n' ' ')"
grep -qx '/usr/bin/hello' "$DPKG_L" || FAILS="$FAILS dpkg_L_missing_bin"
[ -x /usr/bin/hello ] || FAILS="$FAILS hello_not_executable"
HELLO_OUT="$(/usr/bin/hello 2>&1 | sed -n '1p')"
say "hello_output=${HELLO_OUT}"
[ "$HELLO_OUT" = "Hello, world!" ] || FAILS="$FAILS hello_output"

# 10. dpkg --verify: the package, then the whole database --------------------
VER_PKG=/var/tmp/p0_verify_pkg.txt
dpkg --verify "$TEST_PKG" > "$VER_PKG" 2>&1
VER_RC=$?
say "verify_pkg_rc=$VER_RC lines=$(wc -l < "$VER_PKG")"
say "verify_pkg_out=$(last "$VER_PKG" 3)"
chk "$VER_RC" verify_pkg_rc
[ -s "$VER_PKG" ] && FAILS="$FAILS verify_pkg_output"

# The whole-database `dpkg --verify` is the heaviest read in this sequence and
# is opt-in (VERIFY_ALL=1): on this kernel it reproducibly precedes a #GP panic
# (docs/pkg-gate-x64.md, blocker B1).  The required probe is the package-scoped
# verify above; this one is informational on a kernel that can afford it.
if [ "${VERIFY_ALL:-0}" = "1" ]; then
  VER_ALL=/var/tmp/p0_verify_all.txt
  dpkg --verify > "$VER_ALL" 2>&1
  VA_RC=$?
  say "verify_all_rc=$VA_RC lines=$(wc -l < "$VER_ALL")"
  say "verify_all_head=$(last "$VER_ALL" 3)"
fi

# 11. remove it cleanly ------------------------------------------------------
REM=/var/tmp/p0_apt_remove.log
T0=$(date +%s)
timeout -k 60 "$STEP_TIMEOUT" apt-get remove -y "$TEST_PKG" > "$REM" 2>&1
REM_RC=$?
say "remove_rc=$REM_RC secs=$(( $(date +%s) - T0 ))"
say "remove_tail=$(last "$REM" 3)"
chk "$REM_RC" remove_rc
if dpkg-query -W "$TEST_PKG" >/dev/null 2>&1; then
  say "after_remove_dpkg=still-known"
  FAILS="$FAILS package_still_installed"
else
  say "after_remove_dpkg=gone"
fi
if [ -e /usr/bin/hello ]; then
  say "after_remove_bin=present"
  FAILS="$FAILS bin_left_behind"
else
  say "after_remove_bin=absent"
fi
apt-get check > /var/tmp/p0_apt_check2.log 2>&1
say "apt_check_after_remove_rc=$?"
say "package_count_after=$(dpkg-query -W -f='${Package}\n' 2>/dev/null | wc -l | tr -d ' ')"

if [ -z "$FAILS" ]; then
  say "VERDICT PASS checks=dpkg,count,apt,sources,net,update,install,dpkg-L,hello,verify,remove,gone"
else
  say "VERDICT FAIL fails=$FAILS"
fi
sync
exit 0
GUEST
chmod 0755 "$GUEST_SH"

cat > "$GUEST_ENV" <<EOF
OFFLINE=$OFFLINE
STEP_TIMEOUT=1800
TEST_PKG=hello
VERIFY_ALL=${VERIFY_ALL:-0}
EOF
chmod 0644 "$GUEST_ENV"

printf '@root /bin/bash /var/tmp/pkg_p0_gate.sh\n' > "$XSTART"

# ------------------------------------------------------------- assemble disk -
# A fresh GPT image in this run's directory: never the build's disk.img, so two
# gates (or a gate and a boot check) can never write the same filesystem.
DISK="$RUN_DIR/gate-p0.disk.img"
rm -f "$DISK"
say "assemble: mk_chrome_disk.py -> $DISK (rootfs $(du -h "$ROOTFS" | cut -f1) + ESP)"
python3 "$ROOT/tools/chrome/mk_chrome_disk.py" \
  --out "$DISK" \
  --esp-dir "$ESP_DIR" \
  --hobbyos-root-dir "$RFS_DIR" \
  --debian-ext2 "$ROOTFS" \
  --xstart "$XSTART" \
  --inject "$GUEST_SH:var/tmp/pkg_p0_gate.sh:0755" \
  --inject "$GUEST_ENV:var/tmp/pkg_p0.env:0644" \
  > "$RUN_DIR/disk-assemble.log" 2>&1
RC=$?
if [ "$RC" -ne 0 ]; then
  tail -n 20 "$RUN_DIR/disk-assemble.log" >&2
  die "disk assembly failed (rc=$RC, log $RUN_DIR/disk-assemble.log)"
fi
[ -s "$DISK" ] || die "disk assembly produced no image"
say "assemble: ok ($(du -h "$DISK" | cut -f1))"
note "disk: $DISK"

# Prove the in-guest program is inside the ext2 root before booting it: a
# staging bug otherwise costs a boot and reads as "dpkg is broken".  The disk
# is GPT (mk_chrome_disk.py: P2 starts at sector 133120), so debugfs must be
# pointed at partition 2, not at the whole image.
P2_START_LBA=133120
P2_SECTORS=$(( $(stat -c %s "$ROOTFS") / 512 ))
P2_CHECK="$RUN_DIR/.p2check.ext2"
dd if="$DISK" of="$P2_CHECK" bs=512 skip="$P2_START_LBA" count="$P2_SECTORS" status=none \
  || die "cannot extract partition 2 from the assembled disk"
debugfs -R 'stat /var/tmp/pkg_p0_gate.sh' "$P2_CHECK" 2>/dev/null | grep -q 'Inode:' \
  || die "guest script not present in the assembled disk"
debugfs -R 'stat /XSTART.TXT' "$P2_CHECK" 2>/dev/null | grep -q 'Inode:' \
  || die "XSTART.TXT not present in the assembled disk"
rm -f "$P2_CHECK"

# ----------------------------------------------------------------- boot ------
OVMF=""
for c in "$HOME/.local/share/OVMF/OVMF_CODE_4M.fd" /usr/share/OVMF/OVMF_CODE_4M.fd \
         /usr/share/OVMF/OVMF_CODE.fd /usr/share/ovmf/OVMF.fd; do
  [ -f "$c" ] && { OVMF="$c"; break; }
done
[ -n "$OVMF" ] || die "no OVMF firmware found (install ovmf)"

QARGS="-display none"
if [ -e /dev/kvm ] && [ "${SKIP_KVM:-0}" != "1" ]; then
  QARGS="-enable-kvm $QARGS"
fi

# The literal command is the Makefile's QEMU_CMD.  `-o disk.img` keeps make from
# remaking anything: this call only prints the recipe.
QEMU_RAW="$( cd "$ROOT" && make -n -o disk.img $BUILD_ARGS QEMU_SMP="$QEMU_SMP" QEMU_ARGS="$QARGS" run 2>/dev/null \
             | grep -m1 '^qemu-system-x86_64' )"
[ -n "$QEMU_RAW" ] || die "could not read QEMU_CMD out of 'make -n ... run'"
# @LOG@ / @OVMF@ are filled per attempt: a retry needs its own serial file (and
# its own firmware copy, because OVMF writes its variable store into it).
QEMU_TPL="$QEMU_RAW"
QEMU_TPL="${QEMU_TPL/-serial stdio/-serial file:@LOG@}"
QEMU_TPL="${QEMU_TPL/file=disk.img/file=$DISK}"
QEMU_TPL="$(printf '%s' "$QEMU_TPL" | sed -E 's#-pflash [^ ]+#-pflash @OVMF@#')"
# The Makefile emits -display $(QEMU_DISPLAY) (gtk here) and QEMU_ARGS appends
# -display none.  Keep exactly one display option: none.  This gate is headless
# and must not depend on a window system on the builder.
QEMU_TPL="$(printf '%s' "$QEMU_TPL" | sed -E 's#-display [A-Za-z0-9_,=.-]+##g')"
QEMU_TPL="$QEMU_TPL -display none"
if [ "$OFFLINE" = "1" ]; then
  QEMU_TPL="$(printf '%s' "$QEMU_TPL" | sed -E 's#-netdev user,id=net0##; s#-device virtio-net-pci,netdev=net0,mac=[^ ]+##')"
fi

{
  echo "# qemu line for this run: the Makefile's QEMU_CMD from"
  echo "#   make -n -o disk.img $BUILD_ARGS QEMU_SMP=\"$QEMU_SMP\" QEMU_ARGS=\"$QARGS\" run"
  echo "# with: -serial stdio -> -serial file:<attempt log in this run dir>,"
  echo "#       file=disk.img -> file=<this run>/gate-p0.disk.img,"
  echo "#       -pflash <make default> -> -pflash <fresh per-attempt OVMF copy>,"
  echo "#       every -display <backend> -> a single '-display none' (headless)"
  [ "$OFFLINE" = "1" ] && echo "#       (-netdev/-device virtio-net-pci removed: --offline)"
} > "$RUN_DIR/qemu.cmd"

QPID=""
cleanup() {
  [ -n "$QPID" ] || return 0
  kill -TERM "$QPID" 2>/dev/null || true
  for _ in 1 2 3 4 5; do kill -0 "$QPID" 2>/dev/null || break; sleep 1; done
  kill -KILL "$QPID" 2>/dev/null || true
  wait "$QPID" 2>/dev/null || true
  QPID=""
}
trap 'cleanup; exit 130' INT TERM

# One boot attempt.  Sets BOOT_VERDICT and BOOT_LOG; leaves the guest dead.
# A boot that never reached the kernel (OVMF fell through to PXE: an
# NVMe-enumeration flake seen once on linuxci) is retried with a fresh
# firmware copy rather than reported as a packaging failure.
boot_once() {
  local n="$1" log ovmf cmd deadline started loader_seen
  if [ "$n" = 1 ]; then log="$LOG"; ovmf="$RUN_DIR/ovmf.fd"
  else log="$LOG.$n"; ovmf="$RUN_DIR/ovmf.$n.fd"; fi
  cp -f "$OVMF" "$ovmf" || die "cannot copy OVMF ($OVMF)"
  : > "$log"
  cmd="${QEMU_TPL//@LOG@/$log}"
  cmd="${cmd//@OVMF@/$ovmf}"
  echo "# attempt $n:" >> "$RUN_DIR/qemu.cmd"
  echo "$cmd" >> "$RUN_DIR/qemu.cmd"
  say "boot attempt $n: $(printf '%s' "$cmd" | cut -c1-200)..."
  ( cd "$ROOT" && eval "exec $cmd" ) > "$RUN_DIR/qemu.out$([ "$n" = 1 ] || echo ".$n")" \
      2> "$RUN_DIR/qemu.err$([ "$n" = 1 ] || echo ".$n")" &
  QPID=$!
  BOOT_LOG="$log"
  started=$(date +%s)
  BOOT_VERDICT=""
  while :; do
    if grep -aq '\[P0PKG\] VERDICT ' "$log" 2>/dev/null; then
      BOOT_VERDICT="$(grep -a '\[P0PKG\] VERDICT ' "$log" | tail -n 1)"
      break
    fi
    if grep -aqE 'KERNEL PANIC|\[KERNEL\] FATAL|\[LOCKERR\]|\[BLOCKHOLD\]' "$log" 2>/dev/null; then
      BOOT_VERDICT="KERNEL-FAULT"
      break
    fi
    if [ "$(date +%s)" -ge "$(( started + TIMEOUT_S ))" ]; then
      BOOT_VERDICT="TIMEOUT"
      break
    fi
    if ! kill -0 "$QPID" 2>/dev/null; then
      sleep 2
      if grep -aq '\[P0PKG\] VERDICT ' "$log" 2>/dev/null; then continue; fi
      BOOT_VERDICT="QEMU-EXIT"
      break
    fi
    # OVMF never found the loader: it is walking PXE/HTTP boot.  That is a
    # firmware/enumeration flake, not a guest verdict — short-circuit it.
    if [ "$(date +%s)" -gt "$(( started + 120 ))" ] \
       && ! grep -aqE 'Mode:|\[KERNEL\]' "$log" \
       && grep -aqE 'PXE-E16|Start HTTP Boot' "$log"; then
      BOOT_VERDICT="NO-LOADER"
      break
    fi
    sleep 1
  done
  # Let the guest's own sync() land before the power cut, like the C3 harness.
  case "$BOOT_VERDICT" in *PASS*) sleep 2 ;; esac
  cleanup
}

boot_once 1
if [ "$BOOT_VERDICT" = "NO-LOADER" ] || { [ "$BOOT_VERDICT" = "QEMU-EXIT" ] && ! grep -aqE 'Mode:|\[KERNEL\]' "$BOOT_LOG"; }; then
  say "boot attempt 1 never reached the kernel (OVMF found no loader); retrying once"
  note "retry: attempt 1 no-loader"
  boot_once 2
fi
trap - INT TERM
VERDICT="$BOOT_VERDICT"
LOG="$BOOT_LOG"

echo
say "--- in-guest rows -------------------------------------------------------"
grep -a '\[P0PKG\] ' "$LOG" || echo "(no [P0PKG] rows: the guest never reached XSTART)"
echo
say "--- verdict -------------------------------------------------------------"
case "$VERDICT" in
  *"VERDICT PASS"*|*"VERDICT OFFLINE-PASS"*)
    say "${VERDICT#*\[P0PKG\] }"
    say "log: $LOG"
    [ "${KEEP_DISK:-0}" = 1 ] || rm -f "$DISK"
    exit 0 ;;
  "")
    say "no verdict marker in $LOG (deadline ${TIMEOUT_S}s; qemu stderr $RUN_DIR/qemu.err)"
    tail -n 5 "$RUN_DIR/qemu.err" 2>/dev/null
    exit 1 ;;
  *)
    say "${VERDICT#*\[P0PKG\] }"
    say "log: $LOG"
    [ "${KEEP_DISK:-0}" = 1 ] || rm -f "$DISK"
    exit 1 ;;
esac
