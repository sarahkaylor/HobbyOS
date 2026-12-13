#!/usr/bin/env bash
# tools/pkg/gate_p0_arm64.sh — P0 package-manager gate: dpkg + apt end-to-end on
# HobbyOS aarch64 against a stock Debian 13 (Trixie, glibc 2.41) arm64 rootfs.
#
# One boot, one program (/boot/P0TEST.SH driven by /WAVE.CFG in MODE=test), so
# every console line in the verdict is attributable to one process.  Probes:
#   1. dpkg --version / --print-architecture / dpkg-query -W | wc -l
#   2. apt-get --version
#   3. apt-get -o Acquire::Languages=none update            (live only)
#   4. curl the package's pool .deb -> dpkg-deb --info / --contents / -f fields
#   5. apt-get install -y --no-install-recommends <pkg> -> dpkg-query -W,
#      dpkg -L, dpkg -S, execute the installed binary
#   6. dpkg --verify (whole DB) and dpkg --verify <pkg>
#   7. apt-get remove -y <pkg> -> dpkg-query must report it absent
#   8. dpkg -i / dpkg -r on the curl-fetched .deb (informational, non-gating)
#   9. offline e2fsck -fn on the ext2 root partition after the boot
#
# The kernel booted is the ELF this run just built, handed to QEMU with -kernel
# (not the copy inside disk.img); `file` is asserted to be ARM aarch64 first.
#
# Success is the marker "[P0] === ALL PASS ===" plus every required probe line.
# QEMU's exit code is not the verdict: the guest self-halts ("System halt") and
# qemu exits 0 even after a failed probe.
#
# Usage:
#   tools/pkg/gate_p0_arm64.sh [--timeout SEC] [--offline] [--accel hvf|tcg]
#                              [--rootfs PATH] [--pkg NAME] [--work-dir DIR]
#                              [--reuse-disk] [--no-build]
#
# Exit: 0 PASS, 1 FAIL, 2 setup/build error.
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

TIMEOUT_S=240
OFFLINE=0
ACCEL=""
ROOTFS_ZST="${ARM64_ROOTFS_ZST:-/tmp/hobbyos-chrome-rootfs/debian13-arm64-rootfs.ext2.zst}"
PKG="hello"
WORK=""
REUSE_DISK=0
DO_BUILD=1
KEEP_DISK=0

usage() {
  cat <<'EOF'
tools/pkg/gate_p0_arm64.sh — dpkg + apt P0 gate on HobbyOS aarch64 (QEMU)

  --timeout SEC    boot deadline (default 240; ARM/HVF boots in ~6 s)
  --offline        skip apt-get update / curl / pool .deb probes
  --accel hvf|tcg  QEMU accel (default: hvf on Darwin-arm64, tcg elsewhere)
  --rootfs PATH    Debian 13 arm64 ext2.zst (default /tmp/hobbyos-chrome-rootfs/...)
  --pkg NAME       small package to install/verify/remove (default: hello)
  --work-dir DIR   scratch + evidence dir (default evidence/pkg-arm64/p0-<runid>)
  --reuse-disk     reuse DIR/disk.img from an earlier run (debug only; no staging)
  --keep-disk      keep disk.img / rootfs.ext2 / p2_after.ext2 (each ~4 GiB)
  --no-build       skip the `make ARCH=arm MODE=test hobbyos.elf` step
  -h, --help       this text

Writes serial.log, gate.log, verdict.json, e2fsck.log under DIR.
Exit 0 = PASS marker seen, 1 = FAIL, 2 = setup/build error.
EOF
  exit "${1:-0}"
}

while [ $# -gt 0 ]; do
  case "$1" in
    --timeout)    TIMEOUT_S="$2"; shift 2 ;;
    --offline)    OFFLINE=1; shift ;;
    --accel)      ACCEL="$2"; shift 2 ;;
    --rootfs)     ROOTFS_ZST="$2"; shift 2 ;;
    --pkg)        PKG="$2"; shift 2 ;;
    --work-dir)   WORK="$2"; shift 2 ;;
    --reuse-disk) REUSE_DISK=1; shift ;;
    --keep-disk)  KEEP_DISK=1; shift ;;
    --no-build)   DO_BUILD=0; shift ;;
    -h|--help)    usage 0 ;;
    *) echo "gate_p0_arm64: unknown argument: $1" >&2; usage 2 ;;
  esac
