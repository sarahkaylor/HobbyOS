#!/usr/bin/env bash
# tools/gate/t3_arm64_linux_probe.sh — Phase 1 ARM64 Linux-ABI end-to-end gate.
#
# Builds and executes TWO real AArch64 Linux ELF binaries on HobbyOS ARCH=arm:
#   1. ARM64ST.ELF — freestanding static-PIE (src/user/linux_probe_arm64_static.c)
#                    exercising raw ARM64 svc #0 ABI (x8=nr, x0..x5=args),
#                    uname=="aarch64", 128-byte stat, 16-byte epoll_event,
#                    brk/mmap/mprotect/munmap, TPIDR_EL0 persistence across
#                    yield+sleep, and -ENOSYS isolation (no fallback to SYS_*).
#   2. ARM64GL.ELF — real dynamically linked Debian 13 (Trixie, glibc 2.41)
#                    AArch64 PIE (src/user/linux_probe_arm64_glibc.c,
#                    PT_INTERP=/lib/ld-linux-aarch64.so.1, DT_NEEDED=libc.so.6)
#                    proving dynamic loader hand-off, glibc startup/relocation,
#                    stdio, 128B stat, malloc, clock_gettime, getrandom, 16B
#                    epoll roundtrip, and __thread TLS + FP across sleep.
#
# Env:
#   ARM64_SYSROOT  Debian 13 arm64 sysroot (default /tmp/arm64-trixie-sysroot/root;
#                  auto-bootstrapped from deb.debian.org if absent)
#   ARM_ACCEL      hvf | tcg (default: hvf on Darwin-arm64, tcg elsewhere)
#   PROBE_BOOT     both | direct | limine (default: both)
#   PROBE_TIMEOUT  per-boot timeout in seconds (default: 30)
#   PROBE_WORK     scratch directory (default: /tmp/arm64-linux-probe)
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
SYS="${ARM64_SYSROOT:-/tmp/arm64-trixie-sysroot/root}"
WORK="${PROBE_WORK:-/tmp/arm64-linux-probe}"
TIMEOUT_S="${PROBE_TIMEOUT:-30}"
BOOT_MODES="${PROBE_BOOT:-both}"

UNAME_SM="$(uname -s)-$(uname -m)"
if [ -z "${ARM_ACCEL:-}" ]; then
  if [ "$UNAME_SM" = "Darwin-arm64" ]; then
    ARM_ACCEL="hvf"
  else
    ARM_ACCEL="tcg"
  fi
fi

# Locate LLVM tools (prefer Homebrew LLVM on macOS for ld.lld + llvm-objcopy).
CLANG=""
OBJCOPY=""
for d in /opt/homebrew/opt/llvm/bin /usr/local/opt/llvm/bin /usr/bin; do
  if [ -z "$CLANG" ] && [ -x "$d/clang" ]; then CLANG="$d/clang"; fi
  if [ -z "$OBJCOPY" ] && [ -x "$d/llvm-objcopy" ]; then OBJCOPY="$d/llvm-objcopy"; fi
done
[ -n "$CLANG" ] || CLANG="$(command -v clang)"
[ -n "$OBJCOPY" ] || OBJCOPY="$(command -v llvm-objcopy || command -v objcopy)"
if [ -z "$CLANG" ] || [ -z "$OBJCOPY" ]; then
  echo "t3_arm64_linux_probe: missing clang or llvm-objcopy" >&2
  exit 2
fi

EDK2=""
for p in "${EDK2_AARCH64:-}" \
         /opt/homebrew/share/qemu/edk2-aarch64-code.fd \
         /usr/share/AAVMF/AAVMF_CODE.fd \
         /usr/share/qemu-efi-aarch64/QEMU_EFI.fd \
         /usr/local/share/qemu/edk2-aarch64-code.fd; do
  if [ -n "$p" ] && [ -r "$p" ]; then EDK2="$p"; break; fi
done

