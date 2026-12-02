#!/usr/bin/env bash
# tools/gate/t3_arm64_c2_ipc_probe.sh — ARM64 Gate C2 IPC/Scale/Setsid probe.
#
# Compiles src/user/linux_probe_c2_ipc.c for Debian 13 (Trixie, glibc 2.41)
# AArch64, boots HobbyOS ARCH=arm (HVF on Apple Silicon, TCG elsewhere), and
# verifies ALL 21 live Gate C2 checks:
#   C1..C4:  EPOLLET, EPOLLONESHOT, EPOLLRDHUP
#   C5:      real inotify + epoll + rm_watch
#   C6..C8:  AF_UNIX SO_PEERCRED, SCM_CREDENTIALS + SCM_RIGHTS memfd, MSG_PEEK
#   C9:      MADV_WIPEONFORK / MADV_KEEPONFORK
#   C10:     cross-process MAP_SHARED futex (!FUTEX_PRIVATE_FLAG)
#   C11:     getrandom flags (GRND_NONBLOCK/RANDOM/INSECURE + EINVAL checks)
#   C12:     clone3(CLONE_PIDFD) + pidfd_open + waitid(P_PIDFD) + getpgrp
#   C13:     faccessat2 + fstatfs magics (pipe/sock/anon/tmpfs)
#   C14:     recvmmsg + sendmmsg + sendfile + copy_file_range + sync_file_range
#   C15:     virtual /dev/shm, /dev/fd, /etc/resolv.conf, /proc/*
#   C16:     scale stress (500 concurrent sockets + 550 concurrent threads)
#   C17..C20: SO_PEERCRED non-root + anti-spoof, inotify chroot, PID-ns isolation, /dev/fd readdir
#   C21:     POSIX fork()+setsid() succeeds; 2nd setsid() fails -EPERM
#
# Env:
#   ARM64_SYSROOT  Debian 13 arm64 sysroot (default /tmp/arm64-trixie-sysroot/root)
#   ARM_ACCEL      hvf | tcg (default: hvf on Darwin-arm64, tcg elsewhere)
#   C2_WORK        scratch dir (default /tmp/arm64-c2-ipc-probe)
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
SYS="${ARM64_SYSROOT:-/tmp/arm64-trixie-sysroot/root}"
WORK="${C2_WORK:-/tmp/arm64-c2-ipc-probe}"

UNAME_SM="$(uname -s)-$(uname -m)"
if [ -z "${ARM_ACCEL:-}" ]; then
  if [ "$UNAME_SM" = "Darwin-arm64" ]; then
    ARM_ACCEL="hvf"
  else
    ARM_ACCEL="tcg"
  fi
fi

CLANG=""
OBJCOPY=""
for d in /opt/homebrew/opt/llvm/bin /usr/local/opt/llvm/bin /usr/bin; do
  if [ -z "$CLANG" ] && [ -x "$d/clang" ]; then CLANG="$d/clang"; fi
  if [ -z "$OBJCOPY" ] && [ -x "$d/llvm-objcopy" ]; then OBJCOPY="$d/llvm-objcopy"; fi
done
[ -n "$CLANG" ] || CLANG="$(command -v clang)"
[ -n "$OBJCOPY" ] || OBJCOPY="$(command -v llvm-objcopy || command -v objcopy)"

if [ ! -f "$SYS/usr/lib/aarch64-linux-gnu/libc.so.6" ]; then
  echo "t3_arm64_c2_ipc_probe: Debian 13 arm64 sysroot missing at $SYS" >&2
  exit 2
fi

rm -rf "$WORK"
mkdir -p "$WORK/root/lib/aarch64-linux-gnu" "$WORK/root/usr/lib/aarch64-linux-gnu" \
         "$WORK/root/etc" "$WORK/esp/EFI/BOOT" "$WORK/esp/boot"

echo "=== 1. Building C2PROBE.ELF (Debian 13 glibc 2.41 AArch64) ==="
DLIB="$SYS/usr/lib/aarch64-linux-gnu"
"$CLANG" --target=aarch64-linux-gnu --sysroot="$SYS" \
  -isystem "$SYS/usr/include/aarch64-linux-gnu" \
  -isystem "$SYS/usr/include" \
  -O2 -Wall -Wextra -fPIE -pie -nostdlib -nostartfiles -fuse-ld=lld \
  -o "$WORK/root/C2PROBE.ELF" "$ROOT/src/user/linux_probe_c2_ipc.c" \
  "$DLIB/Scrt1.o" "$DLIB/crti.o" "$DLIB/libc_nonshared.a" \
  "$DLIB/libc.so.6" "$DLIB/crtn.o" \
  -Wl,--dynamic-linker=/lib/ld-linux-aarch64.so.1 \
  -Wl,-rpath-link,"$DLIB" -Wl,--build-id=none -Wl,-z,max-page-size=4096

