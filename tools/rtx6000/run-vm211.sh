#!/usr/bin/env bash
# tools/rtx6000/run-vm211.sh — Parameterized HobbyOS VM 211 (nv-hobbyos)
# staging, /EXT ext2 image prep (AD102 GSP firmware before NFS mounts),
# NFS export, disk prep (incl. /LIB64, /lib64/ld-linux-x86-64.so.2, M4 probes),
# and test runner.
#
# Never hardcodes 10.0.2.2: NFS_SERVER must match the host IP reachable by
# VM 211 (e.g., NFS_SERVER=192.168.0.210).
#
# Usage:
#   NFS_SERVER=<ip> tools/rtx6000/run-vm211.sh [stage|cpdata|build|export|boot|bench|all]
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

CMD="${1:-all}"
NFS_SERVER="${NFS_SERVER:-}"
MODE="${RTX_MODE:-probe}"
VMID="${VMID:-211}"
EXPORT_DIR="${RTX_EXPORT:-/srv/nfs/staging}"
GAME_EXPORT="${RTX_GAME_EXPORT:-/srv/nfs/cp-game}"
RW_EXPORT="${RTX_RW_EXPORT:-/srv/nfs/rimworld}"
OUT="${RTX_OUT:-$ROOT/obj/rtx6000}"
QMP_SOCK="${QMP_SOCK:-/var/run/qemu-server/${VMID}.qmp}"
DISK_IMG="${DISK_IMG:-$ROOT/disk.img}"
CPDATA_IMG="${CPDATA_IMG:-$OUT/cpdata-vm211.img}"
CPDATA_SIZE="${CPDATA_SIZE:-2G}"
WINE_CPUS="${RTX_WINE_CPUS:-8}"
VKW="${CP_VK_WORK:-$HOME/cp/vk2-build}"
[ -d "$VKW/sysroot-glibc231" ] || VKW="$HOME/cp/vk-build"

say() { printf '[vm211] %s\n' "$*"; }
die() { printf '[vm211] ERROR: %s\n' "$*" >&2; exit 2; }

require_nfs_ip() {
  [ -n "$NFS_SERVER" ] || die "NFS_SERVER must be set (e.g. NFS_SERVER=192.168.0.210)"
}

do_stage() {
  STAGE_DEST="$EXPORT_DIR" bash "$ROOT/tools/rtx6000/stage-ext.sh"
}

