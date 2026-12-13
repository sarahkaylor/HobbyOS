#!/usr/bin/env bash
# tools/pkg/gate_gp_x64.sh — Gate GP (packaging blocker B1): the x86_64 kernel
# #GP (vector 13) that panics during sustained dpkg/apt filesystem I/O while
# SIGPIPE-killed children are being reaped.
#
# ONE boot, ONE in-guest program.  The program runs two things at once:
#
#   * a SIGPIPE churn loop — `dpkg --version | head -n 1` and
#     `yes | head -n 1` — i.e. a reader that closes the pipe after one line, so
#     the writer is killed by SIGPIPE mid-write.  Every iteration prints
#     `[GP] iter=<n>` BEFORE the pipes run, so the last row in a panicking log
#     names the iteration that was in flight.
#   * a dpkg/apt filesystem I/O worker — `dpkg --verify` over the whole
#     package database, read churn over /var/lib/dpkg/info, and a
#     write+rename churn inside /var/lib/dpkg — printing `[GP] io ...` rows.
#
# The verdict is a marker in the serial log, never qemu's exit code:
#   [GP] VERDICT PASS ...   -> exit 0  (no panic: this is the green gate)
#   Vector: 13 / [BADVEC] / [KERNEL] FATAL -> exit 1 (RED: the bug happened)
# A boot that reaches neither is exit 2 (no evidence either way).
#
# Ingredients are flags, because the correlation (early-closing pipe) is what
# the packaging lane measured and each ingredient has to be separable:
#   --prog pipes     dpkg/apt I/O worker + `| head -n 1` churn   (default)
#   --prog sed       dpkg/apt I/O worker + `| sed -n 1p` churn   (drains, no SIGPIPE;
#                    the yes-arm swaps yes->`seq 1 20000`, because a draining
#                    reader never stops an infinite writer)
#   --prog churn     `| head -n 1` churn only, no I/O worker
#   --prog io        I/O worker only, no churn loop
#   --prog dpkghead  `dpkg --version | head -n 1` only, no I/O worker
#   --prog yeshead   `yes | head -n 1` only, no I/O worker
#
# Usage:
#   tools/pkg/gate_gp_x64.sh [--iters N] [--prog NAME] [--timeout S]
#                            [--log PATH] [--rootfs PATH] [--smp N]
#                            [--no-build] [--keep-disk] [--with-apt]
#
#   --iters N      churn iterations for this boot (default 300)
#   --prog NAME    one of the variants above (default pipes)
#   --timeout S    host deadline for the single boot attempt (default 1800)
#   --log PATH     serial log path (default
#                  evidence/pkg-gp/<UTC>-<rev>-<prog>-i<N>-s<SMP>/serial.log;
#                  an existing path is never overwritten: .N is appended)
#   --rootfs PATH  Debian 13 amd64 ext2 rootfs (default: the pre-built one at
#                  /var/tmp/pkg-gate-rootfs/debian13-amd64-rootfs.ext2)
#   --smp N        guest vCPUs (default 4; the Makefile's own default is 8)
#   --no-build     reuse the tree's hobbyos.elf/disk.img (refuses a stale ELF)
#   --keep-disk    keep the assembled guest disk after the run
#   --with-apt     also run `apt-get update` in the I/O worker (needs a NIC)
#
# Discipline (same rules as tools/pkg/gate_p0_x64.sh):
#   * each run owns a fresh directory; the serial log path is unique
#   * the guest disk is assembled before the boot and never written while qemu
#     owns it (staging and booting never overlap)
#   * the qemu command is the Makefile's own QEMU_CMD read out of `make -n`
#   * TERM first, then KILL: a wedged guest cannot outlive --timeout
#   * the kernel that is booted is the one this run built: `file hobbyos.elf`
#     must say ELF32/Intel-80386 (the x64 kernel is deliberately ELF32)
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
HOST_OS="$(uname -s)"

ITERS=300
PROG=pipes
TIMEOUT_S=1800
LOG_ARG=""
ROOTFS_ARG=""
QEMU_SMP="${QEMU_SMP:-4}"
NO_BUILD=0
KEEP_DISK=0
WITH_APT=0

usage() {
  sed -n '2,55p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
  exit "${1:-0}"
}

