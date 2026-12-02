#!/usr/bin/env bash
# tools/chrome/test_chrome_install.sh — Gate C3 Official Google Chrome .deb Install Harness.
#
# Validates unmodified official Google Chrome installation via dpkg/apt + postinst
# side effects + reboot persistence + e2fsck -fn == 0 on BOTH x86_64 and arm64.
#
# Modes:
#   --mode guest           Boot HobbyOS in QEMU with a Debian 13 Chrome GPT disk,
#                          download official google-chrome-stable_current_<arch>.deb,
#                          install via `apt-get install -y ./google-chrome-stable_*.deb`,
#                          verify dpkg/postinst/chrome-sandbox(4755)/DEB822/GPG/cron,
#                          verify reboot persistence + host `e2fsck -fn` == 0.
#   --mode chroot-selftest Validate the exact install + postinst + dpkg --verify +
#                          HTTPS apt-get update + e2fsck -fn pipeline directly against
#                          a scratch copy of a Debian 13 ext2 rootfs on Linux (requires sudo).
#
# Usage:
#   bash tools/chrome/test_chrome_install.sh --arch x86_64|arm64 --disk PATH [options]
#
# Options:
#   --arch x86_64|arm64     Target architecture (default: x86_64)
#   --mode guest|chroot-selftest (default: guest)
#   --disk PATH             Bootable HobbyOS GPT disk.img (guest) or ext2 image (chroot-selftest)
#   --deb PATH_OR_URL       Override official Google .deb URL or local file path
#   --out DIR               Output log/artifact dir (default: /tmp/hobbyos_chrome_install_<arch>)
#   --timeout SEC           Per-boot timeout in seconds (default: 300 x86_64, 600 arm64)
#   --keep-disk             Preserve the resulting post-install disk image in --out/installed.img
#   -h, --help              Show this help
set -euo pipefail

ARCH="x86_64"
MODE="guest"
DISK=""
DEB_SRC=""
OUT_DIR=""
TIMEOUT=""
KEEP_DISK=0

usage() {
  sed -n '2,29p' "$0" | sed 's/^# \{0,1\}//'
  exit "${1:-0}"
}

while [ $# -gt 0 ]; do
  case "$1" in
    --arch) ARCH="$2"; shift 2 ;;
    --mode) MODE="$2"; shift 2 ;;
    --disk) DISK="$2"; shift 2 ;;
    --deb) DEB_SRC="$2"; shift 2 ;;
    --out) OUT_DIR="$2"; shift 2 ;;
    --timeout) TIMEOUT="$2"; shift 2 ;;
    --keep-disk) KEEP_DISK=1; shift ;;
    -h|--help) usage 0 ;;
    *) echo "test_chrome_install: unknown option: $1" >&2; usage 2 ;;
  esac
done

case "$ARCH" in
  x86_64|amd64|intel) ARCH="x86_64"; DEB_ARCH="amd64" ;;
  arm64|aarch64|arm)  ARCH="arm64";  DEB_ARCH="arm64" ;;
  *) echo "test_chrome_install: unsupported --arch $ARCH" >&2; exit 2 ;;
esac

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
OUT_DIR="${OUT_DIR:-/tmp/hobbyos_chrome_install_${ARCH}}"
TIMEOUT="${TIMEOUT:-$([ "$ARCH" = "x86_64" ] && echo 600 || echo 600)}"
DEB_URL="https://dl.google.com/linux/direct/google-chrome-stable_current_${DEB_ARCH}.deb"
[ -n "$DEB_SRC" ] || DEB_SRC="$DEB_URL"

export PATH="/usr/sbin:/sbin:/opt/homebrew/opt/e2fsprogs/sbin:/opt/homebrew/sbin:$PATH"
mkdir -p "$OUT_DIR"

log() { printf '[C3:%s] %s\n' "$ARCH" "$*"; }
fail() { printf '[C3:%s] FAIL: %s\n' "$ARCH" "$*" >&2; exit 1; }

[ -n "$DISK" ] && [ -f "$DISK" ] || fail "--disk PATH is required and must exist"