done

UNAME_SM="$(uname -s)-$(uname -m)"
if [ -z "$ACCEL" ]; then
  if [ "$UNAME_SM" = "Darwin-arm64" ]; then ACCEL="hvf"; else ACCEL="tcg"; fi
fi

RUN_ID="$(date -u +%Y%m%dT%H%M%SZ)-$$"
[ -n "$WORK" ] || WORK="$ROOT/evidence/pkg-arm64/p0-$RUN_ID"
mkdir -p "$WORK" || exit 2
LOG="$WORK/serial.log"          # unique per run: the directory carries the run id
GATE_LOG="$WORK/gate.log"

# Transcript: everything the gate prints also lands next to the serial log.
exec > >(tee "$GATE_LOG") 2>&1

say() { echo "$*"; }
die() { echo "FAIL [pkg-p0]: $*" >&2; echo "  log: $LOG" >&2; exit "${2:-2}"; }

find_tool() {
  local name="$1"; shift
  local p
  for p in "$@"; do [ -n "$p" ] && [ -x "$p" ] && { echo "$p"; return 0; }; done
  command -v "$name" 2>/dev/null && return 0
  return 1
}

OBJCOPY="$(find_tool llvm-objcopy /opt/homebrew/opt/llvm/bin/llvm-objcopy /usr/local/opt/llvm/bin/llvm-objcopy || true)"
E2FSCK="$(find_tool e2fsck /opt/homebrew/opt/e2fsprogs/sbin/e2fsck /usr/local/opt/e2fsprogs/sbin/e2fsck "$HOME/Library/Android/sdk/emulator/bin64/e2fsck" /sbin/e2fsck /usr/sbin/e2fsck || true)"
ZSTD="$(find_tool zstd /opt/homebrew/bin/zstd || true)"
QEMU="$(find_tool qemu-system-aarch64 /opt/homebrew/bin/qemu-system-aarch64 /usr/local/bin/qemu-system-aarch64 || true)"

say "=== pkg-p0 arm64: run $RUN_ID (accel=$ACCEL, offline=$OFFLINE, pkg=$PKG, deadline=${TIMEOUT_S}s) ==="
say "  work dir : $WORK"
say "  serial   : $LOG"

[ -n "$QEMU" ] || die "qemu-system-aarch64 not found"
[ -f "$ROOTFS_ZST" ] || die "missing rootfs archive: $ROOTFS_ZST"
if [ "$REUSE_DISK" = "0" ]; then
  [ -n "$ZSTD" ] || die "zstd not found"
  [ -n "$OBJCOPY" ] || die "llvm-objcopy not found"
else
  [ -f "$WORK/disk.img" ] || die "--reuse-disk but $WORK/disk.img is absent"
  [ -f "$WORK/rootfs.ext2" ] || die "--reuse-disk but $WORK/rootfs.ext2 is absent"
fi

# ---------------------------------------------------------------- 1. build ---
if [ "$DO_BUILD" = "1" ]; then
  JOBS="$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)"
  say "=== 1. building HobbyOS ARCH=arm MODE=test (-j$JOBS) ==="
  if ! make -j"$JOBS" ARCH=arm MODE=test TOOLS_SKIP=1 BROWSER_SKIP=1 hobbyos.elf \
        > "$WORK/build.log" 2>&1; then
    tail -25 "$WORK/build.log" >&2
    die "kernel build failed (see $WORK/build.log)"
  fi
fi
[ -f "$ROOT/hobbyos.elf" ] || die "hobbyos.elf missing after build"

# Cross-arch poisoning guard: a stale x86_64 ELF left by an ARCH=intel build
# would be handed to qemu-system-aarch64 and boot nothing.
FILE_OUT="$(file -b "$ROOT/hobbyos.elf")"
case "$FILE_OUT" in
  *aarch64*) say "  kernel   : $FILE_OUT" ;;
  *) die "hobbyos.elf is not aarch64: $FILE_OUT" ;;
