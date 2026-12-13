#!/usr/bin/env bash
# tools/steam/steam_boot.sh — boot the REAL Steam client (steamrt64, x86-64
# Linux) inside a HobbyOS x86_64 guest and report how far it gets.
#
# What it does, in order:
#   1. fetch Valve's steamrt64 bootstrapper (tools/steam/fetch_steam.sh, sha256
#      checked against the manifest's own sha2);
#   2. fetch the glibc 2.31 pin (the same debs + sha256 the M1 gate uses — the
#      Steam binaries' highest required symbol version is GLIBC_2.30, so the
#      pin is sufficient and does not need a newer runtime);
#   3. build the native launcher (src/user/steamlaunch.c) and, unless
#      --no-build, the kernel + MODE=test disk image;
#   4. make a writable ext2 data disk (the Makefile's CPDATA slot, mounted at
#      /EXT) holding the Steam install root, because the client writes ~1.5 GB
#      and the FAT16 boot image is 1 GiB;
#   5. stage the glibc pin into /LIB64 + /lib/x86_64-linux-gnu (ld.so's own
#      default search dir), put STEAM.BIN on the FAT root as the only wave
#      member, and boot;
#   6. print the launcher's rows, the client's own log tail and every
#      [LCOMPAT] ENOSYS row — the record the next fix is driven by.
#
# Usage:
#   tools/steam/steam_boot.sh                 # build + boot, 420 s deadline
#   tools/steam/steam_boot.sh --no-build      # reuse the built disk.img
#   tools/steam/steam_boot.sh --timeout 900
#   tools/steam/steam_boot.sh --client        # pre-download the whole client
#                                             # into the ext2 disk (no guest net)
#   tools/steam/steam_boot.sh --fresh-disk    # recreate /EXT from scratch
#   tools/steam/steam_boot.sh --keep          # keep the ext2 disk as-is
#
# Env: STEAM_DIR (obj/steam), GLIBC231 (pin extraction), STEAM_SIZE (8G),
#      JOBS (make -j), LOG (serial capture path).
set -u
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT" || exit 2
. tools/host/hostcaps.sh

ARCH=intel
D="${STEAM_DIR:-$ROOT/obj/steam}"
DL="$D/dl"
IMG="$D/steamdata.img"
PINS="$D/pins"
G="${GLIBC231:-$D/glibc231}"
LAUNCHER="$D/steamlaunch.bin"
NO_BUILD=0
TIMEOUT=420
FRESH=1
WANT_CLIENT=0
PROBE=""
DESKTOP_MODE=0
QEMU_EXTRA=""
run_no=0
while [ $# -gt 0 ]; do
  case "$1" in
  --no-build) NO_BUILD=1 ;;
  --timeout) shift; TIMEOUT="$1" ;;
  --client) WANT_CLIENT=1 ;;
  --probe) # optional value: `--probe ipc`, and a bare `--probe` is `net`
    if [ -n "${2:-}" ] && [ "${2#-}" = "$2" ]; then PROBE="$2"; shift; else PROBE=net; fi ;;
  --probe=*) PROBE="${1#--probe=}" ;;
  --desktop) DESKTOP_MODE=1 ;;
  --fresh-disk) FRESH=1 ;;
  --keep) FRESH=0 ;;
  --qemu-args) shift; QEMU_EXTRA="$1" ;;
  -h | --help) sed -n '2,40p' "$0"; exit 0 ;;
  *) echo "steam_boot: unknown argument $1" >&2; exit 2 ;;
  esac
  shift
done
mkdir -p "$D" "$PINS" || exit 2

say() { printf '%s\n' "$*"; }

# --- 1. bootstrapper --------------------------------------------------------
if [ ! -f "$DL/boot/steamrt64/steam" ] || [ "$WANT_CLIENT" = 1 ]; then
  if [ "$WANT_CLIENT" = 1 ]; then
    bash tools/steam/fetch_steam.sh --dir "$DL" --client || exit 2
  else
    bash tools/steam/fetch_steam.sh --dir "$DL" || exit 2
  fi
fi