while [ $# -gt 0 ]; do
  case "$1" in
    --iters)    ITERS="$2"; shift 2 ;;
    --prog)     PROG="$2"; shift 2 ;;
    --timeout)  TIMEOUT_S="$2"; shift 2 ;;
    --log)      LOG_ARG="$2"; shift 2 ;;
    --rootfs)   ROOTFS_ARG="$2"; shift 2 ;;
    --smp)      QEMU_SMP="$2"; shift 2 ;;
    --no-build) NO_BUILD=1; shift ;;
    --keep-disk) KEEP_DISK=1; shift ;;
    --with-apt) WITH_APT=1; shift ;;
    -h|--help)  usage 0 ;;
    *) echo "gate_gp_x64: unknown option: $1" >&2; usage 2 ;;
  esac
done

case "$PROG" in
  pipes|sed|churn|io|dpkghead|yeshead) ;;
  *) echo "gate_gp_x64: --prog must be pipes|sed|churn|io|dpkghead|yeshead" >&2; exit 2 ;;
esac
case "$PROG" in
  pipes|sed|churn) DO_CHURN=1 ;;
  *) DO_CHURN=0 ;;
esac
case "$PROG" in
  pipes|sed|io) DO_IO=1 ;;
  *) DO_IO=0 ;;
esac
# Which pipes the churn loop runs, and whether the reader drains (sed) or
# closes early (head).  `sed` is the control for the SIGPIPE ingredient.
CHURN_DPKG=0
CHURN_YES=0
READER=head
case "$PROG" in
  pipes|churn) CHURN_DPKG=1; CHURN_YES=1 ;;
  sed)         CHURN_DPKG=1; CHURN_YES=1; READER=sed ;;
  dpkghead)    CHURN_DPKG=1 ;;
  yeshead)     CHURN_YES=1 ;;
esac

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
  RUN_DIR="$ROOT/evidence/pkg-gp/$STAMP-$REV-$PROG-i$ITERS-s$QEMU_SMP"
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

say()  { printf '[gate-gp] %s\n' "$*"; }
die()  { printf '[gate-gp] FAIL: %s\n' "$*" >&2; exit 2; }
note() { printf '[gate-gp] %s\n' "$*" >> "$RUN_DIR/gate.log"; }

say "run dir: $RUN_DIR"
say "serial:  $LOG"
say "tree:    $ROOT ($REV)"
say "config:  prog=$PROG iters=$ITERS smp=$QEMU_SMP apt=$WITH_APT deadline=${TIMEOUT_S}s"
note "=== gate_gp_x64 $STAMP rev=$REV prog=$PROG iters=$ITERS smp=$QEMU_SMP apt=$WITH_APT ==="

# ---------------------------------------------------------------- preflight --
for c in qemu-system-x86_64 python3 debugfs e2fsck dumpe2fs make file dd; do
  command -v "$c" >/dev/null 2>&1 || die "missing required tool: $c"
done
[ -f "$ROOT/tools/chrome/mk_chrome_disk.py" ] || die "missing tools/chrome/mk_chrome_disk.py"
[ -f "$ROOT/Makefile" ] || die "not a HobbyOS tree: $ROOT has no Makefile"

JOBS="${JOBS:-$(nproc 2>/dev/null || echo 8)}"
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

# The kernel that boots must be the one just built, for THIS arch.  The x64
# kernel is deliberately ELF32/Intel-80386 (multiboot1); an "ELF64/x86-64"
# answer here means a stale cross-arch build, not a fix.
ELF_DESC="$(file -b "$ROOT/hobbyos.elf")"
say "elf:  ${ELF_DESC:0:72}"
case "$ELF_DESC" in
  *"ELF 32-bit"*"Intel 80386"*|*"ELF 32-bit"*"Intel i386"*) : ;;
  *) die "hobbyos.elf is not ELF32/Intel-80386: $ELF_DESC" ;;
esac
note "elf=$ELF_DESC"

ESP_DIR="$ROOT/obj/intel/esp_stage"
RFS_DIR="$ROOT/obj/intel/rootfs_stage"
[ -f "$ESP_DIR/EFI/BOOT/BOOTX64.EFI" ] || die "no $ESP_DIR/EFI/BOOT/BOOTX64.EFI (ESP not staged)"
[ -f "$RFS_DIR/XSESSION.BIN" ] || die "no $RFS_DIR/XSESSION.BIN (desktop userland not staged)"

# ------------------------------------------------------------------- rootfs --
if [ -n "$ROOTFS_ARG" ]; then
  ROOTFS="$ROOTFS_ARG"