esac

# ------------------------------------------------------ 2. rootfs + stage -----
if [ "$REUSE_DISK" = "1" ]; then
  say "=== 2. reusing $WORK/disk.img (--reuse-disk: no staging, no boot overlap) ==="
else
  say "=== 2. decompressing Debian 13 arm64 ext2 rootfs ==="
  RAW="$WORK/rootfs.ext2"
  "$ZSTD" -d -q -f "$ROOTFS_ZST" -o "$RAW" || die "zstd decompress failed"

  ESP="$WORK/esp"
  rm -rf "$ESP"
  mkdir -p "$ESP/EFI/BOOT" "$ESP/boot"
  "$OBJCOPY" -O binary "$ROOT/hobbyos.elf" "$ESP/boot/hobbyos.bin" || die "objcopy failed"
  cp "$ROOT/bootloader/BOOTAA64.EFI" "$ESP/EFI/BOOT/BOOTAA64.EFI" || die "missing BOOTAA64.EFI"
  cp "$ROOT/bootloader/limine-arm.conf" "$ESP/boot/limine.conf" || die "missing limine-arm.conf"

  # ---- payload: ONE program, every probe, stable [P0] markers --------------
  {
    cat <<'PAYLOAD'
#!/usr/bin/bash
# Generated by tools/pkg/gate_p0_arm64.sh. One process, every package probe.
OFFLINE=@OFFLINE@
PKG=@PKG@
set -u
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export HOME=/root TMPDIR=/tmp LC_ALL=C.UTF-8 DEBIAN_FRONTEND=noninteractive
P="[P0]"
say() { echo "$P $*"; }

say "=== P0 START ==="
say "kernel: $(uname -a)"
say "dpkg-version: $(dpkg --version | head -n 1)"
say "dpkg-arch: $(dpkg --print-architecture)"
say "dpkg-query-count: $(dpkg-query -W -f='${Package}\n' 2>/dev/null | wc -l | tr -d ' ')"
say "dpkg-not-ii-count: $(dpkg-query -W -f='${db:Status-Abbrev}\n' 2>/dev/null | grep -vc '^ii' || true)"
say "apt-version: $(apt-get --version | head -n 1)"

DEB=""
if [ "$OFFLINE" = "0" ]; then
  say "apt-update: BEGIN"
  if apt-get -o Acquire::Languages=none update > /tmp/apt-update.log 2>&1; then
    say "apt-update-rc: 0"
  else
    say "apt-update-rc: $?"
    grep -E '^(E:|W:)' /tmp/apt-update.log | sed -n '1,4p' | sed "s|^|$P apt-update-err: |"
  fi
  say "apt-update-fetched: $(grep -E '^(Fetched|All packages are up to date)' /tmp/apt-update.log | tail -n 1)"
  sed -n '1,4p' /tmp/apt-update.log | sed "s|^|$P apt-update: |"

  FN="$(apt-cache show "$PKG" 2>/dev/null | sed -n 's/^Filename: //p' | head -n 1)"
  say "deb-pool-path: $FN"
  if [ -n "$FN" ]; then
    if curl -fsSL --max-time 90 -o /tmp/probe.deb "https://deb.debian.org/debian/$FN"; then
      DEB=/tmp/probe.deb
      say "deb-curl: $(wc -c < /tmp/probe.deb | tr -d ' ') bytes"
      say "deb-sha256: $(sha256sum /tmp/probe.deb | cut -d' ' -f1)"
      say "deb-info-package: $(dpkg-deb -f /tmp/probe.deb Package)"
      say "deb-info-version: $(dpkg-deb -f /tmp/probe.deb Version)"
      say "deb-info-arch: $(dpkg-deb -f /tmp/probe.deb Architecture)"
      say "deb-info-installed-size-kib: $(dpkg-deb -f /tmp/probe.deb Installed-Size)"
      dpkg-deb --info /tmp/probe.deb > /tmp/deb.info 2>&1
      say "deb-info-rc: $?"
      say "deb-info-head: $(head -n 1 /tmp/deb.info)"
      dpkg-deb --contents /tmp/probe.deb 2>/dev/null | sed -n '1,4p' | sed "s|^|$P deb-contents: |"
    else
      say "deb-curl: FAILED rc=$?"
    fi
  fi
else
  say "apt-update: SKIPPED (offline)"
fi

say "install: BEGIN $PKG"
apt-get install -y --no-install-recommends "$PKG" > /tmp/apt-install.log 2>&1
IRC=$?
say "install-rc: $IRC"
if [ "$IRC" != "0" ]; then
  grep -E '^(E:|W:)' /tmp/apt-install.log | sed -n '1,4p' | sed "s|^|$P install-err: |"
fi
grep -E '^(Selected package|Unpacking|Setting up|The following NEW)' /tmp/apt-install.log \
  | sed -n '1,6p' | sed "s|^|$P install: |"
say "installed-version: $(dpkg-query -W -f='${Version}' "$PKG" 2>/dev/null)"
say "installed-status: $(dpkg-query -W -f='${db:Status-Abbrev}' "$PKG" 2>/dev/null)"
say "dpkg-L-count: $(dpkg -L "$PKG" 2>/dev/null | wc -l | tr -d ' ')"
dpkg -L "$PKG" 2>/dev/null | sed -n '1,10p' | sed "s|^|$P dpkg-L: |"
say "dpkg-S: $(dpkg -S /usr/bin/$PKG 2>/dev/null | head -n 1)"
say "run-installed: $("$PKG" 2>&1 | head -n 1)"

dpkg --verify > /tmp/dpkg-verify.log 2>&1
say "verify-rc: $?"
say "verify-lines: $(wc -l < /tmp/dpkg-verify.log | tr -d ' ')"
sed -n '1,6p' /tmp/dpkg-verify.log | sed "s|^|$P verify: |"
dpkg --verify "$PKG" > /tmp/dpkg-verify-pkg.log 2>&1
say "verify-pkg-rc: $?"
say "verify-pkg-lines: $(wc -l < /tmp/dpkg-verify-pkg.log | tr -d ' ')"
sed -n '1,4p' /tmp/dpkg-verify-pkg.log | sed "s|^|$P verify-pkg: |"

say "remove: BEGIN $PKG"
apt-get remove -y "$PKG" > /tmp/apt-remove.log 2>&1
RRC=$?
say "remove-rc: $RRC"
if [ "$RRC" != "0" ]; then
  grep -E '^(E:|W:)' /tmp/apt-remove.log | sed -n '1,4p' | sed "s|^|$P remove-err: |"
fi
grep -E '^Removing' /tmp/apt-remove.log | sed -n '1,3p' | sed "s|^|$P remove: |"
if dpkg-query -W "$PKG" > /dev/null 2>&1; then
  say "removed-query: still-present"
else
  say "removed-query: absent"
fi
say "dpkg-query-count-after: $(dpkg-query -W -f='${Package}\n' 2>/dev/null | wc -l | tr -d ' ')"

if [ -n "$DEB" ]; then
  say "dpkg-i: BEGIN $DEB (informational)"
  dpkg -i "$DEB" > /tmp/dpkg-i.log 2>&1
  say "dpkg-i-rc: $?"
  grep -E '^(dpkg:|Errors were)' /tmp/dpkg-i.log | sed -n '1,4p' | sed "s|^|$P dpkg-i-log: |"
  say "dpkg-i-status: $(dpkg-query -W -f='${db:Status-Abbrev}' "$PKG" 2>/dev/null)"
  say "dpkg-i-run: $("$PKG" 2>&1 | head -n 1)"
  dpkg -r "$PKG" > /tmp/dpkg-r.log 2>&1
  say "dpkg-r-rc: $?"
  if dpkg-query -W "$PKG" > /dev/null 2>&1; then
    say "dpkg-r-query: still-present"
  else
    say "dpkg-r-query: absent"
  fi
fi

sync
say "=== ALL PASS ==="
PAYLOAD
  } | sed -e "s|@OFFLINE@|$OFFLINE|g" -e "s|@PKG@|$PKG|g" > "$ESP/P0TEST.SH"
  chmod +x "$ESP/P0TEST.SH"
  printf '/usr/bin/bash /boot/P0TEST.SH\n' > "$ESP/WAVE.CFG"

  say "=== 3. staging payload + assembling 4 GiB GPT disk ==="
  python3 "$ROOT/tools/chrome/mk_chrome_disk.py" \
    --out "$WORK/disk.img" \
    --debian-ext2 "$RAW" \
    --esp-dir "$ESP" > "$WORK/mkdisk.log" 2>&1 || {
      tail -20 "$WORK/mkdisk.log" >&2
      die "disk assembly failed"
    }
  tail -1 "$WORK/mkdisk.log" | sed 's/^/  /'