bootstrap_sysroot() {
  echo "=== bootstrapping Debian 13 (Trixie) arm64 sysroot into $SYS ==="
  python3 - "$SYS" <<'PY'
import gzip, hashlib, os, shutil, subprocess, sys, tempfile, urllib.request

sysroot = sys.argv[1]
os.makedirs(sysroot, exist_ok=True)
base = "https://deb.debian.org/debian"
pkgs_needed = {"libc6", "libc6-dev", "linux-libc-dev"}
found = {}

for suite in ("trixie-updates", "trixie"):
    url = f"{base}/dists/{suite}/main/binary-arm64/Packages.gz"
    try:
        data = gzip.decompress(urllib.request.urlopen(url, timeout=30).read()).decode("utf-8", "replace")
    except Exception:
        continue
    for stanza in data.split("\n\n"):
        rec = {}
        for line in stanza.splitlines():
            if ": " in line and not line[0].isspace():
                k, v = line.split(": ", 1)
                rec[k] = v.strip()
        pkg = rec.get("Package")
        if pkg in pkgs_needed and pkg not in found:
            found[pkg] = (rec["Filename"], rec["SHA256"], rec.get("Version", "?"))

missing = pkgs_needed - set(found)
if missing:
    raise SystemExit(f"could not locate packages in Debian trixie arm64: {missing}")

with tempfile.TemporaryDirectory() as td:
    for pkg, (rel, sha, ver) in sorted(found.items()):
        deb = os.path.join(td, f"{pkg}.deb")
        print(f"  fetching {pkg} {ver} ({rel})")
        raw = urllib.request.urlopen(f"{base}/{rel}", timeout=60).read()
        got = hashlib.sha256(raw).hexdigest()
        if got != sha:
            raise SystemExit(f"SHA256 mismatch for {pkg}: got {got} want {sha}")
        with open(deb, "wb") as f:
            f.write(raw)
        sub = os.path.join(td, pkg)
        os.makedirs(sub)
        subprocess.check_call(["ar", "x", deb], cwd=sub)
        data_tar = next(
            os.path.join(sub, fn) for fn in os.listdir(sub) if fn.startswith("data.tar")
        )
        subprocess.check_call(["tar", "-xf", data_tar, "-C", sysroot])
print("  sysroot ready.")
PY
}

if [ ! -f "$SYS/usr/lib/aarch64-linux-gnu/libc.so.6" ] || \
   [ ! -f "$SYS/usr/lib/aarch64-linux-gnu/Scrt1.o" ] || \
   [ ! -f "$SYS/usr/include/aarch64-linux-gnu/sys/epoll.h" ]; then
  bootstrap_sysroot
fi

rm -rf "$WORK"
mkdir -p "$WORK/build" "$WORK/root/lib/aarch64-linux-gnu" "$WORK/root/usr/lib/aarch64-linux-gnu" \
         "$WORK/root/etc" "$WORK/root/tmp" "$WORK/esp/EFI/BOOT" "$WORK/esp/boot"

echo "=== 1. Building ARM64ST.ELF (static-PIE raw ARM64 svc #0) ==="
"$CLANG" --target=aarch64-linux-gnu -O2 -Wall -Wextra -nostdlib -ffreestanding -fPIE -fuse-ld=lld \
  -Wl,-pie,--no-dynamic-linker,-e,_start,-z,max-page-size=4096,--build-id=none \
  -o "$WORK/build/ARM64ST.ELF" "$ROOT/src/user/linux_probe_arm64_static.c"

echo "=== 2. Building ARM64GL.ELF (Debian 13 glibc 2.41 dynamic PIE) ==="
DLIB="$SYS/usr/lib/aarch64-linux-gnu"
"$CLANG" --target=aarch64-linux-gnu --sysroot="$SYS" \
  -isystem "$SYS/usr/include/aarch64-linux-gnu" \
  -isystem "$SYS/usr/include" \
  -O2 -Wall -Wextra -fPIE -pie -nostdlib -nostartfiles -fuse-ld=lld \
  -o "$WORK/build/ARM64GL.ELF" "$ROOT/src/user/linux_probe_arm64_glibc.c" \
  "$DLIB/Scrt1.o" "$DLIB/crti.o" "$DLIB/libc_nonshared.a" \
  "$DLIB/libc.so.6" "$DLIB/crtn.o" \
  -Wl,--dynamic-linker=/lib/ld-linux-aarch64.so.1 \
  -Wl,-rpath-link,"$DLIB" -Wl,--build-id=none -Wl,-z,max-page-size=4096

