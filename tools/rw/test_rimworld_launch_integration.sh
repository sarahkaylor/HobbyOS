#!/usr/bin/env bash
# tools/rw/test_rimworld_launch_integration.sh — End-to-end integration test
# suite for RimWorld desktop menu/toolbar wiring, rtxlaunch.c multi-rootfs
# execution, vfs_bind slot/dedup behavior, run-vm211.sh staging, and rwmain.c
# xcompat preload guard.
#
# Uses ONLY synthetic fixtures under /tmp (never proprietary RimWorld assets)
# and verifies tools/rw/check-no-game-files.sh passes.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"
export PATH="/opt/homebrew/opt/e2fsprogs/sbin:/opt/homebrew/sbin:/opt/homebrew/bin:/usr/sbin:/sbin:$PATH"

TMP="$(mktemp -d /tmp/hb-rw-integ-XXXXXX)"
trap 'rm -rf "$TMP"' EXIT
export TMPDIR="$TMP"

FAILS=0
CHECKS=0
check() {
  local cond="$1" msg="$2"
  CHECKS=$((CHECKS + 1))
  if ! eval "$cond"; then
    echo "FAIL: $msg" >&2
    FAILS=$((FAILS + 1))
  else
    echo "PASS: $msg"
  fi
}

echo "=== 1. Proprietary asset guard ==="
check 'bash "$ROOT/tools/rw/check-no-game-files.sh" >/dev/null' \
  "tools/rw/check-no-game-files.sh exits 0"

echo "=== 2. Compile & run real rtxlaunch.c + vfs_bind.c integration test ==="
"$ROOT/tools/host/host-cc.sh" \
  -I"$ROOT/tools/rw/rtx_host_shim" \
  -Wall -Wextra -Wno-unused-function -g -O1 \
  -Dmain=rtxlaunch_main \
  -c "$ROOT/tools/rtx6000/rtxlaunch.c" -o "$TMP/rtxlaunch_host.o"

"$ROOT/tools/host/host-cc.sh" \
  -I"$ROOT/src/include" \
  -Wall -Wextra -g -O1 \
  -c "$ROOT/src/kernel/vfs_bind.c" -o "$TMP/vfs_bind_host.o"

"$ROOT/tools/host/host-cc.sh" \
  -Wall -Wextra -g -O1 \
  "$ROOT/tools/rw/test_rtxlaunch_rimworld.c" \
  "$TMP/rtxlaunch_host.o" "$TMP/vfs_bind_host.o" \
  -o "$TMP/test_rtxlaunch_rimworld"

if "$TMP/test_rtxlaunch_rimworld"; then
  CHECKS=$((CHECKS + 1))
  echo "PASS: test_rtxlaunch_rimworld (8 end-to-end scenarios)"
else
  CHECKS=$((CHECKS + 1))
  FAILS=$((FAILS + 1))
  echo "FAIL: test_rtxlaunch_rimworld" >&2
fi

echo "=== 2b. Compile & run real linux_compat_netlink.c NETLINK_KOBJECT_UEVENT test ==="
"$ROOT/tools/host/host-cc.sh" \
  -I"$ROOT/tools/rw/nl_host_shim" \
  -Wall -Wextra -g -O1 \
  -c "$ROOT/src/kernel/linux_compat_netlink.c" -o "$TMP/nl_host.o"

"$ROOT/tools/host/host-cc.sh" \
  -Wall -Wextra -g -O1 \
  "$ROOT/tools/rw/test_netlink_uevent.c" "$TMP/nl_host.o" \
  -o "$TMP/test_netlink_uevent"

if "$TMP/test_netlink_uevent"; then
  CHECKS=$((CHECKS + 1))
  echo "PASS: test_netlink_uevent (NETLINK_KOBJECT_UEVENT for Debian 13 libudev/SDL2)"
else
  CHECKS=$((CHECKS + 1))
  FAILS=$((FAILS + 1))
  echo "FAIL: test_netlink_uevent" >&2
fi