fi

# ------------------------------------------------------------- 4. boot ------
say "=== 4. booting ARCH=arm ($ACCEL, deadline ${TIMEOUT_S}s) ==="
MACH_ARGS=()
if [ "$ACCEL" = "hvf" ]; then
  MACH_ARGS=(-M virt,gic-version=3,highmem=on -cpu host -accel hvf)
else
  MACH_ARGS=(-M virt -cpu cortex-a53 -accel tcg,thread=multi -semihosting)
fi
rm -f "$LOG" "$LOG.qemu.err"

python3 - "$TIMEOUT_S" "$LOG" "$QEMU" "${MACH_ARGS[@]}" \
  -smp 8 -m 16384M \
  -display none -serial "file:$LOG" -action shutdown=poweroff \
  -kernel "$ROOT/hobbyos.elf" \
  -drive "file=$WORK/disk.img,if=none,format=raw,id=hd0" \
  -device virtio-blk-device,drive=hd0 \
  -netdev user,id=net0 \
  -device virtio-net-device,netdev=net0,mac=52:54:00:12:34:56 \
  -audiodev none,id=snd0 \
  -device virtio-sound-device,audiodev=snd0 <<'PY'
import os, signal, subprocess, sys, time

timeout_s = float(sys.argv[1])
log = sys.argv[2]
cmd = sys.argv[3:]
err_path = log + ".qemu.err"

