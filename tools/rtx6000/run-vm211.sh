#!/usr/bin/env bash
# tools/rtx6000/run-vm211.sh — Parameterized HobbyOS VM 211 (nv-hobbyos)
# staging, NFS export, disk prep, and test runner.
#
# Never hardcodes 10.0.2.2: NFS_SERVER must match the Proxmox bridge IP reachable
# by VM 211 (e.g., NFS_SERVER=192.168.100.1).
#
# Usage:
#   NFS_SERVER=<ip> tools/rtx6000/run-vm211.sh [stage|build|export|boot|bench|all]
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

CMD="${1:-all}"
NFS_SERVER="${NFS_SERVER:-}"
MODE="${RTX_MODE:-probe}"
VMID="${VMID:-211}"
EXPORT_DIR="${RTX_EXPORT:-/srv/nfs/rtx6000}"
GAME_EXPORT="${RTX_GAME_EXPORT:-}"
RW_EXPORT="${RTX_RW_EXPORT:-}"
OUT="${RTX_OUT:-$ROOT/obj/rtx6000}"
QMP_SOCK="${QMP_SOCK:-/var/run/qemu-server/${VMID}.qmp}"
DISK_IMG="${DISK_IMG:-$ROOT/disk.img}"

say() { printf '[vm211] %s\n' "$*"; }
die() { printf '[vm211] ERROR: %s\n' "$*" >&2; exit 2; }

require_nfs_ip() {
  [ -n "$NFS_SERVER" ] || die "NFS_SERVER must be set (e.g. NFS_SERVER=192.168.100.1)"
}

do_build_launcher() {
  require_nfs_ip
  mkdir -p "$OUT"
  make ARCH=intel hobbyos.elf disk.img obj/intel/libc.a
  local RESINC
  RESINC="$(clang -print-resource-dir)/include"
  local UCFLAGS=(
    -O2 -Wall -Wextra -g
    -Isrc/user_include -Isrc/user_include/graphics -Isrc/include -Isrc/libc/include
    --target=x86_64-none-elf -ffreestanding -mno-red-zone -nostdinc -isystem "$RESINC" -mcmodel=large
  )
  clang "${UCFLAGS[@]}" \
    -DRTX_NFS_SERVER="\"$NFS_SERVER\"" \
    -DRTX_EXPORT_CP="\"$EXPORT_DIR\"" \
    -DRTX_EXPORT_GAME="\"$GAME_EXPORT\"" \
    -DRTX_EXPORT_RW="\"$RW_EXPORT\"" \
    -c "$ROOT/tools/rtx6000/rtxlaunch.c" -o "$OUT/rtxlaunch.o"
  ld.lld -T src/user/linker.ld -e _start -o "$OUT/rtxlaunch.elf" "$OUT/rtxlaunch.o" obj/intel/libc.a
  llvm-objcopy -O binary "$OUT/rtxlaunch.elf" "$OUT/RTXLAUNCH.BIN"

  # Inject /RTXLAUNCH.BIN, /NFSSERVER, /RTXMODE, and /XSTART.TXT onto disk copy
  cp -f "$DISK_IMG" "$OUT/disk-vm211.img"
  printf '%s\n' "$NFS_SERVER" > "$OUT/NFSSERVER"
  printf '%s\n' "$MODE" > "$OUT/RTXMODE"
  printf '/RTXLAUNCH.BIN %s\n' "$MODE" > "$OUT/XSTART.TXT"
  mcopy -o -i "$OUT/disk-vm211.img" "$OUT/RTXLAUNCH.BIN" ::/RTXLAUNCH.BIN
  mcopy -o -i "$OUT/disk-vm211.img" "$OUT/NFSSERVER" ::/NFSSERVER
  mcopy -o -i "$OUT/disk-vm211.img" "$OUT/RTXMODE" ::/RTXMODE
  mcopy -o -i "$OUT/disk-vm211.img" "$OUT/XSTART.TXT" ::/XSTART.TXT
  say "staged $OUT/disk-vm211.img with NFS_SERVER=$NFS_SERVER mode=$MODE"
}

do_stage() {
  STAGE_DEST="$EXPORT_DIR" bash "$ROOT/tools/rtx6000/stage-ext.sh"
}

do_export() {
  require_nfs_ip
  if [ -x "$ROOT/tools/cp/exports.sh" ]; then
    sudo bash "$ROOT/tools/cp/exports.sh" add "$EXPORT_DIR"
  else
    say "note: ensure $EXPORT_DIR is exported read-only to VM $VMID subnet"
  fi
}

do_boot_proxmox() {
  command -v qm >/dev/null 2>&1 || die "qm not found (run on Proxmox c2)"
  say "starting VM $VMID via qm start"
  qm start "$VMID"
}

do_bench() {
  [ -S "$QMP_SOCK" ] || die "QMP socket not found at $QMP_SOCK"
  python3 "$ROOT/tools/rtx6000/bench-cp2077.py" \
    --mode qmp --qmp "$QMP_SOCK" --out "$OUT/cp2077-bench" --min-fps 60.0
}

case "$CMD" in
  stage)  do_stage ;;
  build)  do_build_launcher ;;
  export) do_export ;;
  boot)   do_boot_proxmox ;;
  bench)  do_bench ;;
  all)    do_stage; do_build_launcher; do_export; do_boot_proxmox ;;
  *)      die "unknown command '$CMD'" ;;
esac
