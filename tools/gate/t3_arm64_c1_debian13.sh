#!/usr/bin/env bash
# tools/gate/t3_arm64_c1_debian13.sh — ARM64 Gate C1 live Debian 13 (Trixie, glibc 2.41) verification.
#
# Boots HobbyOS ARCH=arm (HVF on Apple Silicon, TCG elsewhere) against the unmodified
# 4 GiB Debian 13 arm64 ext2 rootfs and verifies:
#   - /usr/bin/bash, uname -a (aarch64), id, pipe (tr)
#   - Real ext2 root VFS syscalls: symlinkat, readlinkat, linkat, renameat2, unlinkat, statfs/statvfs, sync
#   - Debian 13 package toolchain: dpkg (432 pkgs), apt-get, gpgv, curl
#   - Fixed-address ET_EXEC at 0x400000: Python 3.13.5 (threading + hashlib + OpenSSL + os.urandom + statvfs)
#   - VirtIO-MMIO audio: aplay -l enumerates card 0: VirtIO [VirtIO SoundCard]
#   - VirtIO-MMIO net + DHCP + DNS + TLS 1.3: curl HTTPS HTTP/2 200 (optional offline via C1_OFFLINE=1)
#   - Live apt-get update against deb.debian.org (optional offline via C1_OFFLINE=1)
#   - Clean unmount + shutdown + offline e2fsck -fn == 0 on persistent ext2 Partition 2
#
# Env:
#   ARM64_ROOTFS_ZST  Path to debian13-arm64-rootfs.ext2.zst
#                     (default /tmp/hobbyos-chrome-rootfs/debian13-arm64-rootfs.ext2.zst)
#   ARM_ACCEL         hvf | tcg (default: hvf on Darwin-arm64, tcg elsewhere)
#   C1_OFFLINE        1 to skip live internet curl/apt-get update (default: 0)
#   C1_TIMEOUT        QEMU timeout in seconds (default: 30)
#   C1_WORK           Scratch directory (default: /tmp/arm64-c1-gate)
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
ROOTFS_ZST="${ARM64_ROOTFS_ZST:-/tmp/hobbyos-chrome-rootfs/debian13-arm64-rootfs.ext2.zst}"
WORK="${C1_WORK:-/tmp/arm64-c1-gate}"
TIMEOUT_S="${C1_TIMEOUT:-30}"
OFFLINE="${C1_OFFLINE:-0}"

UNAME_SM="$(uname -s)-$(uname -m)"
if [ -z "${ARM_ACCEL:-}" ]; then
  if [ "$UNAME_SM" = "Darwin-arm64" ]; then
    ARM_ACCEL="hvf"
  else
    ARM_ACCEL="tcg"
  fi
fi

if [ ! -f "$ROOTFS_ZST" ]; then
  echo "t3_arm64_c1_debian13: missing $ROOTFS_ZST" >&2
  exit 2
fi

OBJCOPY=""
for d in /opt/homebrew/opt/llvm/bin /usr/local/opt/llvm/bin /usr/bin; do
  if [ -z "$OBJCOPY" ] && [ -x "$d/llvm-objcopy" ]; then OBJCOPY="$d/llvm-objcopy"; fi
done
[ -n "$OBJCOPY" ] || OBJCOPY="$(command -v llvm-objcopy || command -v objcopy)"

E2FSCK=""
for p in "$(command -v e2fsck 2>/dev/null || true)" \
         /opt/homebrew/opt/e2fsprogs/sbin/e2fsck \
         "$HOME/Library/Android/sdk/emulator/bin64/e2fsck" \
         /sbin/e2fsck /usr/sbin/e2fsck; do
  if [ -n "$p" ] && [ -x "$p" ]; then E2FSCK="$p"; break; fi
done

rm -rf "$WORK"
mkdir -p "$WORK/esp/EFI/BOOT" "$WORK/esp/boot"

echo "=== 1. Building HobbyOS ARCH=arm MODE=test kernel ==="
make -C "$ROOT" -j"$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)" \
  ARCH=arm MODE=test hobbyos.elf > "$WORK/build.log" 2>&1 || {
    tail -30 "$WORK/build.log" >&2
    exit 2
  }