# Generate the exact in-guest install + verification script (shared by both modes)
write_guest_install_script() {
  local dst="$1"
  local deb_location="$2"
  cat > "$dst" <<EOF
#!/usr/bin/env bash
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
WORK="/tmp/c3_install"
mkdir -p "\$WORK"
cd "\$WORK"

DEB_FILE="\$WORK/google-chrome-stable_current_${DEB_ARCH}.deb"
if [ -f "${deb_location}" ]; then
  echo "[C3] using staged .deb: ${deb_location}"
  cp -f "${deb_location}" "\$DEB_FILE"
else
  echo "[C3] downloading official .deb: ${deb_location}"
  curl -fSL --retry 3 --retry-delay 2 "${deb_location}" -o "\$DEB_FILE"
fi

SHA="\$(sha256sum "\$DEB_FILE" | awk '{print \$1}')"
SZ="\$(stat -c '%s' "\$DEB_FILE")"
echo "[C3] downloaded bytes=\$SZ sha256=\$SHA"

echo "[C3] running apt-get install -y \$DEB_FILE"
apt-get update -o Acquire::AllowInsecureRepositories=false
apt-get install -y "\$DEB_FILE"

echo "[C3] verifying dpkg --verify google-chrome-stable"
dpkg --verify google-chrome-stable

echo "[C3] verifying postinst side effects"
SANDBOX_MODE="\$(stat -c '%a' /opt/google/chrome/chrome-sandbox)"
echo "[C3] chrome-sandbox mode=\$SANDBOX_MODE"
[ "\$SANDBOX_MODE" = "4755" ] || { echo "[C3] FAIL chrome-sandbox mode=\$SANDBOX_MODE (want 4755)"; exit 1; }

[ -f /etc/apt/sources.list.d/google-chrome.sources ] || { echo "[C3] FAIL missing DEB822 google-chrome.sources"; exit 1; }
grep -q 'dl.google.com/linux/chrome-stable/deb' /etc/apt/sources.list.d/google-chrome.sources || {
  echo "[C3] FAIL google-chrome.sources missing Google URI"; exit 1;
}
[ -s /usr/share/keyrings/google-chrome.gpg ] || { echo "[C3] FAIL missing /usr/share/keyrings/google-chrome.gpg"; exit 1; }
[ -e /etc/cron.daily/google-chrome ] || { echo "[C3] FAIL missing /etc/cron.daily/google-chrome"; exit 1; }
[ -x /usr/bin/google-chrome-stable ] || { echo "[C3] FAIL missing /usr/bin/google-chrome-stable"; exit 1; }

VER="\$(/usr/bin/google-chrome-stable --version)"
echo "[C3] version=\$VER"
printf '%s\n' "\$VER" | grep -q '^Google Chrome ' || { echo "[C3] FAIL unexpected --version output: \$VER"; exit 1; }

echo "[C3] verifying HTTPS apt-get update against official Google Chrome repo"
apt-get update -o Acquire::AllowInsecureRepositories=false
POLICY="\$(apt-cache policy google-chrome-stable)"
printf '%s\n' "\$POLICY"
printf '%s\n' "\$POLICY" | grep -q 'dl.google.com/linux/chrome-stable/deb' || {
  echo "[C3] FAIL apt-cache policy did not list Google signed HTTPS repo"; exit 1;
}

rm -rf "\$WORK"
sync
echo "[C3] INSTALL_PHASE1_PASS version=\$VER"
EOF
  chmod 0755 "$dst"
}

write_guest_persist_script() {
  local dst="$1"
  cat > "$dst" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
echo "[C3] boot 2: verifying post-reboot persistence"
dpkg --verify google-chrome-stable
SANDBOX_MODE="$(stat -c '%a' /opt/google/chrome/chrome-sandbox)"
[ "$SANDBOX_MODE" = "4755" ] || { echo "[C3] FAIL post-reboot chrome-sandbox mode=$SANDBOX_MODE"; exit 1; }
[ -f /etc/apt/sources.list.d/google-chrome.sources ] || { echo "[C3] FAIL post-reboot missing google-chrome.sources"; exit 1; }
[ -s /usr/share/keyrings/google-chrome.gpg ] || { echo "[C3] FAIL post-reboot missing google-chrome.gpg"; exit 1; }
VER="$(/usr/bin/google-chrome-stable --version)"
echo "[C3] post-reboot version=$VER"
printf '%s\n' "$VER" | grep -q '^Google Chrome ' || { echo "[C3] FAIL post-reboot version=$VER"; exit 1; }
sync
echo "[C3] PERSIST_PHASE2_PASS version=$VER"
EOF
  chmod 0755 "$dst"
}