echo "=== 2. Building HobbyOS ARCH=arm MODE=test kernel ==="
make -C "$ROOT" -j"$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)" \
  ARCH=arm MODE=test hobbyos.elf > "$WORK/kernel_build.log" 2>&1 || {
    echo "t3_arm64_c2_ipc_probe: kernel build FAILED" >&2
    tail -30 "$WORK/kernel_build.log" >&2
    exit 2
  }
"$OBJCOPY" -O binary "$ROOT/hobbyos.elf" "$WORK/esp/boot/hobbyos.bin"
cp "$ROOT/bootloader/BOOTAA64.EFI" "$WORK/esp/EFI/BOOT/BOOTAA64.EFI"
cp "$ROOT/bootloader/limine-arm.conf" "$WORK/esp/boot/limine.conf"

cp "$DLIB/ld-linux-aarch64.so.1" "$WORK/root/lib/ld-linux-aarch64.so.1"
cp "$DLIB/libc.so.6" "$WORK/root/lib/aarch64-linux-gnu/libc.so.6"
cp "$DLIB/libc.so.6" "$WORK/root/usr/lib/aarch64-linux-gnu/libc.so.6"
printf 'C2PROBE.ELF\n' > "$WORK/root/WAVE.CFG"

python3 "$ROOT/tools/mkdisk_ext2.py" \
  --out "$WORK/disk.img" \
  --esp-dir "$WORK/esp" \
  --root-dir "$WORK/root" \
  --disk-mb 128

echo "=== 3. Booting ARCH=arm ($ARM_ACCEL) Gate C2 IPC & scale probe ==="
LOG="$WORK/serial_${ARM_ACCEL}.log"
python3 - "$ROOT/hobbyos.elf" "$WORK/disk.img" "$LOG" "$ARM_ACCEL" <<'PY'
import re, subprocess, sys, time

elf, disk, log, accel = sys.argv[1:5]
if accel == "hvf":
    margs = ["-M", "virt,gic-version=3,highmem=on", "-cpu", "host", "-accel", "hvf"]
else:
    margs = ["-M", "virt", "-cpu", "cortex-a53", "-accel", "tcg,thread=multi", "-semihosting"]

t0 = time.monotonic()
p = subprocess.run([
    "qemu-system-aarch64", *margs,
    "-smp", "8", "-m", "16384M", "-display", "none",
    "-serial", f"file:{log}", "-action", "shutdown=poweroff",
    "-kernel", elf,
    "-drive", f"file={disk},if=none,format=raw,id=hd0,snapshot=on",
    "-device", "virtio-blk-device,drive=hd0",
    "-netdev", "user,id=net0",
    "-device", "virtio-net-device,netdev=net0,mac=52:54:00:12:34:56",
], timeout=30, capture_output=True)
dt = time.monotonic() - t0
print(f"  QEMU exited rc={p.returncode} in {dt:.2f}s (log: {log})")

txt = open(log, "rb").read().decode("utf-8", "replace").replace("\r\n", "\n")
for line in txt.splitlines():
    if any(k in line for k in ("[LP]", "ENOSYS", "System halt", "FATAL", "PANIC")):
        print("  ", line)

def fail(msg):
    print(f"FAIL [c2_ipc/{accel}]: {msg}", file=sys.stderr)
    for line in txt.splitlines()[-35:]:
        print("  |", line, file=sys.stderr)
    sys.exit(1)

if p.returncode != 0:
    fail(f"QEMU exited rc={p.returncode}")
passes = re.findall(r"\[LP\] C\d+\s+.*-> PASS", txt)
fails = re.findall(r"\[LP\] C\d+\s+.*-> FAIL", txt)
if fails:
    fail(f"probe failures: {fails}")
if len(passes) < 27:
    fail(f"expected >=27 PASS verdicts, got {len(passes)}")
if "[LP] done rc=0" not in txt:
    fail("missing [LP] done rc=0")
if "System halt" not in txt:
    fail("missing clean System halt")
for bad in (r"\[LCOMPAT\] ENOSYS", r"memory fault|Unhandled Synchronous|PANIC|FATAL"):
    bm = re.search(bad, txt)
    if bm:
        fail(f"forbidden marker: {bm.group(0)}")
print(f"PASS [c2_ipc/{accel}]: ARM64 Gate C2 IPC & scale verified ({len(passes)}/27 PASS, 0 ENOSYS).")
PY