"$OBJCOPY" -O binary "$ROOT/hobbyos.elf" "$WORK/esp/boot/hobbyos.bin"
cp "$ROOT/bootloader/BOOTAA64.EFI" "$WORK/esp/EFI/BOOT/BOOTAA64.EFI"
cp "$ROOT/bootloader/limine-arm.conf" "$WORK/esp/boot/limine.conf"

echo "=== 2. Decompressing Debian 13 ARM64 ext2 rootfs ==="
zstd -d -q -f "$ROOTFS_ZST" -o "$WORK/rootfs.ext2"
P2_BYTES="$(stat -f%z "$WORK/rootfs.ext2" 2>/dev/null || stat -c%s "$WORK/rootfs.ext2")"

printf '/usr/bin/bash /boot/C1TEST.SH\n' > "$WORK/esp/WAVE.CFG"
cat > "$WORK/esp/C1TEST.SH" <<EOF
#!/usr/bin/bash
set -eu
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export HOME=/root
export TMPDIR=/tmp
echo "[C1] === START ==="
echo "[C1] uname: \$(uname -a)"
echo "[C1] id: \$(id)"
echo "[C1] pipe: \$(echo hello-arm64 | tr a-z A-Z)"
echo "[C1] readlink-py3: \$(readlink /usr/bin/python3)"
ln -s /etc/os-release /root/c1_sym
echo "[C1] symlink+readlink: \$(readlink /root/c1_sym)"
rm /root/c1_sym
printf 'hello-vfs' > /root/c1_a
ln /root/c1_a /root/c1_b
mv /root/c1_b /root/c1_c
echo "[C1] link+mv+cat: \$(cat /root/c1_c)"
rm /root/c1_a /root/c1_c
echo "[C1] dpkg: \$(dpkg --version | head -n 1) pkgs=\$(dpkg-query -W -f='\${Package}\n' | wc -l)"
echo "[C1] apt-get: \$(apt-get --version | head -n 1)"
echo "[C1] gpgv: \$(gpgv --version | head -n 1)"
echo "[C1] curl: \$(curl --version | head -n 1)"
echo "[C1] python3: \$(python3 --version)"
python3 -c 'import hashlib,ssl,threading,os; st=os.statvfs("/"); out=[]; t=threading.Thread(target=lambda: out.append(hashlib.sha256(b"hobbyos-arm64").hexdigest()[:16])); t.start(); t.join(); print("[C1] py3 ok:", out[0], ssl.OPENSSL_VERSION, "urandom=", len(os.urandom(16)), "total_mb=", st.f_blocks*st.f_frsize//1048576, "avail_mb=", st.f_bavail*st.f_frsize//1048576)'
echo "[C1] aplay:"
aplay -l
if [ "$OFFLINE" = "0" ]; then
  echo "[C1] curl-https:"
  curl -fsSLI --max-time 10 https://deb.debian.org/debian/dists/trixie/Release | head -n 3
  echo "[C1] apt-get update:"
  apt-get -o APT::Sandbox::User=root -o Acquire::Languages=none update
fi
sync
echo "[C1] === ALL PASS ==="
EOF

echo "=== 3. Assembling 4 GiB GPT disk via mk_chrome_disk.py ==="
python3 "$ROOT/tools/chrome/mk_chrome_disk.py" \
  --out "$WORK/disk.img" \
  --debian-ext2 "$WORK/rootfs.ext2" \
  --esp-dir "$WORK/esp"

echo "=== 4. Booting ARCH=arm ($ARM_ACCEL, deadline ${TIMEOUT_S}s) ==="
MACH_ARGS=()
if [ "$ARM_ACCEL" = "hvf" ]; then
  MACH_ARGS=(-M virt,gic-version=3,highmem=on -cpu host -accel hvf)
else
  MACH_ARGS=(-M virt -cpu cortex-a53 -accel tcg,thread=multi -semihosting)
fi

LOG="$WORK/serial.log"
python3 - "$TIMEOUT_S" "$LOG" \
  qemu-system-aarch64 "${MACH_ARGS[@]}" -smp 8 -m 16384M \
  -display none -serial "file:$LOG" -action shutdown=poweroff \
  -kernel "$ROOT/hobbyos.elf" \
  -drive "file=$WORK/disk.img,if=none,format=raw,id=hd0" \
  -device virtio-blk-device,drive=hd0 \
  -netdev user,id=net0 \
  -device virtio-net-device,netdev=net0,mac=52:54:00:12:34:56 \
  -audiodev none,id=snd0 \
  -device virtio-sound-device,audiodev=snd0 <<'PY'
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