# --- 2. glibc 2.31 pin (identical debs and hashes to the M1 loader gate) ----
LIBC6_SHA=1b2281aac4935dfea1f89dfc19e445fdbb45303202af60679ccb8bf035f081a0
LIBGCC_SHA=4aa7b9c9f3225df65a750ae0ff5c890fc6108c82a609b3c5abd45d211838bf3c
fetch_deb() { # url sha dest
  mkdir -p "$(dirname "$3")"
  if [ ! -f "$3" ]; then
    curl -fsS --retry 3 -o "$3" "$1" || { say "steam_boot: FETCH FAILED $1"; exit 2; }
  fi
  echo "$2  $3" | sha256sum -c --quiet - || { say "steam_boot: SHA256 MISMATCH $3"; exit 2; }
}
if [ ! -f "$G/lib/x86_64-linux-gnu/ld-2.31.so" ]; then
  fetch_deb http://archive.ubuntu.com/ubuntu/pool/main/g/glibc/libc6_2.31-0ubuntu9.18_amd64.deb \
    "$LIBC6_SHA" "$PINS/libc6.deb"
  fetch_deb http://archive.ubuntu.com/ubuntu/pool/main/g/gcc-10/libgcc-s1_10.5.0-1ubuntu1~20.04_amd64.deb \
    "$LIBGCC_SHA" "$PINS/libgcc-s1.deb"
  rm -rf "$G" && mkdir -p "$G"
  dpkg-deb -x "$PINS/libc6.deb" "$G" && dpkg-deb -x "$PINS/libgcc-s1.deb" "$G" || exit 2
fi
LDIR="$G/lib/x86_64-linux-gnu"

# libc6-dev (crt1/Scrt1 + libc_nonshared.a) is build-time only and only the
# probe needs it: the Steam binaries are already built.
LIBC6DEV_SHA=11029900f2315b93ce487792ae1bf15f0927e5e50880c091e6a440b14d4e164a
GD="${GLIBC231_DEV:-$D/glibc231-dev}"
if [ -n "$PROBE" ] && [ ! -f "$GD/usr/lib/x86_64-linux-gnu/Scrt1.o" ]; then
  fetch_deb http://archive.ubuntu.com/ubuntu/pool/main/g/glibc/libc6-dev_2.31-0ubuntu9.18_amd64.deb \
    "$LIBC6DEV_SHA" "$PINS/libc6-dev.deb"
  rm -rf "$GD" && mkdir -p "$GD"
  dpkg-deb -x "$PINS/libc6-dev.deb" "$GD" || exit 2
fi

# --- 3. launcher + image ---------------------------------------------------
if [ ! -x "$LAUNCHER" ] || [ src/user/steamlaunch.c -nt "$LAUNCHER" ]; then
  say "=== steam: building the launcher ==="
  # An ARRAY, not a string: the desktop define carries a quoted value
  # (-DSTEAM_DISPLAY=":0"), and word splitting would hand clang a bare colon.
  CF=(--target=x86_64-none-elf -ffreestanding -mno-red-zone -nostdinc -Os
      -Isrc/user_include -Isrc/user_include/graphics -Isrc/include
      -Isrc/libc/include
      # -print-resource-dir, not -dumpversion: the resource dir is the only way
      # to find the freestanding <stddef.h> under -nostdinc.
      -isystem "$(clang -print-resource-dir)/include"
      -mcmodel=large -ffunction-sections -fdata-sections -Wno-unused-parameter)
  [ "$DESKTOP_MODE" = 1 ] && CF+=('-DSTEAM_DISPLAY=":0"')  # NOTE: quotes are part of the element
  clang "${CF[@]}" -c src/user/steamlaunch.c -o "$D/steamlaunch.o" || exit 2
  ld.lld -T src/user/linker.ld -e _start -o "$D/steamlaunch.elf" \
    "$D/steamlaunch.o" "obj/$ARCH/libc.a" || {
    say "steam_boot: link failed (build the kernel/disk first so obj/$ARCH/libc.a exists)"
    exit 2
  }
  llvm-objcopy -O binary "$D/steamlaunch.elf" "$LAUNCHER" || exit 2
  say "steam_boot: launcher $LAUNCHER ($(hb_size_of "$LAUNCHER") bytes)"
fi

