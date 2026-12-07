#!/usr/bin/env bash
# tools/rtx6000/run-vm211.sh — Parameterized HobbyOS NVIDIA GPU VM launcher
# (RTX 4090 AD102, RTX 5090 GB202 Blackwell, RTX 6000 Ada AD102GL on r1 & c2):
# staging, /EXT ext2 image prep (ad102 + gb202 GSP firmware before NFS mounts),
# NFS export, disk prep (incl. /LIB64, /lib64/ld-linux-x86-64.so.2, M4 probes),
# and test/benchmark runner.
#
# Never hardcodes server IPs or GPU IDs: NFS_SERVER must match the host IP
# reachable by the VM (e.g. VM 400 on r1 or NFS server on c2).
#
# Usage:
#   NFS_SERVER=<ip> [VMID=401|402|211] [RTX_MODE=probe|rimworld|cp2077|all] \
#     tools/rtx6000/run-vm211.sh [stage|cpdata|build|export|boot|bench|all]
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
DISK_OUT="${DISK_OUT:-$OUT/disk-vm${VMID}.img}"
CPDATA_IMG="${CPDATA_IMG:-$OUT/cpdata-vm${VMID}.img}"
CPDATA_SIZE="${CPDATA_SIZE:-2G}"
FW_CHIPS="${RTX_FW_CHIPS:-ad102 gb202}"
REQUIRED_CHIP="${RTX_REQUIRED_CHIP:-}"
FW_ROOT="${FW_ROOT:-}"
BENCH_MIN_FPS="${BENCH_MIN_FPS:-30.0}"
BENCH_RESULTS_DIR="${BENCH_RESULTS_DIR:-}"
AUTO_POWEROFF="${RTX_AUTO_POWEROFF:-0}"
WINE_CPUS="${RTX_WINE_CPUS:-8}"
VKW="${CP_VK_WORK:-$HOME/cp/vk2-build}"
[ -d "$VKW/sysroot-glibc231" ] || VKW="$HOME/cp/vk-build"

say() { printf '[vm%s] %s\n' "$VMID" "$*"; }
die() { printf '[vm%s] ERROR: %s\n' "$VMID" "$*" >&2; exit 2; }

require_nfs_ip() {
  [ -n "$NFS_SERVER" ] || die "NFS_SERVER must be set (IPv4 reachable by VM $VMID)"
}

do_stage() {
  STAGE_DEST="$EXPORT_DIR" STAGE_FW_CHIPS="$FW_CHIPS" FW_ROOT="$FW_ROOT" \
    bash "$ROOT/tools/rtx6000/stage-ext.sh"
}