echo "=== 3. gen-icewm-menu.sh RimWorld desktop menu & toolbar wiring ==="
# Case 3a: RTX disk with RTXLAUNCH.BIN + /RTXRW (no RWLAUNCH.BIN)
D_RTX="$TMP/disk-rtx"
O_RTX="$TMP/out-rtx"
mkdir -p "$D_RTX/ICEWM" "$O_RTX"
touch "$D_RTX/RTXLAUNCH.BIN" "$D_RTX/CONSOLE.BIN" "$D_RTX/FILES.BIN"
printf '/srv/nfs/rimworld\n' > "$D_RTX/RTXRW"
printf '/srv/nfs/cp-game\n' > "$D_RTX/RTXGAME"
sh "$ROOT/src/user/x11sess/gen-icewm-menu.sh" "$D_RTX" "$ROOT/src/user/desktop.c" "$O_RTX" >/dev/null

check "grep -qE '^ *prog \"RimWorld\" app /RTXLAUNCH\.BIN rimworld-app$' '$O_RTX/menu'" \
  "gen-icewm-menu.sh emits /RTXLAUNCH.BIN rimworld-app in menu on RTX disk"
check "grep -qE '^ *prog \"RimWorld\" app /RTXLAUNCH\.BIN rimworld-app$' '$O_RTX/toolbar'" \
  "gen-icewm-menu.sh emits /RTXLAUNCH.BIN rimworld-app in toolbar on RTX disk"
check "! grep -q 'HBHOST\.BIN RTXLAUNCH\.BIN' '$O_RTX/menu'" \
  "gen-icewm-menu.sh does not leak raw HBHOST.BIN RTXLAUNCH.BIN in All programs"

# Case 3b: Hybrid RTX disk that ALSO has legacy RWLAUNCH.BIN -> RTXLAUNCH.BIN must win
D_HYB="$TMP/disk-hybrid"
O_HYB="$TMP/out-hybrid"
mkdir -p "$D_HYB/ICEWM" "$O_HYB"
touch "$D_HYB/RTXLAUNCH.BIN" "$D_HYB/RWLAUNCH.BIN" "$D_HYB/CONSOLE.BIN"
printf '/srv/nfs/rimworld\n' > "$D_HYB/RTXRW"
sh "$ROOT/src/user/x11sess/gen-icewm-menu.sh" "$D_HYB" "$ROOT/src/user/desktop.c" "$O_HYB" >/dev/null

check "grep -qE '^ *prog \"RimWorld\" app /RTXLAUNCH\.BIN rimworld-app$' '$O_HYB/menu'" \
  "gen-icewm-menu.sh prefers /RTXLAUNCH.BIN rimworld-app over RWLAUNCH.BIN on hybrid RTX disk (menu)"
check "grep -qE '^ *prog \"RimWorld\" app /RTXLAUNCH\.BIN rimworld-app$' '$O_HYB/toolbar'" \
  "gen-icewm-menu.sh prefers /RTXLAUNCH.BIN rimworld-app over RWLAUNCH.BIN on hybrid RTX disk (toolbar)"
check "! grep -q 'HBHOST\.BIN RWLAUNCH\.BIN' '$O_HYB/menu' && ! grep -q 'HBHOST\.BIN RWLAUNCH\.BIN' '$O_HYB/toolbar'" \
  "gen-icewm-menu.sh drops legacy HBHOST.BIN RWLAUNCH.BIN when RTXLAUNCH.BIN handles RimWorld"

# Case 3c: Pure legacy non-RTX disk (RWLAUNCH.BIN, no RTXLAUNCH.BIN) -> preserves HBHOST.BIN RWLAUNCH.BIN
D_LEG="$TMP/disk-legacy"
O_LEG="$TMP/out-legacy"
mkdir -p "$D_LEG/ICEWM" "$O_LEG"
touch "$D_LEG/RWLAUNCH.BIN" "$D_LEG/CONSOLE.BIN"
sh "$ROOT/src/user/x11sess/gen-icewm-menu.sh" "$D_LEG" "$ROOT/src/user/desktop.c" "$O_LEG" >/dev/null

