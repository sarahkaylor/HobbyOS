#!/usr/bin/env bash
# tools/steam/test_steam_install.sh — Gate S1 Official Steam .deb Install Harness.
#
# Validates unmodified official Steam installation (steam_latest.deb) via
# HTTPS download + apt-get/dpkg inside a visible xterm on the HobbyOS x86_64
# IceWM desktop, followed by dpkg --verify, reboot persistence, QMP screenshot
# capture, and host e2fsck -fn == 0.
#
# Usage:
#   bash tools/steam/test_steam_install.sh --disk PATH [options]
#
# Options:
#   --mode guest|chroot-selftest  Execution mode (default: guest)
#   --disk PATH                   Bootable HobbyOS GPT disk.img (guest) or ext2 (chroot-selftest)
#   --deb PATH_OR_URL             Override official Steam .deb URL or local file path
#   --out DIR                     Output log/artifact dir (default: /var/tmp/steam-x64-rootfs/s1_run)
#   --timeout SEC                 Per-boot timeout in seconds (default: 420)
#   --keep-disk                   Preserve post-install disk image in --out/installed.img
#   -h, --help                    Show this help
set -euo pipefail

MODE="guest"
DISK=""
DEB_SRC="https://cdn.fastly.steamstatic.com/client/installer/steam.deb"
OUT_DIR="/var/tmp/steam-x64-rootfs/s1_run"
TIMEOUT=420
KEEP_DISK=0

usage() {
  sed -n '2,20p' "$0" | sed 's/^# \{0,1\}//'
  exit "${1:-0}"
}

while [ $# -gt 0 ]; do
  case "$1" in
    --mode) MODE="$2"; shift 2 ;;
    --disk) DISK="$2"; shift 2 ;;
    --deb) DEB_SRC="$2"; shift 2 ;;
    --out) OUT_DIR="$2"; shift 2 ;;
    --timeout) TIMEOUT="$2"; shift 2 ;;
    --keep-disk) KEEP_DISK=1; shift ;;
    -h|--help) usage 0 ;;
    *) echo "test_steam_install: unknown option: $1" >&2; usage 2 ;;
  esac
done

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
export PATH="/usr/sbin:/sbin:/opt/homebrew/opt/e2fsprogs/sbin:/opt/homebrew/sbin:$PATH"
mkdir -p "$OUT_DIR"

log() { printf '[S1] %s\n' "$*"; }
fail() { printf '[S1] FAIL: %s\n' "$*" >&2; exit 1; }

[ -n "$DISK" ] && [ -f "$DISK" ] || fail "--disk PATH is required and must exist"

write_guest_install_script() {
  local dst="$1"
  local deb_location="$2"
  cat > "$dst" <<EOF
#!/usr/bin/env bash
set -uo pipefail
export DEBIAN_FRONTEND=noninteractive
export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
LOG="/var/log/hobbyos-s1-install.log"
DONE="/var/log/hobbyos-s1-install.done"
rm -f "\$LOG" "\$DONE"

run_install() {
  local DEB_FILE="/tmp/steam_latest.deb"
  echo "============================================================"
  echo " HobbyOS x86_64 — Gate S1 Official Steam Installer"
  echo "============================================================"
  if [ -f "${deb_location}" ]; then
    echo "[S1] using staged .deb: ${deb_location}"
    cp -f "${deb_location}" "\$DEB_FILE"
  else
    echo "[S1] downloading official steam.deb via HTTPS:"
    echo "     ${deb_location}"
    curl -fSL --retry 3 --retry-delay 2 "${deb_location}" -o "\$DEB_FILE"
  fi

  local SHA SZ
  SHA="\$(sha256sum "\$DEB_FILE" | awk '{print \$1}')"
  SZ="\$(stat -c '%s' "\$DEB_FILE")"
  echo "[S1] steam_latest.deb bytes=\$SZ sha256=\$SHA"

  echo "[S1] running apt-get update"
  apt-get update -o Acquire::AllowInsecureRepositories=false

  echo "[S1] running apt-get install -y \$DEB_FILE"
  apt-get install -y "\$DEB_FILE"

  echo "[S1] running dpkg --verify steam-launcher"
  dpkg --verify steam-launcher

  echo "[S1] verifying installed Steam payload"
  [ -x /usr/bin/steam ] || { echo "[S1] FAIL missing /usr/bin/steam"; return 1; }
  [ -s /usr/lib/steam/bootstraplinux_ubuntu12_32.tar.xz ] || {
    echo "[S1] FAIL missing /usr/lib/steam/bootstraplinux_ubuntu12_32.tar.xz"; return 1;
  }
  [ -f /etc/apt/sources.list.d/steam-stable.list ] || {
    echo "[S1] FAIL missing /etc/apt/sources.list.d/steam-stable.list"; return 1;
  }
  [ -s /usr/share/keyrings/steam.gpg ] || {
    echo "[S1] FAIL missing /usr/share/keyrings/steam.gpg"; return 1;
  }
  local VER BOOT_SZ
  VER="\$(dpkg-query -W -f='\${Version}' steam-launcher)"
  BOOT_SZ="\$(stat -c '%s' /usr/lib/steam/bootstraplinux_ubuntu12_32.tar.xz)"
  echo "[S1] steam-launcher=\${VER} bootstrap_bytes=\${BOOT_SZ}"
  rm -f "\$DEB_FILE"
  sync
  echo "[S1] INSTALL_VERIFY_OK version=\${VER}"
  return 0
}

if run_install 2>&1 | tee "\$LOG"; then
  VER="\$(dpkg-query -W -f='\${Version}' steam-launcher 2>/dev/null || echo unknown)"
  printf '[S1] INSTALL_PHASE1_PASS version=%s\n' "\$VER" > "\$DONE"
  if [ "\${HOBBYOS_NO_SLEEP:-0}" != "1" ] && command -v zenity >/dev/null 2>&1; then
    DISPLAY="\${DISPLAY:-:0}" zenity --text-info \
      --title="Steam Installer (Gate S1) - steam-launcher \${VER}" \
      --width=780 --height=480 --filename="\$LOG" >/dev/null 2>&1 &
    sleep 5
  fi
  echo "[S1] INSTALL_PHASE1_PASS version=\${VER}"
else
  printf '[S1] FAIL install_failed\n' > "\$DONE"
  exit 1
fi
EOF
  chmod 0755 "$dst"
}