else
  ROOTFS=""
  for c in /var/tmp/pkg-gate-rootfs/debian13-amd64-rootfs.ext2 \
           "$ROOT/evidence/pkg-x64/debian13-amd64-rootfs.ext2"; do
    [ -f "$c" ] && { ROOTFS="$c"; break; }
  done
  [ -n "$ROOTFS" ] || die "no Debian 13 amd64 rootfs (pass --rootfs PATH)"
fi
[ -f "$ROOTFS" ] || die "--rootfs $ROOTFS does not exist"
say "rootfs: $ROOTFS (supplied)"

FEATURES="$(dumpe2fs -h "$ROOTFS" 2>/dev/null | sed -n 's/^Filesystem features: *//p')"
say "rootfs features: $FEATURES"
for f in $FEATURES; do
  case "$f" in
    filetype|sparse_super|large_file) ;;
    *) die "rootfs has ext2 feature '$f' outside the HobbyOS RW allowlist" ;;
  esac
done

# ----------------------------------------------------------- guest staging ---
GUEST_SH="$RUN_DIR/gp_gate.sh"
GUEST_ENV="$RUN_DIR/gp_gate.env"
XSTART="$RUN_DIR/xstart.txt"

cat > "$GUEST_SH" <<'GUEST'
#!/bin/bash
# gp_gate.sh — Gate GP in-guest program (staged by tools/pkg/gate_gp_x64.sh).
# Runs once as root from /XSTART.TXT.  Two concurrent parts: a SIGPIPE child
# churn loop and a dpkg/apt filesystem I/O worker.  Every row starts "[GP]".
set -u
TAG='[GP]'
say() { printf '%s %s\n' "$TAG" "$*"; }
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export DEBIAN_FRONTEND=noninteractive LC_ALL=C HOME=/root

ITERS=@ITERS@
PROG=@PROG@
DO_CHURN=@DO_CHURN@
DO_IO=@DO_IO@
CHURN_DPKG=@CHURN_DPKG@
CHURN_YES=@CHURN_YES@
READER=@READER@
WITH_APT=@WITH_APT@

mkdir -p /var/tmp/gp
rm -f /var/tmp/gp/stop
say "BEGIN date=$(date -u +%Y-%m-%dT%H:%M:%SZ) prog=$PROG iters=$ITERS apt=$WITH_APT"
say "uname=$(uname -srm 2>&1 | tr -d '\n') pkgs=$(dpkg-query -W -f='${Package}\n' 2>/dev/null | wc -l | tr -d ' ')"