check "grep -qE '^ *prog \"RimWorld\" app HBHOST\.BIN RWLAUNCH\.BIN$' '$O_LEG/menu'" \
  "gen-icewm-menu.sh preserves legacy HBHOST.BIN RWLAUNCH.BIN on non-RTX disk (menu)"
check "grep -qE '^ *prog \"RimWorld\" app HBHOST\.BIN RWLAUNCH\.BIN$' '$O_LEG/toolbar'" \
  "gen-icewm-menu.sh preserves legacy HBHOST.BIN RWLAUNCH.BIN on non-RTX disk (toolbar)"

echo "=== 4. run-vm211.sh IceWM desktop-apps & Debian 13 glibc guard ==="
# Create a synthetic FAT16 disk image (works with disk_inject.py everywhere)
FAT_DISK="$TMP/fat-test.img"
mkdir -p "$TMP/fake-vk/sysroot-glibc231/lib/x86_64-linux-gnu" "$TMP/fake-exp/LIB64"
printf 'LD231' > "$TMP/fake-vk/sysroot-glibc231/lib/x86_64-linux-gnu/ld-2.31.so"
printf 'LIBC231' > "$TMP/fake-vk/sysroot-glibc231/lib/x86_64-linux-gnu/libc-2.31.so"
printf 'LIBZ231' > "$TMP/fake-exp/LIB64/libz.so.1"