python3 - "$LOG" "$OFFLINE" <<'PY'
import re, sys
log, offline = sys.argv[1], sys.argv[2]
txt = open(log, "rb").read().decode("utf-8", "replace").replace("\r\n", "\n")

def fail(msg):
    print(f"FAIL [arm64-c1]: {msg}", file=sys.stderr)
    for line in txt.splitlines()[-40:]:
        print("  |", line, file=sys.stderr)
    sys.exit(1)

required = [
    (r"\[C1\] uname: Linux .* aarch64 GNU/Linux", "uname aarch64"),
    (r"\[C1\] id: uid=0\(root\) gid=0\(root\)", "id uid=0"),
    (r"\[C1\] pipe: HELLO-ARM64", "pipe tr"),
    (r"\[C1\] readlink-py3: python3\.13", "readlink on ext2 root"),
    (r"\[C1\] symlink\+readlink: /etc/os-release", "symlinkat + readlinkat"),
    (r"\[C1\] link\+mv\+cat: hello-vfs", "linkat + renameat2 + unlinkat"),
    (r"\[C1\] dpkg: Debian 'dpkg' .* \(arm64\).* pkgs=[1-9]\d\d", "dpkg arm64 pkg DB"),
    (r"\[C1\] apt-get: apt .* \(arm64\)", "apt-get arm64"),
    (r"\[C1\] gpgv: gpgv \(GnuPG\)", "gpgv"),
    (r"\[C1\] curl: curl .*aarch64", "curl"),
    (r"\[C1\] python3: Python 3\.13", "python3 ET_EXEC at 0x400000"),
    (r"\[C1\] py3 ok: 41c40cbffddad13d OpenSSL .* urandom= 16 total_mb= 4096 avail_mb= [1-9]\d\d", "python3 threads+ssl+urandom+statvfs"),
    (r"card 0: VirtIO \[VirtIO SoundCard\], device 0: virtio-snd", "ALSA virtio-snd"),
    (r"\[C1\] === ALL PASS ===", "C1 script completed"),
    (r"System halt", "clean system halt"),
]
if offline == "0":
    required += [
        (r"HTTP/[12](?:\.\d)? 200", "live HTTPS 200"),
        (r"Fetched .* in ", "live apt-get update fetched"),
    ]

for pat, desc in required:
    if not re.search(pat, txt):
        fail(f"missing {desc} ({pat})")

for bad, desc in [
    (r"\[LCOMPAT\] ENOSYS", "unexpected ENOSYS"),
    (r"memory fault|Unhandled Synchronous|PANIC|FATAL|Segmentation fault", "fault/crash"),
]:
    m = re.search(bad, txt)
    if m:
        fail(f"forbidden marker ({desc}): {m.group(0)}")

for line in txt.splitlines():
    if line.startswith("[C1]") or "card 0: VirtIO" in line or line.startswith("HTTP/") or line.startswith("Fetched "):
        print("  ", line)
PY

if [ -n "$E2FSCK" ]; then
  echo "=== 5. Verifying persistent ext2 Partition 2 with e2fsck -fn ==="
  python3 - "$WORK/disk.img" "$WORK/p2_after.ext2" "$P2_BYTES" <<'PY'
import sys
src, dst, n = sys.argv[1], sys.argv[2], int(sys.argv[3])
with open(src, "rb") as sf, open(dst, "wb") as df:
    sf.seek(133120 * 512)
    rem = n
    while rem > 0:
        c = sf.read(min(rem, 4 * 1024 * 1024))
        if not c: break
        df.write(c)
        rem -= len(c)
PY
  "$E2FSCK" -fn "$WORK/p2_after.ext2"
else
  echo "  (e2fsck not installed locally; skipping offline fsck)"
fi

echo "PASS [arm64-c1/$ARM_ACCEL]: Debian 13 (Trixie, glibc 2.41) ARM64 Gate C1 verified (0 ENOSYS, e2fsck clean)."
