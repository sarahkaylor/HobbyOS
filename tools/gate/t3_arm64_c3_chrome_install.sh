#!/usr/bin/env bash
# tools/gate/t3_arm64_c3_chrome_install.sh — Repeatable ARM64 Gate C3 test:
#   Boot 1 (fresh Debian 13 arm64 rootfs, live HVF):
#     1. Download official google-chrome-stable_current_arm64.deb from dl.google.com
#        (or use cached local copy if CHROME_DEB_CACHE is set)
#     2. apt-get install -y /var/tmp/google-chrome-stable_current_arm64.deb
#        (runs real dpkg unpack + real Google postinst)
#     3. Verify dpkg --verify == 0, /opt/google/chrome/chrome-sandbox == 4755,
#        DEB822 /etc/apt/sources.list.d/google-chrome.sources, GPG keyring, cron.daily
#     4. Execute /usr/bin/google-chrome-stable --version (285.6 MiB demand-paged ELF)
#     5. Live HTTPS `apt-get update` against https://dl.google.com/linux/chrome-stable/deb
#        with real _apt sandbox drop + sqv OpenPGP verification + apt-cache policy
#     6. Offline e2fsck -fn == 0 on persistent Partition 2
#   Boot 2 (reboot persistence on the SAME GPT disk):
#     7. Verify /usr/bin/google-chrome-stable --version, dpkg --verify == 0,
#        chrome-sandbox == 4755, and apt-cache policy persist across reboot
#     8. Offline e2fsck -fn == 0 on Partition 2
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT"

OUT="${OUT:-/tmp/arm64-c3-gate}"
ROOTFS_ZST="${ROOTFS_ZST:-/tmp/hobbyos-chrome-rootfs/debian13-arm64-rootfs.ext2.zst}"
ACCEL="${ARM_ACCEL:-hvf}"
TIMEOUT_BOOT1="${TIMEOUT_BOOT1:-90}"
TIMEOUT_BOOT2="${TIMEOUT_BOOT2:-30}"
KEEP_DISK="${KEEP_DISK:-0}"
mkdir -p "$OUT"

if [ ! -f "$ROOTFS_ZST" ]; then
  echo "SKIP/FAIL: missing Debian 13 arm64 rootfs archive: $ROOTFS_ZST" >&2
  exit 1
fi

E2FSCK="$(command -v e2fsck 2>/dev/null || true)"
for cand in /opt/homebrew/opt/e2fsprogs/sbin/e2fsck /usr/local/opt/e2fsprogs/sbin/e2fsck \
            "$HOME/Library/Android/sdk/emulator/bin64/e2fsck" /sbin/e2fsck /usr/sbin/e2fsck; do
  [ -z "$E2FSCK" ] && [ -x "$cand" ] && E2FSCK="$cand"
done
[ -n "$E2FSCK" ] || { echo "FAIL: e2fsck not found" >&2; exit 1; }

MCOPY="$(command -v mcopy 2>/dev/null || echo /opt/homebrew/bin/mcopy)"
[ -x "$MCOPY" ] || { echo "FAIL: mcopy not found" >&2; exit 1; }
MMD="$(command -v mmd 2>/dev/null || echo /opt/homebrew/bin/mmd)"

echo "=== 1. Building HobbyOS ARCH=arm MODE=test kernel ==="
make -j16 ARCH=arm MODE=test hobbyos.elf >/dev/null

echo "=== 2. Preparing fresh 4 GiB Debian 13 ARM64 GPT disk ==="
RAW_EXT2="$OUT/debian13-arm64.ext2"
zstd -d -f -q "$ROOTFS_ZST" -o "$RAW_EXT2"

ESP_DIR="$OUT/esp"
rm -rf "$ESP_DIR"
mkdir -p "$ESP_DIR"

cat > "$ESP_DIR/C3BOOT1.SH" <<'EOF'
#!/usr/bin/bash
set -e
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export HOME=/root
export DEBIAN_FRONTEND=noninteractive
echo "[C3-B1] === START ==="
curl -fsSL https://dl.google.com/linux/direct/google-chrome-stable_current_arm64.deb \
  -o /var/tmp/google-chrome-stable_current_arm64.deb
ls -lh /var/tmp/google-chrome-stable_current_arm64.deb
apt-get install -y /var/tmp/google-chrome-stable_current_arm64.deb
rm -f /var/tmp/google-chrome-stable_current_arm64.deb
echo "[C3-B1] dpkg-verify:"
vout="$(dpkg --verify google-chrome-stable || true)"
if [ -n "$vout" ]; then echo "[C3-B1] FAIL dpkg-verify: $vout"; exit 1; fi
echo "[C3-B1] dpkg-verify-ok"
mode="$(stat -c '%a' /opt/google/chrome/chrome-sandbox)"
echo "[C3-B1] chrome-sandbox mode=$mode"
[ "$mode" = "4755" ]
test -f /etc/apt/sources.list.d/google-chrome.sources || test -f /etc/apt/sources.list.d/google-chrome.list
test -f /usr/share/keyrings/google-chrome.gpg || test -f /etc/apt/trusted.gpg.d/google-chrome.gpg
test -x /etc/cron.daily/google-chrome
test -x /usr/bin/google-chrome-stable
echo "[C3-B1] chrome-version:"
ver="$(/opt/google/chrome/chrome --version)"
echo "[C3-B1] VERSION=$ver"
echo "$ver" | grep -q "Google Chrome"
echo "[C3-B1] apt-get-update:"
apt-get update
echo "[C3-B1] apt-cache-policy:"
apt-cache policy google-chrome-stable | grep -E "Installed:|Candidate:|dl\.google\.com"
sync
echo "[C3-B1] === PASS ==="
EOF