echo "=== 3. Building HobbyOS ARCH=arm MODE=test kernel ==="
make -C "$ROOT" -j"$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)" \
  ARCH=arm MODE=test hobbyos.elf > "$WORK/kernel_build.log" 2>&1 || {
    echo "t3_arm64_linux_probe: kernel build FAILED" >&2
    tail -30 "$WORK/kernel_build.log" >&2
    exit 2
  }
"$OBJCOPY" -O binary "$ROOT/hobbyos.elf" "$WORK/esp/boot/hobbyos.bin"
cp "$ROOT/bootloader/BOOTAA64.EFI" "$WORK/esp/EFI/BOOT/BOOTAA64.EFI"
cp "$ROOT/bootloader/limine-arm.conf" "$WORK/esp/boot/limine.conf"

echo "=== 4. Assembling minimal ext2 test disk ==="
cat > "$WORK/root/SHTEST.TXT" <<'EOF'
HobbyOS Terminal Test File
This is line number two.
Line three is right here.
EOF
cp "$WORK/build/ARM64ST.ELF" "$WORK/root/ARM64ST.ELF"
cp "$WORK/build/ARM64GL.ELF" "$WORK/root/ARM64GL.ELF"
cp "$DLIB/ld-linux-aarch64.so.1" "$WORK/root/lib/ld-linux-aarch64.so.1"
cp "$DLIB/libc.so.6" "$WORK/root/lib/aarch64-linux-gnu/libc.so.6"
cp "$DLIB/libc.so.6" "$WORK/root/usr/lib/aarch64-linux-gnu/libc.so.6"
printf 'ARM64ST.ELF\nARM64GL.ELF\n' > "$WORK/root/WAVE.CFG"

python3 "$ROOT/tools/mkdisk_ext2.py" \
  --out "$WORK/disk.img" \
  --esp-dir "$WORK/esp" \
  --root-dir "$WORK/root" \
  --disk-mb 128