# Check Partition 2 ext2 of a GPT disk (or a raw ext2 image) with e2fsck -fn + debugfs
fsck_and_inspect_gpt_or_ext2() {
  local img="$1"
  local label="$2"
  local p2_tmp="$OUT_DIR/.p2_${label}.ext2"
  local target="$img"

  # Detect GPT protective MBR + EFI PART header at LBA 1
  if python3 -c 'import sys; f=open(sys.argv[1],"rb"); f.seek(512); sys.exit(0 if f.read(8)==b"EFI PART" else 1)' "$img"; then
    # Extract Partition 2 (starts at sector 133120 per mkdisk_ext2.py / mk_chrome_disk.py)
    local p2_sectors
    p2_sectors="$(python3 - "$img" <<'PY'
import struct, sys
with open(sys.argv[1], "rb") as f:
    f.seek(2 * 512 + 128 + 32)  # GPT entry 1 first/last LBA
    first_lba, last_lba = struct.unpack("<QQ", f.read(16))
print(f"{first_lba} {last_lba - first_lba + 1}")
PY
)"
    local start_lba count_lba
    start_lba="$(echo "$p2_sectors" | awk '{print $1}')"
    count_lba="$(echo "$p2_sectors" | awk '{print $2}')"
    dd if="$img" of="$p2_tmp" bs=512 skip="$start_lba" count="$count_lba" status=none
    target="$p2_tmp"
  fi

  log "running e2fsck -fn ($label)"
  e2fsck -fn "$target" > "$OUT_DIR/e2fsck_${label}.log" 2>&1 || {
    cat "$OUT_DIR/e2fsck_${label}.log" >&2
    rm -f "$p2_tmp"
    fail "e2fsck -fn failed ($label)"
  }
  local sbox_mode
  sbox_mode="$(debugfs -R 'stat /opt/google/chrome/chrome-sandbox' "$target" 2>/dev/null | sed -n 's/.*Mode: *\([0-7]*\).*/\1/p' | head -1)"
  [ "$sbox_mode" = "04755" ] || {
    rm -f "$p2_tmp"
    fail "debugfs ($label): /opt/google/chrome/chrome-sandbox mode='$sbox_mode' (want 04755)"
  }
  for must in /opt/google/chrome/chrome /etc/apt/sources.list.d/google-chrome.sources /usr/share/keyrings/google-chrome.gpg /etc/cron.daily/google-chrome; do
    debugfs -R "stat $must" "$target" 2>&1 | grep -q 'Inode:' || {
      rm -f "$p2_tmp"
      fail "debugfs ($label): missing $must on ext2 filesystem"
    }
  done
  rm -f "$p2_tmp"
  log "e2fsck -fn + debugfs ($label): PASS (chrome-sandbox=04755)"
}