# TERM->KILL escalation: a guest wedged in EL1 (or a spinning vCPU) ignores TERM,
# and a plain wait() then blocks forever, which makes the deadline meaningless.
t0 = time.monotonic()
with open(err_path, "wb") as errf:
    p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=errf)
    seen_pass = seen_fatal = False
    while time.monotonic() - t0 < timeout_s:
        if p.poll() is not None:
            break
        try:
            with open(log, "rb") as fh:
                txt = fh.read().decode("utf-8", "replace")
        except OSError:
            txt = ""
        if "[P0] === ALL PASS ===" in txt:
            seen_pass = True
            time.sleep(2.0)          # let the ext2 flusher commit after the marker
            break
        if "KERNEL PANIC" in txt or "[KERNEL] FATAL" in txt:
            seen_fatal = True
            break
        time.sleep(0.5)

    dt = time.monotonic() - t0
    escalated = False
    if p.poll() is None:
        escalated = True
        p.send_signal(signal.SIGTERM)
        for _ in range(10):
            if p.poll() is not None:
                break
            time.sleep(0.5)
        if p.poll() is None:
            p.send_signal(signal.SIGKILL)
        p.wait()

# A fast guest can print the marker and halt between two 0.5 s polls, so re-read
# the finished log before reporting what was seen.
if os.path.exists(log):
    try:
        final = open(log, "rb").read().decode("utf-8", "replace")
    except OSError:
        final = ""
    seen_pass = seen_pass or "[P0] === ALL PASS ===" in final
    seen_fatal = seen_fatal or "KERNEL PANIC" in final or "[KERNEL] FATAL" in final

print(f"  QEMU {'stopped by TERM->KILL escalation' if escalated else 'exited rc=%s' % p.returncode}"
      f" in {dt:.2f}s (marker={'yes' if seen_pass else 'no'},"
      f" fatal={'yes' if seen_fatal else 'no'})")