run_boot() {
  local mode="$1"   # direct | limine
  local log="$WORK/serial_${mode}_${ARM_ACCEL}.log"
  local mach_args=()
  if [ "$ARM_ACCEL" = "hvf" ]; then
    mach_args=(-M virt,gic-version=3,highmem=on -cpu host -accel hvf)
  else
    mach_args=(-M virt -cpu cortex-a53 -accel tcg,thread=multi -semihosting)
  fi
  local boot_args=()
  if [ "$mode" = "direct" ]; then
    boot_args=(-kernel "$ROOT/hobbyos.elf")
  else
    if [ -z "$EDK2" ]; then
      echo "t3_arm64_linux_probe: no EDK2 AArch64 firmware found for limine boot" >&2
      exit 2
    fi
    boot_args=(-bios "$EDK2")
  fi

  echo "=== 5. Booting ARCH=arm ($mode / $ARM_ACCEL, deadline ${TIMEOUT_S}s) ==="
  python3 - "$TIMEOUT_S" "$log" \
    qemu-system-aarch64 "${mach_args[@]}" -smp 8 -m 16384M \
    -display none -serial "file:$log" -action shutdown=poweroff \
    "${boot_args[@]}" \
    -drive "file=$WORK/disk.img,if=none,format=raw,id=hd0,snapshot=on" \
    -device virtio-blk-device,drive=hd0 <<'PY'
import subprocess, sys, time
timeout_s = float(sys.argv[1])
log = sys.argv[2]
cmd = sys.argv[3:]
t0 = time.monotonic()
try:
    p = subprocess.run(cmd, timeout=timeout_s, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    dt = time.monotonic() - t0
    print(f"  QEMU exited rc={p.returncode} in {dt:.2f}s (log: {log})")
    if p.returncode != 0:
        sys.stderr.write(p.stderr.decode("utf-8", "replace"))
        sys.exit(p.returncode)
except subprocess.TimeoutExpired:
    dt = time.monotonic() - t0
    print(f"  QEMU TIMED OUT after {dt:.2f}s (log: {log})", file=sys.stderr)
    sys.exit(124)
PY

  python3 - "$log" "$mode" "$ARM_ACCEL" <<'PY'
import re, sys

log_path, mode, accel = sys.argv[1:4]
text = open(log_path, "rb").read().decode("utf-8", "replace").replace("\r\n", "\n")

def fail(msg):
    print(f"FAIL [{mode}/{accel}]: {msg}", file=sys.stderr)
    for line in text.splitlines()[-40:]:
        print("  |", line, file=sys.stderr)
    sys.exit(1)

for pat, desc in [
    (r"\[ARM64-STATIC\] ALL PASS", "static probe ALL PASS"),
    (r"\[ARM64-GLIBC\] ALL PASS", "glibc 2.41 dynamic probe ALL PASS"),
    (r"v2 loader: PID=\d+ .* abi=0x1 native=0 interp=0x0\b", "static probe loader abi=0x1 interp=0x0"),
    (r"v2 loader: PID=\d+ .* abi=0x1 native=0 interp=0x[1-9a-fA-F]", "glibc probe loader abi=0x1 PT_INTERP mapped"),
    (r"System halt", "clean system halt"),
]:
    if not re.search(pat, text):
        fail(f"missing expected marker: {desc} ({pat})")

# Every probe must have exited with code=0x0 and no FAIL rows.
for bad, desc in [
    (r"\[ARM64-(STATIC|GLIBC)\] FAIL", "probe assertion failure"),
    (r"\[FREERACE\]|\[ROOTSW0\]|\[ROOTFREE\] .* unsafe=[1-9]", "page-table assertion"),
    (r"memory fault|Unhandled Synchronous|PANIC|FATAL", "kernel/user fault"),
]:
    m = re.search(bad, text)
    if m:
        fail(f"forbidden row matched ({desc}): {m.group(0)}")

# Verify exit codes of the top-level wave probe PIDs (fork/vfork test children
# intentionally exit with non-zero status codes like 42 / 7 to test waitpid).
wave_pids = set(re.findall(r"v2 loader: PID=(\d+) ", text))
exits = dict(re.findall(r"\[EXITPC\] pid=(\d+) last_user_pc=\S+ code=(0x[0-9a-fA-F]+)", text))
if len(wave_pids) < 2:
    fail(f"expected >=2 wave probe PIDs, saw {wave_pids}")
for pid in sorted(wave_pids):
    code = exits.get(pid)
    if code != "0x0":
        fail(f"wave probe pid={pid} exited with code={code} (expected 0x0)")

# Verify no unexpected [LCOMPAT] ENOSYS (only intentional nr=999 from ARM64ST.ELF).
enosys = re.findall(r"\[LCOMPAT\] ENOSYS nr=(\d+) name=(\S+)", text)
unexpected = [(nr, nm) for nr, nm in enosys if not (nr == "999" and "ARM64ST" in nm)]
if unexpected:
    fail(f"unexpected [LCOMPAT] ENOSYS syscalls: {unexpected}")

# Print summary lines.
for line in text.splitlines():
    if any(k in line for k in ("[ARM64-STATIC]", "[ARM64-GLIBC]", "v2 loader:", "PT_INTERP mapped", "[EXITPC]", "System halt")):
        print("  ", line)
print(f"PASS [{mode}/{accel}]: ARM64 static + Debian 13 glibc 2.41 dynamic probes verified (0 unexpected ENOSYS).")
PY
}

case "$BOOT_MODES" in
  direct) run_boot direct ;;
  limine) run_boot limine ;;
  both)
    run_boot direct
    run_boot limine
    ;;
  *)
    echo "t3_arm64_linux_probe: unknown PROBE_BOOT=$BOOT_MODES (expected direct|limine|both)" >&2
    exit 2
    ;;
esac