if command -v mkfs.fat >/dev/null 2>&1 && command -v mcopy >/dev/null 2>&1; then
  truncate -s 32M "$FAT_DISK"
  mkfs.fat -F 16 "$FAT_DISK" >/dev/null 2>&1
  printf '# test menu\nmenu "Apps" folder {\n    prog "RimWorld" app HBHOST.BIN RWLAUNCH.BIN\n}\n' > "$TMP/init-menu"
  printf '# test toolbar\nprog "RimWorld" app HBHOST.BIN RWLAUNCH.BIN\n' > "$TMP/init-toolbar"
  python3 "$ROOT/tools/disk_inject.py" put "$FAT_DISK" \
    "$TMP/init-menu" /ICEWM/menu \
    "$TMP/init-toolbar" /ICEWM/toolbar

  # Exercise run-vm211.sh desktop-apps staging directly via its stage-desktop-apps command
  if NFS_SERVER=192.168.0.25 RTX_MODE=hbrdp RTX_DESKTOP_APPS=1 \
     RTX_GAME_EXPORT=/srv/nfs/cp-game RTX_RW_EXPORT=/srv/nfs/rimworld \
     RTX_OUT="$TMP/rtxout" DISK_OUT="$FAT_DISK" \
     CP_VK_WORK="$TMP/fake-vk" RTX_EXPORT="$TMP/fake-exp" \
     bash "$ROOT/tools/rtx6000/run-vm211.sh" stage-desktop-apps >/dev/null 2>&1; then
    MENU_OUT="$(python3 "$ROOT/tools/disk_inject.py" cat "$FAT_DISK" /ICEWM/menu)"
    TBAR_OUT="$(python3 "$ROOT/tools/disk_inject.py" cat "$FAT_DISK" /ICEWM/toolbar)"
    check "grep -q 'prog \"RimWorld\" app /RTXLAUNCH\.BIN rimworld-app' <<<\"\$MENU_OUT\"" \
      "run-vm211.sh injects RimWorld rimworld-app into /ICEWM/menu"
    check "grep -q 'prog \"RimWorld\" app /RTXLAUNCH\.BIN rimworld-app' <<<\"\$TBAR_OUT\"" \
      "run-vm211.sh injects RimWorld rimworld-app into /ICEWM/toolbar"
    check "! grep -q 'HBHOST\.BIN RWLAUNCH\.BIN' <<<\"\$MENU_OUT\" && ! grep -q 'HBHOST\.BIN RWLAUNCH\.BIN' <<<\"\$TBAR_OUT\"" \
      "run-vm211.sh replaces stale HBHOST.BIN RWLAUNCH.BIN entries"
    check "grep -q 'prog \"Cyberpunk 2077\" app /RTXLAUNCH\.BIN cp2077-app' <<<\"\$MENU_OUT\"" \
      "run-vm211.sh preserves Cyberpunk 2077 menu entry"
  else
    CHECKS=$((CHECKS + 1))
    FAILS=$((FAILS + 1))
    echo "FAIL: run-vm211.sh stage-desktop-apps failed (missing subcommand or error)" >&2
  fi

  # Debian 13 glibc preservation test on a disk containing /lib/x86_64-linux-gnu/libc.so.6
  DEB_DISK="$TMP/deb13-test.img"
  truncate -s 32M "$DEB_DISK"
  mkfs.fat -F 16 "$DEB_DISK" >/dev/null 2>&1
  printf 'DEBIAN13_GLIBC_241' > "$TMP/deb-libc"
  printf 'DEBIAN13_LD_241' > "$TMP/deb-ld"
  python3 "$ROOT/tools/disk_inject.py" put "$DEB_DISK" \
    "$TMP/deb-libc" /lib/x86_64-linux-gnu/libc.so.6 \
    "$TMP/deb-ld" /lib64/ld-linux-x86-64.so.2

  if NFS_SERVER=192.168.0.25 RTX_MODE=hbrdp RTX_OUT="$TMP/rtxout2" \
     DISK_OUT="$DEB_DISK" CP_VK_WORK="$TMP/fake-vk" RTX_EXPORT="$TMP/fake-exp" \
     bash "$ROOT/tools/rtx6000/run-vm211.sh" stage-glibc >/dev/null 2>&1; then
    GOT_LD="$(python3 "$ROOT/tools/disk_inject.py" cat "$DEB_DISK" /lib64/ld-linux-x86-64.so.2)"
    check "[ \"\$GOT_LD\" = 'DEBIAN13_LD_241' ]" \
      "run-vm211.sh does NOT overwrite Debian 13 ld-linux-x86-64.so.2 with glibc 2.31"
  else
    CHECKS=$((CHECKS + 1))
    FAILS=$((FAILS + 1))
    echo "FAIL: run-vm211.sh stage-glibc failed (missing subcommand or error)" >&2
  fi

  # Non-Debian disk: stage-glibc MUST still install glibc 2.31 ld-linux + /LIB64/libc.so.6
  if NFS_SERVER=192.168.0.25 RTX_MODE=hbrdp RTX_OUT="$TMP/rtxout3" \
     DISK_OUT="$FAT_DISK" CP_VK_WORK="$TMP/fake-vk" RTX_EXPORT="$TMP/fake-exp" \
     bash "$ROOT/tools/rtx6000/run-vm211.sh" stage-glibc >/dev/null 2>&1; then
    GOT_LD2="$(python3 "$ROOT/tools/disk_inject.py" cat "$FAT_DISK" /lib64/ld-linux-x86-64.so.2)"
    GOT_LIBC2="$(python3 "$ROOT/tools/disk_inject.py" cat "$FAT_DISK" /LIB64/libc.so.6)"
    check "[ \"\$GOT_LD2\" = 'LD231' ] && [ \"\$GOT_LIBC2\" = 'LIBC231' ]" \
      "run-vm211.sh still stages glibc 2.31 ld-linux and /LIB64/libc.so.6 on non-Debian disks"
  else
    CHECKS=$((CHECKS + 1))
    FAILS=$((FAILS + 1))
    echo "FAIL: run-vm211.sh stage-glibc failed on non-Debian disk" >&2
  fi
fi

echo "=== 5. rwmain.c uses rwmain_preload.h guard ==="
check "grep -q '#include \"rwmain_preload.h\"' '$ROOT/src/user/rwmain.c' && grep -q 'rwmain_should_skip_xcompat_preload' '$ROOT/src/user/rwmain.c'" \
  "src/user/rwmain.c invokes tested rwmain_should_skip_xcompat_preload() guard"

echo "=== Summary: $CHECKS checks, $FAILS failures ==="
[ "$FAILS" -eq 0 ]