write_guest_persist_script() {
  local dst="$1"
  cat > "$dst" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
echo "[S1] boot 2: verifying post-reboot persistence"
dpkg --verify steam-launcher
[ -x /usr/bin/steam ] || { echo "[S1] FAIL post-reboot missing /usr/bin/steam"; exit 1; }
[ -s /usr/lib/steam/bootstraplinux_ubuntu12_32.tar.xz ] || {
  echo "[S1] FAIL post-reboot missing /usr/lib/steam/bootstraplinux_ubuntu12_32.tar.xz"; exit 1;
}
[ -f /etc/apt/sources.list.d/steam-stable.list ] || {
  echo "[S1] FAIL post-reboot missing /etc/apt/sources.list.d/steam-stable.list"; exit 1;
}
[ -s /usr/share/keyrings/steam.gpg ] || {
  echo "[S1] FAIL post-reboot missing /usr/share/keyrings/steam.gpg"; exit 1;
}
VER="$(dpkg-query -W -f='${Version}' steam-launcher)"
sync
echo "[S1] PERSIST_PHASE2_PASS version=$VER"
EOF
  chmod 0755 "$dst"
}

fsck_and_inspect_gpt_or_ext2() {
  local img="$1"
  local label="$2"
  local p2_tmp="$OUT_DIR/.p2_${label}.ext2"
  local target="$img"

  if python3 -c 'import sys; f=open(sys.argv[1],"rb"); f.seek(512); sys.exit(0 if f.read(8)==b"EFI PART" else 1)' "$img"; then
    python3 - "$img" "$p2_tmp" <<'PY'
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
PY
    target="$p2_tmp"
  fi

  log "running e2fsck -fn ($label)"
  e2fsck -fn "$target" > "$OUT_DIR/e2fsck_${label}.log" 2>&1 || {
    cat "$OUT_DIR/e2fsck_${label}.log" >&2
    rm -f "$p2_tmp"
    fail "e2fsck -fn failed ($label)"
  }
  for must in /usr/bin/steam /usr/lib/steam/bootstraplinux_ubuntu12_32.tar.xz \
              /etc/apt/sources.list.d/steam-stable.list /usr/share/keyrings/steam.gpg; do
    debugfs -R "stat $must" "$target" 2>&1 | grep -q 'Inode:' || {
      rm -f "$p2_tmp"
      fail "debugfs ($label): missing $must on ext2 filesystem"
    }
  done
  rm -f "$p2_tmp"
  log "e2fsck -fn + debugfs ($label): PASS"
}