if [ "$MODE" = "chroot-selftest" ]; then
  [ "$(id -u)" -eq 0 ] || fail "--mode chroot-selftest requires root (run with sudo on Linux)"
  for c in mount umount chroot e2fsck debugfs; do
    command -v "$c" >/dev/null || fail "missing $c"
  done

  WORK_EXT2="$OUT_DIR/selftest_root.ext2"
  MNT="$OUT_DIR/mnt"
  rm -rf "$WORK_EXT2" "$MNT"
  cp --sparse=auto "$DISK" "$WORK_EXT2"
  mkdir -p "$MNT"

  cleanup_selftest() {
    for mp in dev/pts dev proc sys; do
      mountpoint -q "$MNT/$mp" 2>/dev/null && umount -lf "$MNT/$mp" 2>/dev/null || true
    done
    mountpoint -q "$MNT" 2>/dev/null && umount -lf "$MNT" 2>/dev/null || true
    rmdir "$MNT" 2>/dev/null || true
    [ "$KEEP_DISK" -eq 1 ] || rm -f "$WORK_EXT2"
  }
  trap cleanup_selftest EXIT

  mount -o loop "$WORK_EXT2" "$MNT"
  mount -t proc proc "$MNT/proc"
  mount -t sysfs sysfs "$MNT/sys"
  mount --bind /dev "$MNT/dev"
  mount --bind /dev/pts "$MNT/dev/pts"
  # Copy host resolv.conf so chroot can reach deb.debian.org and dl.google.com
  cp -L /etc/resolv.conf "$MNT/etc/resolv.conf"

  DEB_IN_CHROOT="$DEB_SRC"
  if [ -f "$DEB_SRC" ]; then
    cp -f "$DEB_SRC" "$MNT/tmp/staged_chrome.deb"
    DEB_IN_CHROOT="/tmp/staged_chrome.deb"
  fi

  write_guest_install_script "$MNT/tmp/hobbyos-c3-install.sh" "$DEB_IN_CHROOT"
  write_guest_persist_script "$MNT/tmp/hobbyos-c3-verify-persist.sh"

  log "Phase 1: running official Chrome .deb install inside Debian 13 $DEB_ARCH chroot"
  chroot "$MNT" /usr/bin/env -i HOME=/root PATH=/usr/sbin:/usr/bin:/sbin:/bin \
    /bin/bash /tmp/hobbyos-c3-install.sh 2>&1 | tee "$OUT_DIR/phase1.log"
  grep -q '\[C3\] INSTALL_PHASE1_PASS' "$OUT_DIR/phase1.log" || fail "Phase 1 marker missing"

  log "Phase 2: verifying persistence inside chroot"
  chroot "$MNT" /usr/bin/env -i HOME=/root PATH=/usr/sbin:/usr/bin:/sbin:/bin \
    /bin/bash /tmp/hobbyos-c3-verify-persist.sh 2>&1 | tee "$OUT_DIR/phase2.log"
  grep -q '\[C3\] PERSIST_PHASE2_PASS' "$OUT_DIR/phase2.log" || fail "Phase 2 marker missing"

  rm -f "$MNT/tmp/staged_chrome.deb" "$MNT/tmp/hobbyos-c3-install.sh" "$MNT/tmp/hobbyos-c3-verify-persist.sh"
  for mp in dev/pts dev proc sys; do umount -lf "$MNT/$mp"; done
  umount "$MNT"

  fsck_and_inspect_gpt_or_ext2 "$WORK_EXT2" "chroot-selftest"
  if [ "$KEEP_DISK" -eq 1 ]; then
    mv -f "$WORK_EXT2" "$OUT_DIR/installed.img"
    log "saved post-install ext2 image: $OUT_DIR/installed.img"
  fi
  log "RESULT: PASS (chroot-selftest, arch=$ARCH)"
  exit 0
fi

# ---- Guest mode: boot HobbyOS in QEMU (x86_64 KVM or ARM64 TCG/HVF) ----
[ "$MODE" = "guest" ] || fail "unknown --mode $MODE"

WORK_DISK="$OUT_DIR/work.disk.img"
cp -f "$DISK" "$WORK_DISK"
trap '[ "$KEEP_DISK" -eq 1 ] || rm -f "$WORK_DISK"' EXIT

INSTALL_SH="$OUT_DIR/hobbyos-c3-install.sh"
PERSIST_SH="$OUT_DIR/hobbyos-c3-verify-persist.sh"
# Stage pre-boot guest files under /var/tmp (NOT /tmp, which HobbyOS shadows with tmpfs at boot!)
DEB_GUEST_ARG="$DEB_SRC"
if [ -f "$DEB_SRC" ]; then
  DEB_GUEST_ARG="/var/tmp/staged_chrome.deb"
fi
write_guest_install_script "$INSTALL_SH" "$DEB_GUEST_ARG"
write_guest_persist_script "$PERSIST_SH"