if [ -n "$PROBE" ]; then
  case "$PROBE" in
  net) PROBE_SRC=tools/steam/probe_net.c; PROBE_BIN="$D/probe_net" ;;
  ipc) PROBE_SRC=tools/steam/probe_ipc.c; PROBE_BIN="$D/probe_ipc" ;;
  *) say "steam_boot: unknown probe '$PROBE' (net|ipc)"; exit 2 ;;
  esac
  say "=== steam: building the $PROBE probe (glibc 2.31 pin) ==="
  DLIB="$GD/usr/lib/x86_64-linux-gnu"
  # -pthread: the ipc probe blocks in a semop while a helper thread signals it.
  gcc -O2 -fPIE -pie -pthread -nostdlib -nostartfiles -o "$PROBE_BIN" "$PROBE_SRC" \
    "$DLIB/Scrt1.o" "$DLIB/crti.o" "$DLIB/libc_nonshared.a" \
    "$LDIR/libc.so.6" "$DLIB/crtn.o" \
    -Wl,--dynamic-linker=/lib64/ld-linux-x86-64.so.2 \
    -Wl,-rpath-link,"$LDIR" -Wl,--build-id=none || { say "probe link failed"; exit 2; }
  say "steam_boot: probe $PROBE_BIN built"
fi

if [ "$NO_BUILD" = 0 ]; then
  say "=== steam: build kernel + MODE=test disk (ARCH=$ARCH) ==="
  # MEDIA_SKIP=1 is unnecessary here: MODE=test selects DESKTOP=hobby, which
  # keeps the GTK3/Parole stages (and their download) out of the build.
  if [ "$DESKTOP_MODE" = 1 ]; then
    # IceWM only: DESKTOP=icewm + MEDIA_SKIP=1 is exactly the desktop the user
    # runs, and it keeps the GTK3/Parole media apps (and their ffmpeg build) out
    # of the image entirely — see docs/steam.md §7.
    B_MODE="MODE=desktop DESKTOP=icewm MEDIA_SKIP=1"
  else
    B_MODE="MODE=test"
  fi
  make -j"${JOBS:-$(nproc 2>/dev/null || sysctl -n hw.ncpu)}" ARCH=$ARCH $B_MODE \
    X11_JOBS="${JOBS:-8}" TOOLS_SKIP=1 disk.img xcompat_dsos > "$D/build.log" 2>&1 || {
    say "steam_boot: BUILD FAILED (tail of $D/build.log):"
    tail -25 "$D/build.log"
    exit 2
  }
fi

# --- 4. the ext2 data disk (/EXT) -----------------------------------------
if [ "$FRESH" = 1 ] || [ ! -f "$IMG" ]; then
  CPDATA_FORCE=1 bash tools/cp/mkcpdata.sh "$IMG" "${STEAM_SIZE:-8G}" || exit 2
  dbg() { debugfs -w -R "$1" "$IMG" >/dev/null 2>&1; }
  # Valve's exact layout, lowercase.  The updater commits with
  # rename(package/tmp/<x> -> ./<platform>/<x>); with the platform directory
  # spelled STEAMRT64 the destination did not exist and EVERY file of that
  # directory failed with ENOENT, reverting the whole update.
  dbg "mkdir /STEAM"
  dbg "mkdir /STEAM/steamrt64"
  dbg "mkdir /HOME"
  dbg "write $DL/boot/steamrt64/steam /STEAM/steamrt64/steam"
  dbg "sif /STEAM/steamrt64/steam mode 0100755"
  say "steam_boot: staged bootstrapper on /EXT/STEAM/steamrt64 ($(stat -c%s "$DL/boot/steamrt64/steam") bytes)"
fi

if [ "$WANT_CLIENT" = 1 ] && [ -f "$DL/install/steamrt64/steamclient.so" ]; then
  # Populate /EXT/STEAM from the fetched install tree (the "already installed"
  # state).  debugfs writes are per-file, so this is the slow path; the guest
  # download path is the normal one.
  say "steam_boot: staging the pre-fetched client tree (this takes a while)"
  dbg() { debugfs -w -R "$1" "$IMG" >/dev/null 2>&1; }
  ( cd "$DL/install" && find . -type d | sed 's|^\.||' ) | while read -r d; do
    [ -n "$d" ] && dbg "mkdir $d"
  done
  ( cd "$DL/install" && find . -type f | sed 's|^\.||' ) | while read -r f; do
    dbg "write $DL/install$f $f"
  done
  e2fsck -fy "$IMG" >/dev/null 2>&1 || true