if [ "$MODE" = "chroot-selftest" ]; then
  [ "$(id -u)" -eq 0 ] || fail "--mode chroot-selftest requires root"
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
  cp -L /etc/resolv.conf "$MNT/etc/resolv.conf"

  DEB_IN_CHROOT="$DEB_SRC"
  if [ -f "$DEB_SRC" ]; then
    cp -f "$DEB_SRC" "$MNT/var/tmp/staged_steam.deb"
    DEB_IN_CHROOT="/var/tmp/staged_steam.deb"
  fi

  write_guest_install_script "$MNT/var/tmp/hobbyos-s1-install.sh" "$DEB_IN_CHROOT"
  write_guest_persist_script "$MNT/var/tmp/hobbyos-s1-verify-persist.sh"

  chroot "$MNT" /usr/bin/env -i HOME=/root PATH=/usr/sbin:/usr/bin:/sbin:/bin \
    /bin/bash -c "HOBBYOS_NO_SLEEP=1 /var/tmp/hobbyos-s1-install.sh" 2>&1 | tee "$OUT_DIR/phase1.log"
  grep -q '\[S1\] INSTALL_PHASE1_PASS' "$OUT_DIR/phase1.log" || fail "Phase 1 marker missing"

  chroot "$MNT" /usr/bin/env -i HOME=/root PATH=/usr/sbin:/usr/bin:/sbin:/bin \
    /bin/bash /var/tmp/hobbyos-s1-verify-persist.sh 2>&1 | tee "$OUT_DIR/phase2.log"
  grep -q '\[S1\] PERSIST_PHASE2_PASS' "$OUT_DIR/phase2.log" || fail "Phase 2 marker missing"

  rm -f "$MNT/var/tmp/staged_steam.deb" "$MNT/var/tmp/hobbyos-s1-install.sh" "$MNT/var/tmp/hobbyos-s1-verify-persist.sh"
  for mp in dev/pts dev proc sys; do umount -lf "$MNT/$mp"; done
  umount "$MNT"

  fsck_and_inspect_gpt_or_ext2 "$WORK_EXT2" "chroot-selftest"
  if [ "$KEEP_DISK" -eq 1 ]; then
    mv -f "$WORK_EXT2" "$OUT_DIR/installed.img"
  fi
  log "RESULT: PASS (chroot-selftest)"
  exit 0
fi

[ "$MODE" = "guest" ] || fail "unknown --mode $MODE"

WORK_DISK="$OUT_DIR/work.disk.img"
cp --sparse=always -f "$DISK" "$WORK_DISK"
trap '[ "$KEEP_DISK" -eq 1 ] || rm -f "$WORK_DISK"' EXIT

INSTALL_SH="$OUT_DIR/hobbyos-s1-install.sh"
PERSIST_SH="$OUT_DIR/hobbyos-s1-verify-persist.sh"
DEB_GUEST_ARG="$DEB_SRC"
if [ -f "$DEB_SRC" ]; then
  DEB_GUEST_ARG="/var/tmp/staged_steam.deb"
fi
write_guest_install_script "$INSTALL_SH" "$DEB_GUEST_ARG"
write_guest_persist_script "$PERSIST_SH"

inject_into_gpt() {
  local gpt_disk="$1"
  shift
  local p2_tmp="$OUT_DIR/.p2_edit.ext2"
  local start_b
  start_b="$(python3 - "$gpt_disk" "$p2_tmp" <<'PY'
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
  python3 - "$p2_tmp" "$gpt_disk" "$start_b" <<'PY'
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
  rm -f "$p2_tmp" "$cmds"
}

capture_png() {
  local qmp_sock="$1"
  local png_out="$2"
  local ppm_tmp="${png_out%.png}.ppm"
  if python3 "$ROOT/tools/steam/qmp_shot.py" "$qmp_sock" "$ppm_tmp" >/dev/null 2>&1; then
    python3 - "$ppm_tmp" "$png_out" <<'PY'
import sys
from PIL import Image
Image.open(sys.argv[1]).save(sys.argv[2])
PY
    rm -f "$ppm_tmp"
    log "captured screenshot: $png_out"
    return 0
  fi
  return 1
}