try:
    first_err = open(err_path, "rb").read().decode("utf-8", "replace").strip().splitlines()
    if first_err:
        print("  qemu stderr: " + first_err[0])
except OSError:
    pass
PY
QEMU_RC=$?

if [ ! -s "$LOG" ]; then
  die "no serial output at $LOG (qemu rc=$QEMU_RC)"
fi

# ---------------------------------------------------------- 5. verdict ------
say "=== 5. verdict ==="
python3 - "$LOG" "$OFFLINE" "$ACCEL" "$PKG" "$WORK/verdict.json" <<'PY'
import json, re, sys

log, offline, accel, pkg, out_json = sys.argv[1:6]
txt = open(log, "rb").read().decode("utf-8", "replace").replace("\r\n", "\n")
lines = txt.splitlines()

def first(pat, group=0):
    for ln in lines:
        m = re.search(pat, ln)
        if m:
            return m.group(group).strip() if group else ln.strip()
    return ""

# (probe name, must-match regex) — the regex IS the console line that proves it.
required = [
    ("dpkg --version (arm64)",     r"\[P0\] dpkg-version: Debian 'dpkg' package management program version \d+\.\d+\.\d+ \(arm64\)"),
    ("dpkg --print-architecture",  r"\[P0\] dpkg-arch: arm64"),
    ("dpkg-query -W | wc -l",      r"\[P0\] dpkg-query-count: [1-9]\d\d"),
    ("apt-get --version (arm64)",  r"\[P0\] apt-version: apt \d+\.\d+\.\d+ \(arm64\)"),
    ("apt-get install -y",         r"\[P0\] install-rc: 0"),
    ("installed pkg registered",   r"\[P0\] installed-status: ii"),
    ("dpkg -L <pkg>",              r"\[P0\] dpkg-L: /usr/bin/" + re.escape(pkg)),
    ("dpkg -S <pkg>",              r"\[P0\] dpkg-S: " + re.escape(pkg) + r": /usr/bin/" + re.escape(pkg)),
    ("installed binary runs",      r"\[P0\] run-installed: Hello, world!"),
    ("dpkg --verify (whole DB)",   r"\[P0\] verify-rc: 0"),
    ("dpkg --verify <pkg> clean",  r"\[P0\] verify-pkg-rc: 0"),
    ("dpkg --verify <pkg> silent", r"\[P0\] verify-pkg-lines: 0"),
    ("apt-get remove -y",          r"\[P0\] remove-rc: 0"),
    ("package gone after remove",  r"\[P0\] removed-query: absent"),
    ("payload completed",          r"\[P0\] === ALL PASS ==="),
    ("clean system halt",          r"System halt"),
]
if offline == "0":
    required += [
        ("apt-get update rc=0",    r"\[P0\] apt-update-rc: 0"),
        ("apt-get update fetched", r"\[P0\] apt-update-fetched: (Fetched .* in |All packages are up to date)"),
        ("curl fetched .deb",      r"\[P0\] deb-curl: [1-9]\d* bytes"),
        ("dpkg-deb --info parses", r"\[P0\] deb-info-rc: 0"),
        ("dpkg-deb package field", r"\[P0\] deb-info-package: " + re.escape(pkg)),
        ("dpkg-deb arch field",    r"\[P0\] deb-info-arch: arm64"),
    ]

forbidden = [
    ("kernel fault/crash", r"memory fault|Unhandled Synchronous|KERNEL PANIC|\[KERNEL\] FATAL|Segmentation fault"),
    ("unexpected ENOSYS",  r"\[LCOMPAT\] ENOSYS"),
]

rows, missing = [], []
for name, pat in required:
    ok = re.search(pat, txt) is not None
    rows.append((name, ok, first(pat)))
    if not ok:
        missing.append(name)

bad = []
for name, pat in forbidden:
    if re.search(pat, txt):
        bad.append((name, first(pat)))

print("  %-30s %-6s %s" % ("probe", "state", "console line"))
print("  " + "-" * 108)
for name, ok, line in rows:
    print("  %-30s %-6s %s" % (name, "PASS" if ok else "MISS", line[:160]))