fi

# --- 5. FAT staging --------------------------------------------------------
stage() { python3 tools/disk_inject.py put disk.img "$1" "$2" || { say "steam_boot: disk_inject failed $2"; exit 2; }; }
# Two roots on purpose.  The default root is ext4 (case-SENSITIVE): a Linux
# binary's PT_INTERP is /lib64/ld-linux-x86-64.so.2 and ld.so's own default
# search dir is /lib/x86_64-linux-gnu, so those exact spellings must exist.
# /LIB64 is the uppercase FAT-era name rwlaunch passes on LD_LIBRARY_PATH; it
# costs a few MB and keeps one launcher working on both root layouts.
python3 tools/disk_inject.py mkdir disk.img /LIB64 /lib64 /lib /lib/x86_64-linux-gnu >/dev/null 2>&1 || true
# libnss_dns/libresolv are the resolver's real implementation: glibc 2.31's
# getaddrinfo dlopens libnss_dns.so.2, so without it a name lookup fails with
# EAI_SYSTEM even though /etc/resolv.conf and UDP both work (measured: the
# [NET] probe answered rc=-11, and Steam's CDN request died as "http error 0").
for f in ld-2.31.so:ld-linux-x86-64.so.2 libc-2.31.so:libc.so.6 libm-2.31.so:libm.so.6 \
  libpthread-2.31.so:libpthread.so.0 libdl-2.31.so:libdl.so.2 librt-2.31.so:librt.so.1 \
  libgcc_s.so.1:libgcc_s.so.1 libnss_dns-2.31.so:libnss_dns.so.2 \
  libnss_files-2.31.so:libnss_files.so.2 libresolv-2.31.so:libresolv.so.2; do
  src="${f%%:*}"
  dst="${f##*:}"
  stage "$LDIR/$src" "::/lib64/$dst"
  stage "$LDIR/$src" "::/lib/x86_64-linux-gnu/$dst"
  stage "$LDIR/$src" "::/LIB64/$dst"