run_guest_boot() {
  local boot_name="$1"
  local expected_marker="$2"
  local take_shot="$3"
  local serial_log="$OUT_DIR/${boot_name}.serial.log"
  local qmp_sock="$OUT_DIR/${boot_name}.qmp"
  rm -f "$serial_log" "$qmp_sock"

  local fw_code="" fw_vars=""
  for c in "$HOME/.local/share/OVMF/OVMF_CODE_4M.fd" /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/OVMF/OVMF_CODE.fd; do
    [ -f "$c" ] && { fw_code="$c"; break; }
  done
  [ -n "$fw_code" ] || fail "OVMF_CODE_4M.fd not found"
  for v in /usr/share/OVMF/OVMF_VARS_4M.fd "$(dirname "$fw_code")/OVMF_VARS_4M.fd"; do
    [ -f "$v" ] && { fw_vars="$v"; break; }
  done

  local fw_code_copy="$OUT_DIR/ovmf_code_${boot_name}.fd"
  cp -f "$fw_code" "$fw_code_copy"
  local pflash_args=(-drive "if=pflash,format=raw,unit=0,file=$fw_code_copy")
  if [ -n "$fw_vars" ]; then
    local fw_vars_copy="$OUT_DIR/ovmf_vars_${boot_name}.fd"
    cp -f "$fw_vars" "$fw_vars_copy"
    pflash_args+=(-drive "if=pflash,format=raw,unit=1,file=$fw_vars_copy")
  fi

  local qcmd=(qemu-system-x86_64 -M q35,vmport=on -smp 4 -m 8192M
        "${pflash_args[@]}"
        -display none -serial "file:$serial_log"
        -device pcie-root-port,id=pcie.1,bus=pcie.0,slot=1
        -drive "file=$WORK_DISK,format=raw,id=disk0,if=none"
        -device nvme,drive=disk0,serial=1234,bus=pcie.1
        -netdev user,id=net0
        -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56
        -device virtio-tablet-pci
        -action shutdown=poweroff
        -qmp "unix:$qmp_sock,server,nowait")
  [ -e /dev/kvm ] && [ "${SKIP_KVM:-0}" != "1" ] && qcmd+=(-enable-kvm -cpu host)

  log "starting $boot_name (timeout=${TIMEOUT}s)"
  "${qcmd[@]}" > "$OUT_DIR/${boot_name}.qemu.out" 2> "$OUT_DIR/${boot_name}.qemu.err" &
  local qpid=$!

  local deadline=$(( $(date +%s) + TIMEOUT ))
  local ok=0 mid_shot=0 final_shot=0
  while [ "$(date +%s)" -lt "$deadline" ]; do
    if [ -f "$serial_log" ]; then
      if [ "$take_shot" -eq 1 ] && [ "$mid_shot" -eq 0 ] && grep -aq "XSTART: spawned" "$serial_log"; then
        sleep 8
        capture_png "$qmp_sock" "$OUT_DIR/steam_deb_install_progress.png" || true
        mid_shot=1
      fi
      if grep -aq "$expected_marker" "$serial_log"; then
        ok=1
        if [ "$take_shot" -eq 1 ] && [ "$final_shot" -eq 0 ]; then
          sleep 2
          capture_png "$qmp_sock" "$OUT_DIR/steam_deb_install_hobbyos.png" || true
          final_shot=1
        fi
        break
      fi
      if grep -aqE '\[S1\] FAIL|KERNEL PANIC|\[KERNEL\] FATAL|PXE-E16' "$serial_log"; then
        break
      fi
    fi
    kill -0 "$qpid" 2>/dev/null || break
    sleep 1
  done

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

# Boot 1: Install official steam.deb in HobbyOS desktop session + show GUI window
printf '@root /bin/bash /var/tmp/hobbyos-s1-install.sh\n' > "$OUT_DIR/xstart_b1.txt"
INJECT_B1=(
  "${OUT_DIR}/xstart_b1.txt:XSTART.TXT:0644"
  "${INSTALL_SH}:var/tmp/hobbyos-s1-install.sh:0755"
)
[ -f "$DEB_SRC" ] && INJECT_B1+=("${DEB_SRC}:var/tmp/staged_steam.deb:0644")
inject_into_gpt "$WORK_DISK" "${INJECT_B1[@]}"
run_guest_boot "boot1_install" "\[S1\] INSTALL_PHASE1_PASS" 1
fsck_and_inspect_gpt_or_ext2 "$WORK_DISK" "boot1"

# Boot 2: Reboot persistence check
printf '@root /bin/bash /var/tmp/hobbyos-s1-verify-persist.sh\n' > "$OUT_DIR/xstart_b2.txt"
inject_into_gpt "$WORK_DISK" \
  "${OUT_DIR}/xstart_b2.txt:XSTART.TXT:0644" \
  "${PERSIST_SH}:var/tmp/hobbyos-s1-verify-persist.sh:0755"
run_guest_boot "boot2_persist" "\[S1\] PERSIST_PHASE2_PASS" 0
fsck_and_inspect_gpt_or_ext2 "$WORK_DISK" "boot2"

if [ "$KEEP_DISK" -eq 1 ]; then
  mv -f "$WORK_DISK" "$OUT_DIR/installed.img"
  log "saved post-install GPT disk: $OUT_DIR/installed.img"
fi
log "RESULT: PASS (guest)"