copy_chip_fw() {
  local chip="$1"
  local dst="$2"
  mkdir -p "$dst"
  local candidates=()
  if [ "$chip" = "ad102" ]; then
    [ -n "${AD102_FW_DIR:-}" ] && candidates+=("$AD102_FW_DIR")
    [ -n "${FW_DIR:-}" ] && candidates+=("$FW_DIR")
  elif [ "$chip" = "gb202" ]; then
    [ -n "${GB202_FW_DIR:-}" ] && candidates+=("$GB202_FW_DIR")
  fi
  [ -n "$FW_ROOT" ] && candidates+=("$FW_ROOT/$chip/gsp" "$FW_ROOT/nvidia/$chip/gsp" "$FW_ROOT/$chip")
  candidates+=(
    "$EXPORT_DIR/EXT/fw/nvidia/$chip/gsp"
    "$EXPORT_DIR/fw/nvidia/$chip/gsp"
    "$EXPORT_DIR/fw/$chip/gsp"
    "$EXPORT_DIR/fw/$chip"
    "/lib/firmware/nvidia/$chip/gsp"
  )
  [ "$chip" = "ad102" ] && candidates+=("$EXPORT_DIR/fw" "/srv/nfs/staging/fw")

  local fw_src=""
  for d in "${candidates[@]}"; do
    [ -d "$d" ] || continue
    local has_blob=0
    for probe in "$d"/*.bin "$d"/*.bin.zst "$d"/*.bin.xz; do
      if [ -e "$probe" ]; then has_blob=1; break; fi
    done
    if [ "$has_blob" -eq 1 ]; then
      fw_src="$d"
      break
    fi
  done
  [ -n "$fw_src" ] || return 0

  local src_real dst_real
  src_real="$(cd "$fw_src" && pwd -P)"
  dst_real="$(cd "$dst" && pwd -P)"
  local count=0
  for fw in "$fw_src"/*.bin; do
    [ -e "$fw" ] || continue
    if [ "$src_real" != "$dst_real" ]; then
      cp -Lf "$fw" "$dst/"
    fi
    count=$((count + 1))
  done
  if command -v zstd >/dev/null 2>&1; then
    for fw in "$fw_src"/*.bin.zst; do
      [ -e "$fw" ] || continue
      local base
      base="$(basename "$fw" .zst)"
      [ -f "$dst/$base" ] && continue
      zstd -q -d -f "$fw" -o "$dst/$base"
      count=$((count + 1))
    done
  fi
  if command -v xz >/dev/null 2>&1; then
    for fw in "$fw_src"/*.bin.xz; do
      [ -e "$fw" ] || continue
      local base
      base="$(basename "$fw" .xz)"
      [ -f "$dst/$base" ] && continue
      xz -dc "$fw" > "$dst/$base"
      count=$((count + 1))
    done
  fi
  say "staged $count $chip fw blob(s) from $fw_src"
  return 0
}

do_cpdata() {
  # Kernel nv_gsp_init() mounts /EXT from NVMe nsid=2 (cpdata.img) during boot
  # before userspace or NFS starts, so GSP firmware MUST live in
  # /EXT/fw/nvidia/{ad102,gb202}/gsp on the ext2 image itself (never in git).
  mkdir -p "$OUT"
  local EXT_TREE="$OUT/ext-tree-vm${VMID}"
  rm -rf "$EXT_TREE"
  mkdir -p "$EXT_TREE/pfx" "$EXT_TREE/vk"
  local total_fw=0
  for chip in $FW_CHIPS; do
    copy_chip_fw "$chip" "$EXT_TREE/fw/nvidia/$chip/gsp"
    local n
    n=$(ls -1 "$EXT_TREE/fw/nvidia/$chip/gsp"/*.bin 2>/dev/null | wc -l | tr -d ' ')
    total_fw=$((total_fw + n))
    if [ -n "$REQUIRED_CHIP" ] && [ "$chip" = "$REQUIRED_CHIP" ] && [ "$n" -eq 0 ]; then
      die "missing required $chip GSP firmware blobs for /EXT/fw/nvidia/$chip/gsp"
    fi
  done
  [ "$total_fw" -gt 0 ] || die "no GSP firmware blobs found for any chip in '$FW_CHIPS'"
  if [ -d "$EXPORT_DIR/CP/VK/lib" ]; then
    cp -aL "$EXPORT_DIR/CP/VK"/* "$EXT_TREE/vk/"
  fi
  local hbrdp_bin=""
  if [ -n "${HBRDP_BIN:-}" ] && [ -x "$HBRDP_BIN" ]; then
    hbrdp_bin="$HBRDP_BIN"
  elif [ -x "$EXPORT_DIR/EXT/hbrdp/hbrdpd" ]; then
    hbrdp_bin="$EXPORT_DIR/EXT/hbrdp/hbrdpd"
  elif [ -x "$ROOT/src/user/hbrdp/out/hbrdpd" ]; then
    hbrdp_bin="$ROOT/src/user/hbrdp/out/hbrdpd"
  fi
  if [ -n "$hbrdp_bin" ]; then
    mkdir -p "$EXT_TREE/hbrdp"
    cp -f "$hbrdp_bin" "$EXT_TREE/hbrdp/hbrdpd"
    chmod 0755 "$EXT_TREE/hbrdp/hbrdpd"
    say "staged hbrdpd into /EXT/hbrdp/hbrdpd"
  fi
  local hbrdp_www=""
  if [ -d "$EXPORT_DIR/EXT/hbrdp/www" ]; then
    hbrdp_www="$EXPORT_DIR/EXT/hbrdp/www"
  elif [ -d "$ROOT/src/user/hbrdp/www" ]; then
    hbrdp_www="$ROOT/src/user/hbrdp/www"
  fi
  if [ -n "$hbrdp_www" ]; then
    mkdir -p "$EXT_TREE/hbrdp/www"
    cp -aL "$hbrdp_www"/. "$EXT_TREE/hbrdp/www/"
    say "staged hbrdp www assets into /EXT/hbrdp/www"
  fi
  rm -f "$CPDATA_IMG"
  truncate -s "$CPDATA_SIZE" "$CPDATA_IMG"
  PATH="/usr/sbin:/sbin:$PATH" mke2fs -q -F -t ext2 -b 4096 -I 256 -O ^dir_index -m 0 \
    -L cpdata -E root_owner=0:0 -d "$EXT_TREE" "$CPDATA_IMG" || die "mke2fs failed on $CPDATA_IMG"
  say "built ext2 /EXT image $CPDATA_IMG ($CPDATA_SIZE) with $total_fw total fw blob(s) across [$FW_CHIPS]"
}

inj_put() { python3 "$ROOT/tools/disk_inject.py" put "$DISK_OUT" "$@"; }
inj_mkdir() { python3 "$ROOT/tools/disk_inject.py" mkdir "$DISK_OUT" "$@"; }
inj_cat() { python3 "$ROOT/tools/disk_inject.py" cat "$DISK_OUT" "$1" 2>/dev/null; }

do_stage_desktop_apps() {
  mkdir -p "$OUT"
  [ -f "$DISK_OUT" ] || die "DISK_OUT not found at $DISK_OUT"
  for cfg in toolbar menu; do
    rm -f "$OUT/$cfg"
    inj_cat "/ICEWM/$cfg" > "$OUT/$cfg" || : > "$OUT/$cfg"
    if [ -n "$RW_EXPORT" ]; then
      grep -v 'HBHOST\.BIN RWLAUNCH\.BIN' "$OUT/$cfg" > "$OUT/$cfg.clean" || true
      mv "$OUT/$cfg.clean" "$OUT/$cfg"
    fi
    {
      if [ -n "$GAME_EXPORT" ] && ! grep -q 'cp2077-app' "$OUT/$cfg"; then
        echo 'prog "Cyberpunk 2077" app /RTXLAUNCH.BIN cp2077-app'
      fi
      if [ -n "$RW_EXPORT" ] && ! grep -q 'rimworld-app' "$OUT/$cfg"; then
        echo 'prog "RimWorld" app /RTXLAUNCH.BIN rimworld-app'
      fi
      cat "$OUT/$cfg"
      if ! grep -q '/RTXLAUNCH\.BIN poweroff' "$OUT/$cfg"; then
        echo 'prog "Poweroff" app /RTXLAUNCH.BIN poweroff'
      fi
    } > "$OUT/$cfg.tmp"
    mv "$OUT/$cfg.tmp" "$OUT/$cfg"
    inj_put "$OUT/$cfg" "/ICEWM/$cfg"
  done
  say "staged Cyberpunk 2077, RimWorld & Poweroff IceWM desktop entries"
}

do_stage_glibc() {
  mkdir -p "$OUT"
  [ -f "$DISK_OUT" ] || die "DISK_OUT not found at $DISK_OUT"
  local has_sys_glibc=0
  if inj_cat /lib/x86_64-linux-gnu/libc.so.6 >/dev/null 2>&1 || \
     inj_cat /usr/lib/x86_64-linux-gnu/libc.so.6 >/dev/null 2>&1; then
    has_sys_glibc=1
    say "detected system glibc on $DISK_OUT; preserving /lib64/ld-linux-x86-64.so.2 (skipping glibc 2.31 overlay)"
  fi

  local LDIR="$VKW/sysroot-glibc231/lib/x86_64-linux-gnu"
  local put_args=()
  if [ "$has_sys_glibc" -eq 0 ]; then
    if [ -d "$LDIR" ]; then
      put_args+=("$LDIR/ld-2.31.so" /lib64/ld-linux-x86-64.so.2)
      for pair in "libc-2.31.so:libc.so.6" "libm-2.31.so:libm.so.6" \
                  "libpthread-2.31.so:libpthread.so.0" "libdl-2.31.so:libdl.so.2" \
                  "librt-2.31.so:librt.so.1" "libgcc_s.so.1:libgcc_s.so.1"; do
        local src="${pair%%:*}" dst="${pair##*:}"
        [ -f "$LDIR/$src" ] && put_args+=("$LDIR/$src" "/LIB64/$dst")
      done
    fi
    for extra in libz.so.1 libudev.so.1 libasound.so.2 libpulse.so.0 libpulse-simple.so.0 \
                 libnss_files.so.2 libresolv.so.2; do
      [ -f "$EXPORT_DIR/LIB64/$extra" ] && \
        put_args+=("$EXPORT_DIR/LIB64/$extra" "/LIB64/$extra")
    done
    if [ -f "$EXPORT_DIR/LIB64/libz.so.1" ]; then
      put_args+=("$EXPORT_DIR/LIB64/libz.so.1" /lib/x86_64-linux-gnu/libz.so.1)
    fi
  fi
  if [ -d "$EXPORT_DIR/CP/VK/bin" ]; then
    for pair in "vkenum:VKENUM.ELF" "vulkaninfo:VULKANINFO.ELF" \
                "vkcubex:VKCUBEX.ELF" "gl_probe:GLPROBE.ELF"; do
      local src="${pair%%:*}" dst="${pair##*:}"
      [ -f "$EXPORT_DIR/CP/VK/bin/$src" ] && \
        put_args+=("$EXPORT_DIR/CP/VK/bin/$src" "/$dst")
    done
  fi
  if [ "${#put_args[@]}" -gt 0 ]; then
    inj_put "${put_args[@]}"
  fi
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

  # Inject /RTXLAUNCH.BIN, /NFSSERVER, /RTXMODE, /RTX{CP,GAME,RW}, /XSTART.TXT, and glibc 2.31 ld+libs
  cp -f "$DISK_IMG" "$DISK_OUT"
  printf '%s\n' "$NFS_SERVER" > "$OUT/NFSSERVER"
  printf '%s\n' "$MODE" > "$OUT/RTXMODE"
  printf '%s\n' "$EXPORT_DIR" > "$OUT/RTXCP"
  printf '%s\n' "$GAME_EXPORT" > "$OUT/RTXGAME"
  printf '%s\n' "$RW_EXPORT" > "$OUT/RTXRW"
  printf '/RTXLAUNCH.BIN %s\n' "$MODE" > "$OUT/XSTART.TXT"

  inj_put \
    "$OUT/RTXLAUNCH.BIN" /RTXLAUNCH.BIN \
    "$OUT/NFSSERVER" /NFSSERVER \
    "$OUT/RTXMODE" /RTXMODE \
    "$OUT/RTXCP" /RTXCP \
    "$OUT/XSTART.TXT" /XSTART.TXT
  [ -n "$GAME_EXPORT" ] && inj_put "$OUT/RTXGAME" /RTXGAME
  [ -n "$RW_EXPORT" ] && inj_put "$OUT/RTXRW" /RTXRW
  if [ "$AUTO_POWEROFF" = "1" ]; then
    printf '1\n' > "$OUT/RTXAUTOOFF"
    inj_put "$OUT/RTXAUTOOFF" /RTXAUTOOFF
  fi
  if [ -n "${RTX_HBRDP:-}" ]; then
    printf '%s\n' "$RTX_HBRDP" > "$OUT/RTXHBRDP"
    inj_put "$OUT/RTXHBRDP" /RTXHBRDP
  fi

  local XSCREEN="${RTX_XSCREEN:-}"
  if [ -z "$XSCREEN" ] && [ "$MODE" = "cp2077" ]; then
    XSCREEN="1280x720"
  fi
  if [ -n "$XSCREEN" ]; then
    rm -f "$OUT/XSESSION.ENV"
    inj_cat /X11/XSESSION.ENV > "$OUT/XSESSION.ENV" || : > "$OUT/XSESSION.ENV"
    grep -v -E '^(HB_SECOND_SCREEN|HB_SCREEN_SIZE)=' "$OUT/XSESSION.ENV" > "$OUT/XSESSION.ENV.tmp" || true
    mv "$OUT/XSESSION.ENV.tmp" "$OUT/XSESSION.ENV"
    printf 'HB_SECOND_SCREEN=0\nHB_SCREEN_SIZE=%s\n' "$XSCREEN" >> "$OUT/XSESSION.ENV"
    inj_put "$OUT/XSESSION.ENV" /X11/XSESSION.ENV
    say "staged /X11/XSESSION.ENV with HB_SECOND_SCREEN=0 HB_SCREEN_SIZE=$XSCREEN"
  fi

  if [ "$MODE" = "hbrdp" ] || [ "${RTX_DESKTOP_APPS:-0}" = "1" ]; then
    do_stage_desktop_apps
  fi

  do_stage_glibc
  say "staged $DISK_OUT with NFS_SERVER=$NFS_SERVER mode=$MODE"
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
  command -v qm >/dev/null 2>&1 || die "qm not found (run on Proxmox host)"
  say "starting VM $VMID via qm start"
  qm start "$VMID"
}

do_bench() {
  [ -S "$QMP_SOCK" ] || die "QMP socket not found at $QMP_SOCK"
  local extra=()
  if [ -n "$BENCH_RESULTS_DIR" ]; then
    extra+=(--results-dir "$BENCH_RESULTS_DIR")
  else
    extra+=(--ocr-results)
  fi
  python3 "$ROOT/tools/rtx6000/bench-cp2077.py" \
    --mode qmp --qmp "$QMP_SOCK" --out "$OUT/cp2077-bench-vm${VMID}" \
    --min-fps "$BENCH_MIN_FPS" "${extra[@]}"
}

do_inject_hbrdp() {
  # Update /hbrdp/{hbrdpd,www/*} inside an existing /EXT ext2 image (e.g. cpdata-reg.img)
  # without wiping /fw or /pfx. Set RESET_AUTH=1 to remove /hbrdp/auth.db for fresh Gate 3.
  [ -f "$CPDATA_IMG" ] || die "CPDATA_IMG not found at $CPDATA_IMG"
  local hbrdp_bin="${HBRDP_BIN:-$EXPORT_DIR/EXT/hbrdp/hbrdpd}"
  [ -x "$hbrdp_bin" ] || hbrdp_bin="$ROOT/src/user/hbrdp/out/hbrdpd"
  [ -x "$hbrdp_bin" ] || die "missing hbrdpd binary (set HBRDP_BIN or build src/user/hbrdp)"
  local hbrdp_www="${HBRDP_WWW:-$EXPORT_DIR/EXT/hbrdp/www}"
  [ -d "$hbrdp_www" ] || hbrdp_www="$ROOT/src/user/hbrdp/www"
  [ -d "$hbrdp_www" ] || die "missing hbrdp www directory"

  local cmds
  cmds="$(mktemp)"
  {
    echo "mkdir /hbrdp"
    echo "mkdir /hbrdp/www"
    echo "rm /hbrdp/hbrdpd"
    echo "write $hbrdp_bin /hbrdp/hbrdpd"
    echo "sif /hbrdp/hbrdpd mode 0100755"
    if [ "${RESET_AUTH:-0}" = "1" ]; then
      echo "rm /hbrdp/auth.db"
    fi
    for f in "$hbrdp_www"/*; do
      [ -f "$f" ] || continue
      local bn
      bn="$(basename "$f")"
      echo "rm /hbrdp/www/$bn"
      echo "write $f /hbrdp/www/$bn"
      echo "sif /hbrdp/www/$bn mode 0100644"
    done
  } > "$cmds"
  PATH="/usr/sbin:/sbin:$PATH" debugfs -w -f "$cmds" "$CPDATA_IMG" >/dev/null
  rm -f "$cmds"
  say "injected hbrdpd + www into $CPDATA_IMG (/hbrdp)"
}

case "$CMD" in
  stage)              do_stage ;;
  cpdata)             do_cpdata ;;
  inject-hbrdp)       do_inject_hbrdp ;;
  stage-desktop-apps) do_stage_desktop_apps ;;
  stage-glibc)        do_stage_glibc ;;
  build)              do_build_launcher ;;
  export)             do_export ;;
  boot)               do_boot_proxmox ;;
  bench)              do_bench ;;
  all)                do_stage; do_cpdata; do_build_launcher; do_export; do_boot_proxmox ;;
  *)                  die "unknown command '$CMD'" ;;
esac