# ---- part 1: dpkg/apt filesystem I/O (background) --------------------------
io_worker() {
  n=0
  while [ ! -e /var/tmp/gp/stop ]; do
    n=$((n+1))
    say "io iter=$n begin secs=$SECONDS verify"
    dpkg --verify > /var/tmp/gp/verify.$n.log 2>&1
    say "io iter=$n verify_rc=$? lines=$(wc -l < /var/tmp/gp/verify.$n.log) secs=$SECONDS"
    # Read churn over the whole dpkg database: every .list/.md5sums file.
    : > /var/tmp/gp/read.log
    for f in /var/lib/dpkg/info/*.list; do
      cat "$f" >> /var/tmp/gp/read.log 2>/dev/null
    done
    say "io iter=$n read_bytes=$(wc -c < /var/tmp/gp/read.log) secs=$SECONDS"
    # Write+rename churn inside /var/lib/dpkg (a live directory dpkg reads).
    cp -f /var/lib/dpkg/status /var/lib/dpkg/status.gp.tmp 2>/dev/null
    mv -f /var/lib/dpkg/status.gp.tmp /var/lib/dpkg/status.gp 2>/dev/null
    ls -l /var/lib/dpkg > /var/tmp/gp/ls.$n.log 2>&1
    rm -f /var/lib/dpkg/status.gp
    if [ "$WITH_APT" = 1 ]; then
      apt-get -o Acquire::Languages=none update > /var/tmp/gp/apt.$n.log 2>&1
      say "io iter=$n apt_update_rc=$? secs=$SECONDS"
    fi
    say "io iter=$n end secs=$SECONDS"
  done
}
if [ "$DO_IO" = 1 ]; then
  io_worker &
  IO_PID=$!
else
  say "io disabled (prog=$PROG)"
  IO_PID=""
fi

# ---- part 2: SIGPIPE child churn (foreground) ------------------------------
# One pipe writer per iteration, with a reader that either closes the pipe
# after one line (head -> EPIPE -> the child dies of SIGPIPE) or drains it
# (sed -n 1p -> no SIGPIPE).  The `iter=<n>` row goes out BEFORE the pipes, so
# the last row in a panicking log names the iteration that was in flight.
i=0
while [ "$i" -lt "$ITERS" ]; do
  i=$((i+1))
  say "iter=$i secs=$SECONDS"
  if [ "$DO_CHURN" = 1 ]; then
    if [ "$CHURN_DPKG" = 1 ]; then
      if [ "$READER" = sed ]; then
        dpkg --version 2>/dev/null | sed -n 1p
      else
        dpkg --version 2>/dev/null | head -n 1
      fi
    fi
    if [ "$CHURN_YES" = 1 ]; then
      if [ "$READER" = sed ]; then
        # A draining reader never stops an infinite writer (`yes | sed -n 1p`
        # runs forever), so the sed arm uses a bounded producer: the same
        # stream, drained to the end, and the writer is NOT killed.
        seq 1 20000 2>/dev/null | sed -n 1p
      else
        yes 2>/dev/null | head -n 1
      fi
    fi
    say "iter=$i done secs=$SECONDS"
  else
    # churn disabled (--prog io): keep the run alive for the I/O worker so the
    # iteration count stays a wall-clock knob in every configuration.
    sleep 1
  fi
done

if [ -n "$IO_PID" ]; then
  : > /var/tmp/gp/stop
  wait "$IO_PID" 2>/dev/null
fi
say "DONE iters=$ITERS secs=$SECONDS"
# A green run proves the guest got to the end of its own program.  The host
# still fails the run if the log carries a panic marker anywhere.
say "VERDICT PASS prog=$PROG iters=$ITERS"
sync
exit 0
GUEST
chmod 0755 "$GUEST_SH"

cat > "$GUEST_ENV" <<EOF
ITERS=$ITERS
PROG=$PROG
DO_CHURN=$DO_CHURN
DO_IO=$DO_IO
CHURN_DPKG=$CHURN_DPKG
CHURN_YES=$CHURN_YES
READER=$READER
WITH_APT=$WITH_APT
EOF
chmod 0644 "$GUEST_ENV"

# The program reads its knobs from the substituted values; the env file is the
# record of what this run actually used (next to the log it belongs to).
sed -i.bak \
  -e "s|^ITERS=@ITERS@|ITERS=$ITERS|" \
  -e "s|^PROG=@PROG@|PROG=$PROG|" \
  -e "s|^DO_CHURN=@DO_CHURN@|DO_CHURN=$DO_CHURN|" \
  -e "s|^DO_IO=@DO_IO@|DO_IO=$DO_IO|" \
  -e "s|^CHURN_DPKG=@CHURN_DPKG@|CHURN_DPKG=$CHURN_DPKG|" \
  -e "s|^CHURN_YES=@CHURN_YES@|CHURN_YES=$CHURN_YES|" \
  -e "s|^READER=@READER@|READER=$READER|" \
  -e "s|^WITH_APT=@WITH_APT@|WITH_APT=$WITH_APT|" "$GUEST_SH"
rm -f "$GUEST_SH.bak"
grep -q '@[A-Z_]*@' "$GUEST_SH" && die "unsubstituted @VAR@ left in $GUEST_SH"

printf '@root /bin/bash /var/tmp/gp_gate.sh\n' > "$XSTART"

# ------------------------------------------------------------- assemble disk -
DISK="$RUN_DIR/gate-gp.disk.img"
rm -f "$DISK"
say "assemble: mk_chrome_disk.py -> $DISK"
python3 "$ROOT/tools/chrome/mk_chrome_disk.py" \
  --out "$DISK" \
  --esp-dir "$ESP_DIR" \
  --hobbyos-root-dir "$RFS_DIR" \
  --debian-ext2 "$ROOTFS" \
  --xstart "$XSTART" \
  --inject "$GUEST_SH:var/tmp/gp_gate.sh:0755" \
  --inject "$GUEST_ENV:var/tmp/gp_gate.env:0644" \
  > "$RUN_DIR/disk-assemble.log" 2>&1
RC=$?
if [ "$RC" -ne 0 ]; then
  tail -n 20 "$RUN_DIR/disk-assemble.log" >&2
  die "disk assembly failed (rc=$RC, log $RUN_DIR/disk-assemble.log)"
fi
[ -s "$DISK" ] || die "disk assembly produced no image"
say "assemble: ok ($(du -h "$DISK" | cut -f1))"

# Prove the in-guest program is inside the ext2 root before spending a boot on
# it: a staging bug otherwise reads as "the guest never started".
P2_START_LBA=133120
P2_SECTORS=$(( $(stat -c %s "$ROOTFS") / 512 ))
P2_CHECK="$RUN_DIR/.p2check.ext2"
dd if="$DISK" of="$P2_CHECK" bs=512 skip="$P2_START_LBA" count="$P2_SECTORS" status=none \
  || die "cannot extract partition 2 from the assembled disk"
debugfs -R 'stat /var/tmp/gp_gate.sh' "$P2_CHECK" 2>/dev/null | grep -q 'Inode:' \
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

QEMU_RAW="$( cd "$ROOT" && make -n -o disk.img $BUILD_ARGS QEMU_SMP="$QEMU_SMP" QEMU_ARGS="$QARGS" run 2>/dev/null \
             | grep -m1 '^qemu-system-x86_64' )"
[ -n "$QEMU_RAW" ] || die "could not read QEMU_CMD out of 'make -n ... run'"
QEMU_TPL="$QEMU_RAW"
QEMU_TPL="${QEMU_TPL/-serial stdio/-serial file:@LOG@}"
QEMU_TPL="${QEMU_TPL/file=disk.img/file=$DISK}"
QEMU_TPL="$(printf '%s' "$QEMU_TPL" | sed -E 's#-pflash [^ ]+#-pflash @OVMF@#')"
QEMU_TPL="$(printf '%s' "$QEMU_TPL" | sed -E 's#-display [A-Za-z0-9_,=.-]+##g')"
QEMU_TPL="$QEMU_TPL -display none"
if [ "$WITH_APT" != 1 ]; then
  QEMU_TPL="$(printf '%s' "$QEMU_TPL" | sed -E 's#-netdev user,id=net0##; s#-device virtio-net-pci,netdev=net0,mac=[^ ]+##')"
fi

{
  echo "# qemu line for this run: the Makefile's QEMU_CMD from"
  echo "#   make -n -o disk.img $BUILD_ARGS QEMU_SMP=\"$QEMU_SMP\" QEMU_ARGS=\"$QARGS\" run"
  echo "# with: -serial stdio -> -serial file:<this run>/serial.log,"
  echo "#       file=disk.img -> file=<this run>/gate-gp.disk.img,"
  echo "#       -pflash <make default> -> -pflash <per-run OVMF copy>,"
  echo "#       every -display <backend> -> a single '-display none' (headless)"
  [ "$WITH_APT" != 1 ] && echo "#       (-netdev/-device virtio-net-pci removed: no NIC)"
} > "$RUN_DIR/qemu.cmd"

QPID=""
PANIC_SEEN=0
PANIC_LOG=""
cleanup() {
  [ -n "$QPID" ] || return 0
  kill -TERM "$QPID" 2>/dev/null || true
  for _ in 1 2 3 4 5; do kill -0 "$QPID" 2>/dev/null || break; sleep 1; done
  kill -KILL "$QPID" 2>/dev/null || true
  wait "$QPID" 2>/dev/null || true
  QPID=""
}
trap 'cleanup; exit 130' INT TERM

PANIC_RE='Vector: 13|\[BADVEC\]|KERNEL PANIC|\[KERNEL\] FATAL'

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
  say "boot attempt $n: $(printf '%s' "$cmd" | cut -c1-160)..."
  ( cd "$ROOT" && eval "exec $cmd" ) > "$RUN_DIR/qemu.out$([ "$n" = 1 ] || echo ".$n")" \
      2> "$RUN_DIR/qemu.err$([ "$n" = 1 ] || echo ".$n")" &
  QPID=$!
  BOOT_LOG="$log"
  started=$(date +%s)
  BOOT_VERDICT=""
  local pass_at=0
  while :; do
    # A panic marker anywhere in this attempt's log is the bug, whether or not
    # the guest also printed its own PASS row (the fault can land in the tail:
    # sync/exit/teardown after the program's last row).
    if grep -aqE "$PANIC_RE" "$log" 2>/dev/null; then
      sleep 1
      BOOT_VERDICT="PANIC"
      break
    fi
    if grep -aq '\[GP\] VERDICT ' "$log" 2>/dev/null; then
      BOOT_VERDICT="$(grep -a '\[GP\] VERDICT ' "$log" | tail -n 1)"
      if [ "$pass_at" = 0 ]; then
        pass_at=$(date +%s)
      elif [ "$(date +%s)" -ge "$(( pass_at + 10 ))" ]; then
        # Grace window: the guest's own sync/exit and the kernel's teardown
        # still run after the marker, and that is exactly where the fault has
        # been landing.  Re-scan once more before believing the PASS.
        break
      fi
    fi
    if [ "$(date +%s)" -ge "$(( started + TIMEOUT_S ))" ]; then
      BOOT_VERDICT="TIMEOUT"
      break
    fi
    if ! kill -0 "$QPID" 2>/dev/null; then
      sleep 2
      if grep -aqE "$PANIC_RE" "$log" 2>/dev/null; then BOOT_VERDICT="PANIC"; break; fi
      if grep -aq '\[GP\] VERDICT ' "$log" 2>/dev/null; then break; fi
      BOOT_VERDICT="QEMU-EXIT"
      break
    fi
    if [ "$(date +%s)" -gt "$(( started + 120 ))" ] \
       && ! grep -aqE 'Mode:|\[KERNEL\]' "$log" \
       && grep -aqE 'PXE-E16|Start HTTP Boot' "$log"; then
      BOOT_VERDICT="NO-LOADER"
      break
    fi
    sleep 1
  done
  if grep -aqE "$PANIC_RE" "$log"; then
    PANIC_SEEN=1
    PANIC_LOG="$log"
    BOOT_VERDICT="PANIC"
  fi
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
if [ "$PANIC_SEEN" = 1 ]; then
  LOG="$PANIC_LOG"
  VERDICT="PANIC"
fi

echo
say "--- in-guest rows (last 30) --------------------------------------------"
grep -a '\[GP\] ' "$LOG" | tail -n 30 || echo "(no [GP] rows: the guest never reached XSTART)"
echo
say "--- panic markers ------------------------------------------------------"
if [ "$PANIC_SEEN" = 1 ]; then
  grep -anE "$PANIC_RE" "$LOG" | head -n 6
  echo
  grep -an -A 12 'Exception in Kernel Mode' "$LOG" | head -n 20
else
  echo "(none)"
fi
echo
say "--- last iteration that started ----------------------------------------"
LAST_ITER="$(grep -a '\[GP\] iter=[0-9]* secs=' "$LOG" | tail -n 1)"
[ -n "$LAST_ITER" ] || LAST_ITER="$(grep -a '\[GP\] iter=' "$LOG" | tail -n 1)"
say "${LAST_ITER:-none}"
echo
say "--- verdict ------------------------------------------------------------"
PANIC_RIP="$(sed -n 's/.*RIP: \(0x[0-9A-Fa-f]*\).*/\1/p' "$LOG" | tail -n 1)"
RATE_NOTE="panic=$([ "$PANIC_SEEN" = 1 ] && echo yes || echo no) rip=${PANIC_RIP:-none}"
note "verdict=$VERDICT $RATE_NOTE"

if [ "$PANIC_SEEN" = 1 ]; then
  say "PANIC: the guest kernel faulted (vector 13 / [BADVEC]) $RATE_NOTE"
  say "last iteration: ${LAST_ITER:-none}"
  say "log: $LOG"
  [ "$KEEP_DISK" = 1 ] || rm -f "$DISK"
  exit 1
fi

case "$VERDICT" in
  *"VERDICT PASS"*)
    say "${VERDICT#*\[GP\] }"
    say "log: $LOG"
    [ "$KEEP_DISK" = 1 ] || rm -f "$DISK"
    exit 0 ;;
  "")
    say "no verdict marker in $LOG (deadline ${TIMEOUT_S}s; qemu stderr $RUN_DIR/qemu.err)"
    tail -n 5 "$RUN_DIR/qemu.err" 2>/dev/null
    exit 2 ;;
  *)
    say "${VERDICT#*\[GP\] } (no [GP] VERDICT row: the guest did not finish its program)"
    say "log: $LOG"
    [ "$KEEP_DISK" = 1 ] || rm -f "$DISK"
    exit 2 ;;
esac