# Helper: inject files into Partition 2 of a GPT disk via debugfs
inject_into_gpt() {
  local gpt_disk="$1"
  shift
  local p2_tmp="$OUT_DIR/.p2_edit.ext2"
  local geom start_lba count_lba
  geom="$(python3 - "$gpt_disk" <<'PY'
import struct, sys
with open(sys.argv[1], "rb") as f:
    f.seek(2 * 512 + 128 + 32)
    first_lba, last_lba = struct.unpack("<QQ", f.read(16))
print(f"{first_lba} {last_lba - first_lba + 1}")
PY
)"
  start_lba="$(echo "$geom" | awk '{print $1}')"
  count_lba="$(echo "$geom" | awk '{print $2}')"
  dd if="$gpt_disk" of="$p2_tmp" bs=512 skip="$start_lba" count="$count_lba" status=none
  local cmds="$OUT_DIR/.dbg.cmds"
  : > "$cmds"
  while [ $# -gt 0 ]; do
    local spec="$1"; shift
    local src="${spec%%:*}"
    local rest="${spec#*:}"
    local dst="${rest%%:*}"
    local mode="${rest#*:}"
    printf 'rm "%s"\nwrite "%s" "%s"\nsif "%s" mode 010%s\n' "$dst" "$src" "$dst" "$dst" "$mode" >> "$cmds"
  done
  debugfs -w -f "$cmds" "$p2_tmp" >/dev/null 2>&1
  e2fsck -fn "$p2_tmp" >/dev/null
  dd if="$p2_tmp" of="$gpt_disk" bs=512 seek="$start_lba" conv=notrunc status=none
  rm -f "$p2_tmp" "$cmds"
}

run_guest_boot() {
  local boot_name="$1"
  local expected_marker="$2"
  local serial_log="$OUT_DIR/${boot_name}.serial.log"
  local qmp_sock="$OUT_DIR/${boot_name}.qmp"
  rm -f "$serial_log" "$qmp_sock"

  local qcmd=()
  if [ "$ARCH" = "x86_64" ]; then
    local fw=""
    for c in "$HOME/.local/share/OVMF/OVMF_CODE_4M.fd" /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/OVMF/OVMF_CODE.fd; do
      [ -f "$c" ] && { fw="$c"; break; }
    done
    [ -n "$fw" ] || fail "OVMF firmware not found"
    local fw_copy="$OUT_DIR/ovmf_${boot_name}.fd"
    cp -f "$fw" "$fw_copy"
    qcmd=(qemu-system-x86_64 -M q35 -smp 4 -m 8192M
          -drive "if=pflash,format=raw,file=$fw_copy"
          -display none -serial "file:$serial_log"
          -device pcie-root-port,id=pcie.1,bus=pcie.0,slot=1
          -drive "file=$WORK_DISK,format=raw,id=disk0,if=none"
          -device nvme,drive=disk0,serial=1234,bus=pcie.1
          -netdev user,id=net0
          -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56
          -device virtio-gpu-pci -vga none
          -action shutdown=poweroff
          -qmp "unix:$qmp_sock,server,nowait")
    [ -e /dev/kvm ] && [ "${SKIP_KVM:-0}" != "1" ] && qcmd+=(-enable-kvm -cpu host)
  else
    local fw=""
    for c in "$HOME/.local/share/AAVMF/AAVMF_CODE.fd" /opt/homebrew/share/qemu/edk2-aarch64-code.fd /usr/share/AAVMF/AAVMF_CODE.fd /usr/share/qemu-efi-aarch64/QEMU_EFI.fd; do
      [ -f "$c" ] && { fw="$c"; break; }
    done
    [ -n "$fw" ] || fail "AAVMF firmware not found"
    local default_hvf=0
    if [ "$(uname -s)" = "Darwin" ] && [ "$(uname -m)" = "arm64" ]; then
      default_hvf=1
    fi
    local machine="virt,highmem=on"
    local accel="tcg,thread=multi"
    local cpu="cortex-a53"
    local extra_flags=(-semihosting)
    if [ "${HOBBYOS_ARM_HVF:-$default_hvf}" = "1" ]; then
      machine="virt,gic-version=3,highmem=on"; accel="hvf"; cpu="host"; extra_flags=()
    fi
    qcmd=(qemu-system-aarch64 -M "$machine" -cpu "$cpu" -smp 4 -m 16384M
          -accel "$accel" -bios "$fw"
          -display none -serial "file:$serial_log"
          -drive "if=none,file=$WORK_DISK,format=raw,id=hd0"
          -device virtio-blk-device,drive=hd0
          -device virtio-gpu-device -device virtio-keyboard-device -device virtio-tablet-device
          -netdev user,id=net0
          -device virtio-net-device,netdev=net0,mac=52:54:00:12:34:56
          "${extra_flags[@]}" -action shutdown=poweroff
          -qmp "unix:$qmp_sock,server,nowait")
  fi

  log "starting $boot_name (timeout=${TIMEOUT}s): ${qcmd[*]}"
  "${qcmd[@]}" > "$OUT_DIR/${boot_name}.qemu.out" 2> "$OUT_DIR/${boot_name}.qemu.err" &
  local qpid=$!

  local deadline=$(( $(date +%s) + TIMEOUT ))
  local ok=0
  while [ "$(date +%s)" -lt "$deadline" ]; do
    if [ -f "$serial_log" ]; then
      if grep -aq "$expected_marker" "$serial_log"; then
        ok=1; break
      fi
      if grep -aqE '\[C3\] FAIL|KERNEL PANIC|\[KERNEL\] FATAL' "$serial_log"; then
        break
      fi
    fi
    kill -0 "$qpid" 2>/dev/null || break
    sleep 1
  done

  # Give ext2 flusher 2s to commit after marker, then clean poweroff/terminate
  [ "$ok" -eq 1 ] && sleep 2
  if kill -0 "$qpid" 2>/dev/null; then
    kill -TERM "$qpid" 2>/dev/null || true
    for _ in 1 2 3 4 5; do
      kill -0 "$qpid" 2>/dev/null || break
      sleep 1
    done
    kill -KILL "$qpid" 2>/dev/null || true
  fi
  wait "$qpid" 2>/dev/null || true

  [ "$ok" -eq 1 ] || fail "$boot_name did not reach '$expected_marker' (see $serial_log)"
  grep -aqE 'KERNEL PANIC|\[KERNEL\] FATAL|\[LOCKERR\]|\[BLOCKHOLD\]' "$serial_log" && \
    fail "$boot_name hit kernel fault/lock error (see $serial_log)"
  log "$boot_name: PASS"
}