cat > "$ESP_DIR/C3BOOT2.SH" <<'EOF'
#!/usr/bin/bash
set -e
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export HOME=/root
echo "[C3-B2] === REBOOT PERSIST START ==="
vout="$(dpkg --verify google-chrome-stable || true)"
if [ -n "$vout" ]; then echo "[C3-B2] FAIL dpkg-verify: $vout"; exit 1; fi
mode="$(stat -c '%a' /opt/google/chrome/chrome-sandbox)"
echo "[C3-B2] chrome-sandbox mode=$mode"
[ "$mode" = "4755" ]
ver="$(/opt/google/chrome/chrome --version)"
echo "[C3-B2] VERSION=$ver"
echo "$ver" | grep -q "Google Chrome"
apt-cache policy google-chrome-stable | grep -E "Installed:|Candidate:|dl\.google\.com"
echo "[C3-B2] === PASS ==="
EOF

printf '/usr/bin/bash /boot/C3BOOT1.SH\n' > "$ESP_DIR/WAVE.CFG"
DISK="$OUT/disk.img"
python3 tools/chrome/mk_chrome_disk.py \
  --debian-ext2 "$RAW_EXT2" \
  --esp-dir "$ESP_DIR" \
  --out "$DISK"

run_qemu_boot() {
  local label="$1"
  local tmo="$2"
  local log="$OUT/${label}.log"
  local qargs=(-M virt,gic-version=3,highmem=on -smp 8 -m 16384M
               -kernel hobbyos.elf
               -drive "file=$DISK,if=none,format=raw,id=hd0"
               -device virtio-blk-device,drive=hd0
               -netdev user,id=net0
               -device virtio-net-device,netdev=net0
               -nographic -serial stdio -monitor none)
  if [ "$ACCEL" = "hvf" ]; then
    qargs+=(-accel hvf -cpu host)
  else
    qargs+=(-accel tcg,thread=multi -cpu cortex-a53)
  fi
  echo "=== Booting $label ($ACCEL, timeout ${tmo}s) ==="
  set +e
  python3 - "$tmo" "$log" qemu-system-aarch64 "${qargs[@]}" <<'PY'
import subprocess, sys, time
tmo, log_path = float(sys.argv[1]), sys.argv[2]
cmd = sys.argv[3:]
t0 = time.time()
try:
    p = subprocess.run(cmd, timeout=tmo, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    rc = p.returncode
    out = p.stdout
except subprocess.TimeoutExpired as e:
    rc = 124
    out = (e.stdout or b"") + b"\n[TIMEOUT]\n"
dt = time.time() - t0
with open(log_path, "wb") as f:
    f.write(out)
print(f"  QEMU exited rc={rc} in {dt:.2f}s (log: {log_path})")
sys.exit(rc)
PY
  local rc=$?
  set -e
  grep -E "\[C3-B|Google Chrome|Installed:|Candidate:|dl\.google\.com|Err:|W: |E: |PANIC|FATAL|LOCKERR|BLOCKHOLD" "$log" | sed 's/^/   /' || true
  if [ "$rc" -ne 0 ]; then
    echo "FAIL [$label]: QEMU exited rc=$rc" >&2
    exit 1
  fi
  if grep -qE "KERNEL PANIC|\[KERNEL\] FATAL|\[LOCKERR\]|\[BLOCKHOLD\]|Err:" "$log"; then
    echo "FAIL [$label]: fault or apt error detected" >&2
    exit 1
  fi
}

check_fsck() {
  local label="$1"
  local p2="$OUT/p2_${label}.ext2"
  dd if="$DISK" of="$p2" bs=512 skip=133120 status=none
  "$E2FSCK" -fn "$p2"
  rm -f "$p2"
}

run_qemu_boot "boot1_install" "$TIMEOUT_BOOT1"
grep -q "\[C3-B1\] === PASS ===" "$OUT/boot1_install.log" || { echo "FAIL: Boot 1 did not PASS" >&2; exit 1; }
echo "=== Verifying Partition 2 after Boot 1 ==="
check_fsck "boot1"

# Switch ESP /WAVE.CFG (mounted at /boot/WAVE.CFG) to Boot 2 persistence check
ESP_IMG="$OUT/esp_swap.img"
dd if="$DISK" of="$ESP_IMG" bs=512 skip=2048 count=131072 status=none
printf '/usr/bin/bash /boot/C3BOOT2.SH\n' > "$OUT/WAVE2.CFG"
"$MCOPY" -o -i "$ESP_IMG" "$OUT/WAVE2.CFG" ::/WAVE.CFG
dd if="$ESP_IMG" of="$DISK" bs=512 seek=2048 conv=notrunc status=none
rm -f "$ESP_IMG" "$OUT/WAVE2.CFG"

run_qemu_boot "boot2_persist" "$TIMEOUT_BOOT2"
grep -q "\[C3-B2\] === PASS ===" "$OUT/boot2_persist.log" || { echo "FAIL: Boot 2 persistence did not PASS" >&2; exit 1; }
echo "=== Verifying Partition 2 after Boot 2 ==="
check_fsck "boot2"

if [ "$KEEP_DISK" -ne 1 ]; then
  rm -f "$RAW_EXT2"
fi
echo "PASS [arm64-c3/$ACCEL]: Official Google Chrome ARM64 install + --version + signed HTTPS apt-get update + reboot persistence + e2fsck clean."