info = {}
for key in ("dpkg-version", "dpkg-query-count", "dpkg-not-ii-count", "apt-version",
            "apt-update-fetched", "deb-pool-path", "deb-curl", "deb-sha256",
            "deb-info-version", "installed-version", "verify-lines",
            "verify-pkg-lines", "dpkg-query-count-after",
            "dpkg-i-rc", "dpkg-i-status", "dpkg-r-rc", "dpkg-r-query"):
    info[key] = first(r"\[P0\] " + re.escape(key) + r": (.*)$", 1)

verdict = "PASS" if not missing and not bad else "FAIL"
json.dump({"verdict": verdict, "accel": accel, "offline": offline == "1", "pkg": pkg,
           "log": log, "missing": missing,
           "forbidden": [{"name": n, "line": l} for n, l in bad],
           "info": info,
           "matrix": [{"probe": n, "ok": ok, "line": l} for n, ok, l in rows]},
          open(out_json, "w"), indent=1)

if bad:
    for n, l in bad:
        print(f"  FORBIDDEN {n}: {l}", file=sys.stderr)
if missing:
    print(f"  missing probes: {', '.join(missing)}", file=sys.stderr)
    print("  --- last 25 console lines ---", file=sys.stderr)
    for ln in lines[-25:]:
        print("  | " + ln, file=sys.stderr)
    sys.exit(1)
v = info.get("installed-version", "?")
print(f"PASS [pkg-p0/{accel}]: dpkg+apt end-to-end on Debian 13 arm64 "
      f"({info.get('dpkg-query-count','?')} pkgs, install/verify/remove of {pkg} {v}, "
      f"dpkg --verify clean)")
PY
VERDICT_RC=$?

# ------------------------------------------------------------- 6. fsck ------
if [ -n "$E2FSCK" ] && [ -f "$WORK/disk.img" ] && [ -f "$WORK/rootfs.ext2" ]; then
  say "=== 6. offline e2fsck -fn on ext2 Partition 2 ==="
  RAW_BYTES="$(stat -f%z "$WORK/rootfs.ext2" 2>/dev/null || stat -c%s "$WORK/rootfs.ext2")"
  python3 - "$WORK/disk.img" "$WORK/p2_after.ext2" "$RAW_BYTES" <<'PY'
import sys
src, dst, n = sys.argv[1], sys.argv[2], int(sys.argv[3])
with open(src, "rb") as sf, open(dst, "wb") as df:
    sf.seek(133120 * 512)
    rem = n
    while rem > 0:
        c = sf.read(min(rem, 4 * 1024 * 1024))
        if not c:
            break
        df.write(c)
        rem -= len(c)
PY
  if "$E2FSCK" -fn "$WORK/p2_after.ext2" > "$WORK/e2fsck.log" 2>&1; then
    say "  e2fsck: clean"
  else
    say "  e2fsck: NOT CLEAN (see $WORK/e2fsck.log)"
    sed -n '1,20p' "$WORK/e2fsck.log" | sed 's/^/  | /'
    VERDICT_RC=1
  fi
else
  say "  (e2fsck or disk image unavailable; skipping offline fsck)"
fi

say "=== result ==="
say "  serial    : $LOG"
say "  transcript: $GATE_LOG"
say "  verdict   : $WORK/verdict.json"
if [ "$KEEP_DISK" = "1" ] || [ "$REUSE_DISK" = "1" ]; then
  say "  kept      : disk.img / rootfs.ext2 / p2_after.ext2 (--keep-disk/--reuse-disk)"
else
  # Evidence is the log, not the disk: three 4 GiB intermediates per run add up.
  rm -f "$WORK/rootfs.ext2" "$WORK/p2_after.ext2" "$WORK/disk.img"
  say "  pruned    : disk.img rootfs.ext2 p2_after.ext2 (use --keep-disk to retain)"
fi
if [ "$VERDICT_RC" -eq 0 ]; then
  say "PASS [pkg-p0/$ACCEL]: gate green (marker '[P0] === ALL PASS ===' present)."
  exit 0
fi
say "FAIL [pkg-p0/$ACCEL]: gate red; see $LOG" >&2
exit 1