# Boot 1: Install official Chrome .deb (staged under /var/tmp, outside HobbyOS's boot /tmp tmpfs)
printf '@root /bin/bash /var/tmp/hobbyos-c3-install.sh\n' > "$OUT_DIR/xstart_b1.txt"
INJECT_B1=("${OUT_DIR}/xstart_b1.txt:XSTART.TXT:0644" "${INSTALL_SH}:var/tmp/hobbyos-c3-install.sh:0755")
[ -f "$DEB_SRC" ] && INJECT_B1+=("${DEB_SRC}:var/tmp/staged_chrome.deb:0644")
inject_into_gpt "$WORK_DISK" "${INJECT_B1[@]}"
run_guest_boot "boot1_install" "\[C3\] INSTALL_PHASE1_PASS"
fsck_and_inspect_gpt_or_ext2 "$WORK_DISK" "boot1"

# Boot 2: Reboot persistence check
printf '@root /bin/bash /var/tmp/hobbyos-c3-verify-persist.sh\n' > "$OUT_DIR/xstart_b2.txt"
inject_into_gpt "$WORK_DISK" \
  "${OUT_DIR}/xstart_b2.txt:XSTART.TXT:0644" \
  "${PERSIST_SH}:var/tmp/hobbyos-c3-verify-persist.sh:0755"
run_guest_boot "boot2_persist" "\[C3\] PERSIST_PHASE2_PASS"
fsck_and_inspect_gpt_or_ext2 "$WORK_DISK" "boot2"

if [ "$KEEP_DISK" -eq 1 ]; then
  mv -f "$WORK_DISK" "$OUT_DIR/installed.img"
  log "saved post-install GPT disk: $OUT_DIR/installed.img"
fi
log "RESULT: PASS (guest, arch=$ARCH)"