done
# Belt and braces on the trust store: SSL_CERT_FILE points at /CERTS/CA.PEM
# (already on every image), and the Debian path is staged too so a client that
# ignores the env var still finds a bundle.
mkdir -p "$D/etc/ssl/certs" "$D/etc"
printf 'hosts: files dns\n' > "$D/etc/nsswitch.conf"
stage "$D/etc/nsswitch.conf" ::/etc/nsswitch.conf
# The compat X/GL/audio shims (src/user/xcompat).  steamclient.so carries
# DT_NEEDED edges on libX11/libXi/libXext/libXrandr/... , so the whole client
# is unmappable without them; they speak to this kernel's X server directly.
for so in obj/xcompat/*.so.*; do
  [ -f "$so" ] || continue
  b="$(basename "$so")"
  case "$b" in *trace*) continue ;; esac
  stage "$so" "::/lib/x86_64-linux-gnu/$b"
done
cp -f certs/cacert.pem "$D/etc/ssl/certs/ca-certificates.crt"
stage "$D/etc/ssl/certs/ca-certificates.crt" ::/etc/ssl/certs/ca-certificates.crt
if [ -n "$PROBE" ]; then
  stage "$PROBE_BIN" ::/PROBE.ELF
  printf 'PROBE.ELF\n' > "$D/WAVE.CFG"
else
  stage "$LAUNCHER" ::/STEAM.BIN
  printf 'STEAM.BIN\n' > "$D/WAVE.CFG"
fi
if [ "$DESKTOP_MODE" = 1 ]; then
  # The X session autostarts /XSTART.TXT.  HBHOST.BIN is the window host: it
  # opens an X11 window under IceWM and plays the desktop's window protocol on
  # the child's fd 0/1 — which is exactly what the compat libX11 speaks
  # (ESC ] X requests out, ESC ] G events in).  Running STEAM.BIN directly would
  # put that protocol on the session's console and nothing would answer.
  printf 'HBHOST.BIN STEAM.BIN\n' > "$D/XSTART.TXT"
  stage "$D/XSTART.TXT" ::/XSTART.TXT
fi
stage "$D/WAVE.CFG" ::/WAVE.CFG

# --- 6. boot ---------------------------------------------------------------
export LD_LIBRARY_PATH=
run_no=$(ls -1 "$D"/serial-*.log 2>/dev/null | wc -l)
OUT="${LOG:-$D/serial-$((run_no + 1)).log}"
# -pflash uses ONE file for code and vars, so QEMU must be able to write it;
# the distro's OVMF_CODE_4M.fd is 0444 root.  Copy it per run (same reason the
# M1 gate keeps a private pair: a shared copy also accumulates boot entries).
OVMF="${HB_OVMF:-/usr/share/OVMF/OVMF_CODE_4M.fd}"
OVMF_P="$D/OVMF_CODE_4M.fd"
OVMF_VARS="${HB_OVMF_VARS:-$(dirname "$OVMF")/OVMF_VARS_4M.fd}"
OVMF_VARS_P="$D/OVMF_VARS_4M.fd"
# Firmware as a CODE + VARS pair, refreshed every run.
#
# Why not a single `-pflash` file (what the Makefile passes): OVMF_CODE_4M.fd is
# 3.6 MB of code with NO valid variable store behind it, and with a blank store
# BdsDxe on this firmware enumerates the NVMe, reports
#   BdsDxe: failed to load Boot0002 "UEFI QEMU NVMe Ctrl 1234 1" ... Not Found
# and falls through to PXE/HTTP boot, which burns the whole deadline.  Booting a
# once-populated single file worked only because OVMF had written a store into
# it — and that same file then accumulated stale entries (an HTTPv4 option made
# a later boot try network boot first).  The supported shape is two pflash
# units: code (unit 0, passed by the Makefile) + vars (unit 1, added here).
cp -f "$OVMF" "$OVMF_P" || { say "steam_boot: cannot stage OVMF from $OVMF"; exit 2; }
[ -f "$OVMF_VARS" ] || { say "steam_boot: no OVMF vars file at $OVMF_VARS"; exit 2; }
cp -f "$OVMF_VARS" "$OVMF_VARS_P" || { say "steam_boot: cannot stage OVMF vars"; exit 2; }
PFLASH_VARS="-drive if=pflash,format=raw,unit=1,file=$OVMF_VARS_P"
# One QEMU slot per image: a previous run still holding disk.img makes this run
# die with "Failed to get \"write\" lock" before the guest even starts (a
# measured, confusing failure: the serial log holds only the QEMU error).
hb_release_image disk.img
hb_release_image "$IMG"
say "=== steam: boot (deadline ${TIMEOUT}s, log $OUT) ==="
: > "$OUT"
# Boot WITHOUT make driving the build.  `make -o disk.img ... run` still
# relinks hobbyos.elf when a source is newer, and with disk.img marked old it
# never repacks it — the guest then boots the PREVIOUS kernel out of the image
# while the tree holds the new one (the exact trap this lane exists to avoid).
# So the command is derived (`make -n`) and executed literally: whatever the
# build step produced is what boots.
Q_MODE=test
[ "$DESKTOP_MODE" = 1 ] && Q_MODE=desktop
QMP_SOCK=""
[ "$DESKTOP_MODE" = 1 ] && QMP_SOCK="$D/qmp-$run_no.sock" && rm -f "$QMP_SOCK"
QMP_ARG=""
[ -n "$QMP_SOCK" ] && QMP_ARG="-qmp unix:$QMP_SOCK,server,nowait"
QCMD="$(CPDATA="$IMG" make -n -o disk.img -o hobbyos.elf ARCH=$ARCH MODE=$Q_MODE \
        EDK2_X86_64="$OVMF_P" run \
        QEMU_ARGS="-display none $HB_QEMU_ACCEL $PFLASH_VARS $QMP_ARG $QEMU_EXTRA" 2>/dev/null |
        grep -m1 'qemu-system')"
[ -n "$QCMD" ] || { say "steam_boot: could not derive the QEMU command"; exit 2; }
say "steam_boot: qemu ($(printf '%s' "$QCMD" | wc -c) byte command line)"
( eval "$QCMD" >>"$OUT" 2>&1 ) &
QPID=$!
# Desktop mode has no halt: the point is to SEE the session and Steam's window,
# so a screendump is taken once the desktop is up and again before the run ends.
SHOT_DONE=0
[ "$DESKTOP_MODE" = 1 ] && say "steam_boot: QMP $QMP_SOCK (screendumps via tools/steam/qmp_shot.py)"
# End conditions: the kernel halted, QEMU died, or the launcher printed its
# final row.  The last one matters — the wave can finish while the guest keeps
# idling (a stray thread of the client), and waiting out a 900 s deadline on a
# run that already has its verdict wastes a quarter hour.
for _ in $(seq 1 "$TIMEOUT"); do
  if [ "$DESKTOP_MODE" = 1 ] && [ "$SHOT_DONE" = 0 ] && grep -aq "Mode: DESKTOP" "$OUT"; then
    sleep 20
    python3 tools/steam/qmp_shot.py "$QMP_SOCK" "$D/desktop.ppm" || true
    SHOT_DONE=1
  fi
  # A firmware that falls through to network boot did not find the ESP: the
  # boot will never start, so say it now instead of burning the deadline.
  if grep -aq "PXE-E16" "$OUT"; then
    say "steam_boot: FIRMWARE DID NOT FIND THE ESP (PXE fallback) — not booting"
    break
  fi
  grep -aq "System halt" "$OUT" && break
  grep -aq '^\[STEAM\] steamlaunch: done' "$OUT" && { sleep 2; break; }
  grep -aq '^\[IPC\] done' "$OUT" && { sleep 1; break; }
  grep -aq '^\[NET\] done' "$OUT" && { sleep 1; break; }
  kill -0 "$QPID" 2>/dev/null || break
  sleep 1
done
if [ "$DESKTOP_MODE" = 1 ]; then
  python3 tools/steam/qmp_shot.py "$QMP_SOCK" "$D/desktop-final.ppm" || true
fi
sleep 1
kill "$QPID" 2>/dev/null
pkill -f "qemu-system-x86_64.*$IMG" 2>/dev/null
hb_release_image "$IMG"

if [ "$DESKTOP_MODE" = 1 ]; then
  say "--- session ---"
  grep -aE "Mode: DESKTOP|\[XSESS\]|\[ICEWM\]|XSTART" "$OUT" | head -12 || true
fi
say "--- loader ---"
grep -aE "elf loader:|PT_INTERP mapped|v2 loader:" "$OUT" | head -20 || true
say "--- probe rows ---"
grep -a '^\[NET\]\|^\[IPC\]' "$OUT" | head -60 || true
say "--- launcher rows ---"
grep -a '^\[STEAM\]' "$OUT" | head -40 || true
say "--- client log (last 60 rows) ---"
grep -a '^\[STEAMLOG\]\|^\[STEAMCON\]\|^\[STEAMUI\]' "$OUT" | tail -60 || true
say "--- unhandled Linux syscalls ---"
grep -a '\[LCOMPAT\]' "$OUT" | head -30 || true
say "--- faults / exits ---"
grep -aE "memory fault|FATAL|panic|\[EXITPC\]|System halt" "$OUT" | tail -8 || true

if grep -aq '^\[NET\] done' "$OUT"; then
  say "steam_boot: the network probe completed — see the [NET] rows"
  exit 0
fi
if grep -aq '^\[IPC\] done' "$OUT"; then
  grep -aq '^\[IPC\] done failures=0' "$OUT" &&
    say "steam_boot: PASS — SysV semaphore semantics hold" &&
    exit 0
  say "steam_boot: FAIL — [IPC] rows above name the divergence"
  exit 1
fi
if grep -aq '^\[STEAM\] steamlaunch: done' "$OUT"; then
  say "steam_boot: the launcher completed (child ran and was reaped) — see the rows above"
  exit 0
fi
say "steam_boot: the launcher did NOT complete; the serial log is the evidence"
exit 1