do_cpdata() {
  # Kernel nv_gsp_init() mounts /EXT from NVMe nsid=2 (cpdata.img) during boot
  # before userspace or NFS starts, so AD102 GSP firmware MUST live in /EXT/fw
  # on the ext2 image itself (never committed to git).
  mkdir -p "$OUT"
  local EXT_TREE="$OUT/ext-tree"
  rm -rf "$EXT_TREE"
  mkdir -p "$EXT_TREE/fw/nvidia/ad102/gsp" "$EXT_TREE/pfx" "$EXT_TREE/vk"
  local fw_src=""
  for d in "$EXPORT_DIR/EXT/fw/nvidia/ad102/gsp" "/srv/nfs/staging/fw" "/lib/firmware/nvidia/ad102/gsp"; do
    if [ -d "$d" ]; then fw_src="$d"; break; fi
  done
  [ -n "$fw_src" ] || die "no AD102 GSP firmware directory found for /EXT/fw"
  cp -Lf "$fw_src"/*.bin "$EXT_TREE/fw/nvidia/ad102/gsp/" 2>/dev/null || \
    die "missing decompressed *-570.144.bin firmware in $fw_src"
  if [ -d "$EXPORT_DIR/CP/VK/lib" ]; then
    cp -aL "$EXPORT_DIR/CP/VK"/* "$EXT_TREE/vk/"
  fi
  rm -f "$CPDATA_IMG"
  truncate -s "$CPDATA_SIZE" "$CPDATA_IMG"
  PATH="/usr/sbin:/sbin:$PATH" mke2fs -q -F -t ext2 -b 4096 -I 256 -O ^dir_index -m 0 \
    -L cpdata -E root_owner=0:0 -d "$EXT_TREE" "$CPDATA_IMG" || die "mke2fs failed on $CPDATA_IMG"
  say "built ext2 /EXT image $CPDATA_IMG ($CPDATA_SIZE) with $(ls "$EXT_TREE/fw/nvidia/ad102/gsp" | wc -l) fw blobs"
}

do_build_launcher() {
  require_nfs_ip
  mkdir -p "$OUT"
  make ARCH=intel BROWSER_SKIP=1 TOOLS_SKIP=1 hobbyos.elf disk.img obj/intel/libc.a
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
    -DRTX_WINE_CPUS="\"$WINE_CPUS\"" \
    ${RTX_VKD3D_CONFIG+-DRTX_VKD3D_CONFIG="\"$RTX_VKD3D_CONFIG\""} \
    ${RTX_WINEDEBUG+-DRTX_WINEDEBUG="\"$RTX_WINEDEBUG\""} \
    -c "$ROOT/tools/rtx6000/rtxlaunch.c" -o "$OUT/rtxlaunch.o"
  ld.lld -T src/user/linker.ld -e _start -o "$OUT/rtxlaunch.elf" "$OUT/rtxlaunch.o" obj/intel/libc.a
  llvm-objcopy -O binary "$OUT/rtxlaunch.elf" "$OUT/RTXLAUNCH.BIN"

  # Inject /RTXLAUNCH.BIN, /NFSSERVER, /RTXMODE, /XSTART.TXT, and glibc 2.31 ld+libs
  cp -f "$DISK_IMG" "$OUT/disk-vm211.img"
  printf '%s\n' "$NFS_SERVER" > "$OUT/NFSSERVER"
  printf '%s\n' "$MODE" > "$OUT/RTXMODE"
  printf '/RTXLAUNCH.BIN %s\n' "$MODE" > "$OUT/XSTART.TXT"
  mcopy -o -i "$OUT/disk-vm211.img" "$OUT/RTXLAUNCH.BIN" ::/RTXLAUNCH.BIN
  mcopy -o -i "$OUT/disk-vm211.img" "$OUT/NFSSERVER" ::/NFSSERVER
  mcopy -o -i "$OUT/disk-vm211.img" "$OUT/RTXMODE" ::/RTXMODE
  mcopy -o -i "$OUT/disk-vm211.img" "$OUT/XSTART.TXT" ::/XSTART.TXT

  local XSCREEN="${RTX_XSCREEN:-}"
  if [ -z "$XSCREEN" ] && [ "$MODE" = "cp2077" ]; then
    XSCREEN="1280x720"
  fi
  if [ -n "$XSCREEN" ]; then
    rm -f "$OUT/XSESSION.ENV"
    mcopy -o -i "$OUT/disk-vm211.img" ::/X11/XSESSION.ENV "$OUT/XSESSION.ENV" 2>/dev/null || : > "$OUT/XSESSION.ENV"
    grep -v -E '^(HB_SECOND_SCREEN|HB_SCREEN_SIZE)=' "$OUT/XSESSION.ENV" > "$OUT/XSESSION.ENV.tmp" || true
    mv "$OUT/XSESSION.ENV.tmp" "$OUT/XSESSION.ENV"
    printf 'HB_SECOND_SCREEN=0\nHB_SCREEN_SIZE=%s\n' "$XSCREEN" >> "$OUT/XSESSION.ENV"
    (mdir -i "$OUT/disk-vm211.img" ::/X11 </dev/null >/dev/null 2>&1 || mmd -i "$OUT/disk-vm211.img" ::/X11 </dev/null)
    mcopy -o -i "$OUT/disk-vm211.img" "$OUT/XSESSION.ENV" ::/X11/XSESSION.ENV </dev/null
    say "staged ::/X11/XSESSION.ENV with HB_SECOND_SCREEN=0 HB_SCREEN_SIZE=$XSCREEN"
  fi

  local LDIR="$VKW/sysroot-glibc231/lib/x86_64-linux-gnu"
  if [ -d "$LDIR" ]; then
    mmd -i "$OUT/disk-vm211.img" ::/lib64 ::/LIB64 2>/dev/null || true
    mcopy -o -i "$OUT/disk-vm211.img" "$LDIR/ld-2.31.so" ::/lib64/ld-linux-x86-64.so.2
    for pair in "libc-2.31.so:libc.so.6" "libm-2.31.so:libm.so.6" \
                "libpthread-2.31.so:libpthread.so.0" "libdl-2.31.so:libdl.so.2" \
                "librt-2.31.so:librt.so.1" "libgcc_s.so.1:libgcc_s.so.1"; do
      local src="${pair%%:*}" dst="${pair##*:}"
      [ -f "$LDIR/$src" ] && mcopy -o -i "$OUT/disk-vm211.img" "$LDIR/$src" "::/LIB64/$dst"
    done
  fi
  for extra in libz.so.1 libudev.so.1 libasound.so.2 libpulse.so.0 libpulse-simple.so.0 \
               libnss_files.so.2 libresolv.so.2; do
    [ -f "$EXPORT_DIR/LIB64/$extra" ] && \
      mcopy -o -i "$OUT/disk-vm211.img" "$EXPORT_DIR/LIB64/$extra" "::/LIB64/$extra"
  done
  if [ -f "$EXPORT_DIR/LIB64/libz.so.1" ]; then
    mmd -i "$OUT/disk-vm211.img" ::/lib ::/lib/x86_64-linux-gnu 2>/dev/null || true
    mcopy -o -i "$OUT/disk-vm211.img" "$EXPORT_DIR/LIB64/libz.so.1" "::/lib/x86_64-linux-gnu/libz.so.1"
  fi
  if [ -d "$EXPORT_DIR/CP/VK/bin" ]; then
    for pair in "vkenum:VKENUM.ELF" "vulkaninfo:VULKANINFO.ELF" \
                "vkcubex:VKCUBEX.ELF" "gl_probe:GLPROBE.ELF"; do
      local src="${pair%%:*}" dst="${pair##*:}"
      [ -f "$EXPORT_DIR/CP/VK/bin/$src" ] && \
        mcopy -o -i "$OUT/disk-vm211.img" "$EXPORT_DIR/CP/VK/bin/$src" "::/$dst"
    done
  fi
  say "staged $OUT/disk-vm211.img with NFS_SERVER=$NFS_SERVER mode=$MODE"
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
  cpdata) do_cpdata ;;
  build)  do_build_launcher ;;
  export) do_export ;;
  boot)   do_boot_proxmox ;;
  bench)  do_bench ;;
  all)    do_stage; do_cpdata; do_build_launcher; do_export; do_boot_proxmox ;;
  *)      die "unknown command '$CMD'" ;;
esac
