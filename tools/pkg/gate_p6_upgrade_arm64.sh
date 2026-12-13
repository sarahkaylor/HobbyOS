#!/usr/bin/env bash
# tools/pkg/gate_p6_upgrade_arm64.sh — P6: the upgrade path, on HobbyOS aarch64.
#
# One boot, one program.  The archive is published with **two versions of the
# same package** (1.0.0-1 and 1.0.0-2; v2 additionally ships
# /usr/share/doc/hobbyos-games/CHANGELOG), which is what a real repository looks
# like after a release.  In the guest:
#
#   apt-get update                       -> both versions in the index
#   apt-cache policy                     -> Candidate is 1.0.0-2
#   apt-get install hobbyos-games=1.0.0-1 -> explicit old version; no CHANGELOG
#   apt-get install hobbyos-games        -> upgrade; 1.0.0-2; CHANGELOG present
#   dpkg --verify                        -> clean after the upgrade
#   payload continuity                   -> /GAMES/PONG.BIN survived
#   apt-get install hobbyos-games=9.9.9   -> must fail (the archive cannot lie)
#
# Usage:
#   tools/pkg/gate_p6_upgrade_arm64.sh [--no-build] [--timeout SEC]
#                                      [--rootfs PATH.zst] [--work-dir DIR]
#                                      [--no-deploy] [--accel hvf|tcg]
# Exit: 0 PASS, 1 FAIL, 2 setup error.
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT" || exit 2
# shellcheck source=lib/boot_arm64.sh
. "$ROOT/tools/pkg/lib/boot_arm64.sh"

ARCHIVE="${ARCHIVE:-http://192.168.0.30/hobbyos}"
KEYRING="${KEYRING:-$ROOT/tools/pkg/keys/hobbyos-archive.gpg}"
GUARD="${GUARD:-$ROOT/tools/pkg/ubuntu/guard_check.py}"
SETUP="${SETUP:-$ROOT/tools/pkg/guest-setup.sh}"
TIMEOUT_S=${P6_TIMEOUT:-240}
ROOTFS_ZST="${ARM64_ROOTFS_ZST:-/tmp/hobbyos-chrome-rootfs/debian13-arm64-rootfs.ext2.zst}"
PKG=hobbyos-games
OLD_VER=1.0.0-1
NEW_VER=1.0.0-2
WORK=""
DO_BUILD=1
DO_DEPLOY=1
ACCEL=""
SDIR="$ROOT/tools/pkg/keys/gnupg"     # signing home (private key, gitignored)

usage() { sed -n '2,26p' "$0" | sed 's/^# \{0,1\}//'; exit "${1:-0}"; }
say() { printf '%s\n' "$*"; }
die() { printf '\nFATAL: %s\n' "$*" >&2; exit 2; }

while [ $# -gt 0 ]; do
  case "$1" in
    --no-build)  DO_BUILD=0; shift ;;
    --no-deploy) DO_DEPLOY=0; shift ;;
    --timeout)   TIMEOUT_S=$2; shift 2 ;;
    --rootfs)    ROOTFS_ZST=$2; shift 2 ;;
    --work-dir)  WORK=$2; shift 2 ;;
    --accel)     ACCEL=$2; shift 2 ;;
    -h|--help)   usage 0 ;;
    *) echo "unknown arg: $1" >&2; usage 2 ;;
  esac
done

RUNID="$(date -u +%Y%m%dT%H%M%SZ)"
[ -n "$WORK" ] || WORK="$ROOT/evidence/pkg-arm64/p6-$RUNID"
mkdir -p "$WORK" || die "cannot create $WORK"
LOG="$WORK/serial.log"
GATELOG="$WORK/gate.log"
: > "$GATELOG"
log() { printf '%s\n' "$*" | tee -a "$GATELOG"; }

ACCEL=${ACCEL:-hvf}
[ "$ACCEL" = "hvf" ] && [ "$(uname -s)-$(uname -m)" != "Darwin-arm64" ] && ACCEL=tcg
OBJCOPY="$(command -v llvm-objcopy || echo /opt/homebrew/opt/llvm/bin/llvm-objcopy)"
ZSTD="$(command -v zstd || echo /opt/homebrew/bin/zstd)"
[ -x "$OBJCOPY" ] || die "llvm-objcopy not found"
[ -x "$ZSTD" ] || die "zstd not found"
[ -f "$ROOTFS_ZST" ] || die "rootfs not found: $ROOTFS_ZST"

log "=== 1. build ==="
if [ "$DO_BUILD" = 1 ]; then
  make -j8 ARCH=arm MODE=test TOOLS_SKIP=1 BROWSER_SKIP=1 X11_JOBS=1 hobbyos.elf \
    > "$WORK/build.log" 2>&1 || { tail -20 "$WORK/build.log" | tee -a "$GATELOG"; die "build failed"; }
fi
file "$ROOT/hobbyos.elf" | grep -q "ARM aarch64" || die "hobbyos.elf is not aarch64"
log "  kernel ok"

log "=== 2. two-version pool ==="
# v2 manifest: same package, version bumped, plus a CHANGELOG file that v1 does
# not have — so "the upgrade happened" is observable in the installed tree, not
# only in the version string.
MANS="$WORK/manifests"
rm -rf "$MANS"; cp -R "$ROOT/tools/pkg/pkgs" "$MANS"
python3 - "$MANS/$PKG.toml" "$NEW_VER" <<'PY' || die "could not derive the v2 manifest"
import re, sys
path, newver = sys.argv[1], sys.argv[2]
import os
s = open(path).read()
s2, n = re.subn(r'^version = "[^"]+"', f'version = "{newver}"', s, count=1, flags=re.M)
if n != 1:
    sys.exit("no version line found")
entry = ('  { dest = "/usr/share/doc/hobbyos-games/CHANGELOG", mode = "0644", text = """'
         'hobbyos-games ' + newver + '\\n'
         '\\n'
         ' * Added by tools/pkg/gate_p6_upgrade_arm64.sh to make an upgrade\\n'
         '   observable in the installed tree: this file does not exist in\\n'
         '   1.0.0-1.\\n""" },\n')
if os.environ.get("P6_BREAK_NO_CHANGELOG") == "1":
    # Falsifiability knob: publish v2 without its new file, so the upgrade still
    # succeeds and the observability check MUST go red.  A gate nobody has seen
    # fail is not evidence.
    print("BREAK: v2 published without the CHANGELOG entry")
else:
    s2 = s2.replace('files = [\n', 'files = [\n' + entry, 1)
open(path, "w").write(s2)
print(f"derived {path}: version={newver}")
PY

DEBS="$WORK/debs"
rm -rf "$DEBS"; mkdir -p "$DEBS"
python3 tools/pkg/build.py --arch arm64 --build-dir obj/arm --out-dir "$DEBS" --allow-missing \
  > "$WORK/build-v1.log" 2>&1 || { tail -15 "$WORK/build-v1.log" | tee -a "$GATELOG"; die "v1 build failed"; }
python3 tools/pkg/build.py --manifests "$MANS" --pkg "$PKG" --arch arm64 \
  --build-dir obj/arm --out-dir "$DEBS" > "$WORK/build-v2.log" 2>&1 \
  || { tail -15 "$WORK/build-v2.log" | tee -a "$GATELOG"; die "v2 build failed"; }
ls -1 "$DEBS" | grep -q "${PKG}_${OLD_VER}_arm64.deb" || die "v1 deb missing"
ls -1 "$DEBS" | grep -q "${PKG}_${NEW_VER}_arm64.deb" || die "v2 deb missing"
log "  pool: $(ls -1 "$DEBS" | grep -c . ) debs, ${PKG} at ${OLD_VER} + ${NEW_VER}"

REPO="$WORK/repo/hobbyos"
rm -rf "$WORK/repo"; mkdir -p "$REPO"
python3 tools/pkg/repo.py --deb-dir "$DEBS" --repo-dir "$REPO" \
  --architectures "arm64 all" --gpg-home "$SDIR" > "$WORK/repo.log" 2>&1 \
  || { tail -10 "$WORK/repo.log" | tee -a "$GATELOG"; die "repo.py failed"; }
python3 tools/pkg/verify.py --repo "$REPO" --keyring "$KEYRING" > "$WORK/verify.log" 2>&1 \
  || { tail -10 "$WORK/verify.log" | tee -a "$GATELOG"; die "verify.py rejected the two-version archive"; }
log "  archive: $(grep -c . "$WORK/verify.log") verify lines, $(tail -1 "$WORK/verify.log")"
log "  stanzas for $PKG: $(grep -c "^Package: $PKG$" "$REPO/dists/stable/main/binary-arm64/Packages")"

if [ "$DO_DEPLOY" = 1 ]; then
  log "=== 3. deploy to $ARCHIVE ==="
  SRC="$WORK/repo" bash tools/pkg/deploy_repo.sh > "$WORK/deploy.log" 2>&1 \
    || { tail -20 "$WORK/deploy.log" | tee -a "$GATELOG"; die "deploy failed"; }
  grep -E "OK  served|OK  root" "$WORK/deploy.log" | tee -a "$GATELOG"
fi

log "=== 4. assemble disk ==="
RAW="$WORK/rootfs.ext2"
[ -f "$RAW" ] || "$ZSTD" -d -q -f "$ROOTFS_ZST" -o "$RAW" || die "zstd failed"
ESP="$WORK/esp"; rm -rf "$ESP"; mkdir -p "$ESP/EFI/BOOT" "$ESP/boot"
"$OBJCOPY" -O binary "$ROOT/hobbyos.elf" "$ESP/boot/hobbyos.bin" || die "objcopy failed"
cp "$ROOT/bootloader/BOOTAA64.EFI" "$ESP/EFI/BOOT/BOOTAA64.EFI" || die "missing BOOTAA64.EFI"
cp "$ROOT/bootloader/limine-arm.conf" "$ESP/boot/limine.conf" || die "missing limine-arm.conf"
cp "$KEYRING" "$ESP/HBK.gpg"; cp "$GUARD" "$ESP/GUARD.py"
cp "$ROOT/tools/pkg/ubuntu/blocklist.txt" "$ESP/BLOCK.TXT"; cp "$SETUP" "$ESP/GSETUP.SH"

{
  cat <<'PAYLOAD'
#!/usr/bin/bash
# Generated by tools/pkg/gate_p6_upgrade_arm64.sh — the upgrade path, one boot.
ARCHIVE=@ARCHIVE@
PKG=@PKG@
OLD=@OLD@
NEW=@NEW@
set -u
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export HOME=/root TMPDIR=/tmp LC_ALL=C.UTF-8 DEBIAN_FRONTEND=noninteractive
P="[P6]"
PAYLOAD
  printf '%s\n' "$guest_req_body"
  cat <<'PAYLOAD'
say() { echo "$P $*"; }
ver()  { dpkg-query -W -f='${Version}' "$PKG" 2>/dev/null; }
st()   { dpkg-query -W -f='${Status}' "$PKG" 2>/dev/null; }

say "=== P6 START (upgrade path) ==="
say "kernel: $(uname -a)"
mkdir -p /etc/apt/sources.list.d.off
mv /etc/apt/sources.list.d/*.sources /etc/apt/sources.list.d.off/ 2>/dev/null
bash /boot/GSETUP.SH --url "$ARCHIVE" --keyring /boot/HBK.gpg \
     --guard /boot/GUARD.py --blocklist /boot/BLOCK.TXT --arch arm64 > /tmp/setup.log 2>&1
SETUP_RC=$?
say "setup-rc: $SETUP_RC"
req "guest-setup" "$SETUP_RC" "^0$"

say "candidate: $(apt-cache policy "$PKG" 2>/dev/null | sed -n 's/^  Candidate: //p')"
req "index-has-new-version" "$(apt-cache policy "$PKG" 2>/dev/null | sed -n 's/^  Candidate: //p')" "^$NEW$"

say "install-old: BEGIN ($PKG=$OLD)"
apt-get install -y --no-install-recommends "$PKG=$OLD" > /tmp/old.log 2>&1
OLD_RC=$?
say "install-old-rc: $OLD_RC"
req "install-old" "$OLD_RC" "^0$"
req "old-version-installed" "$(ver)" "^$OLD$"
req "old-status" "$(st)" "^install ok installed$"
req "changelog-absent-before-upgrade" "$(test -e /usr/share/doc/hobbyos-games/CHANGELOG && echo present || echo absent)" "^absent$"
req "payload-present-before" "$(test -f /GAMES/PONG.BIN && echo present || echo absent)" "^present$"
PONG_BEFORE=$(sha256sum /GAMES/PONG.BIN 2>/dev/null | cut -d' ' -f1)
say "pong-sha-before: $PONG_BEFORE"

say "upgrade: BEGIN"
apt-get install -y --no-install-recommends "$PKG" > /tmp/upg.log 2>&1
UPG_RC=$?
say "upgrade-rc: $UPG_RC"
req "upgrade" "$UPG_RC" "^0$"
grep -E '^(Unpacking|Setting up|Preparing to unpack) ' /tmp/upg.log | sed -n '1,8p' | sed "s|^|$P upgrade: |"
grep -E 'upgraded, 0 newly installed|newly installed' /tmp/upg.log | tail -n 1 | sed "s|^|$P upgrade-summary: |"
req "new-version-installed" "$(ver)" "^$NEW$"
req "new-status" "$(st)" "^install ok installed$"
req "changelog-present-after-upgrade" "$(test -e /usr/share/doc/hobbyos-games/CHANGELOG && echo present || echo absent)" "^present$"
req "changelog-content" "$(head -n 1 /usr/share/doc/hobbyos-games/CHANGELOG 2>/dev/null)" "^hobbyos-games $NEW$"
req "payload-survived-upgrade" "$(sha256sum /GAMES/PONG.BIN 2>/dev/null | cut -d' ' -f1)" "^$PONG_BEFORE$"
req "installed-equals-candidate" "$(apt-cache policy "$PKG" 2>/dev/null | sed -n 's/^  Installed: //p')" "^$NEW$"
dpkg --verify "$PKG" > /tmp/v.log 2>&1; VRC=$?
say "verify-rc: $VRC lines=$(wc -l < /tmp/v.log | tr -d ' ')"
req "dpkg-verify-after-upgrade" "$VRC" "^0$"
req "dpkg-L-count" "$(dpkg -L "$PKG" 2>/dev/null | wc -l | tr -d ' ')" "^[0-9]+$"
say "dpkg-L-changelog: $(dpkg -L "$PKG" 2>/dev/null | grep -c CHANGELOG)"

say "negative: a version the archive does not have"
apt-get install -y --no-install-recommends "$PKG=9.9.9" > /tmp/bad.log 2>&1
BAD_RC=$?
say "nonexistent-version-rc: $BAD_RC"
req "nonexistent-version-refused" "$BAD_RC" "^[1-9][0-9]*$"
req "version-unchanged-after-refusal" "$(ver)" "^$NEW$"

say "reinstall-same-version (idempotent upgrade)"
apt-get install -y --reinstall --no-install-recommends "$PKG" > /tmp/re.log 2>&1
RE_RC=$?
say "reinstall-rc: $RE_RC"
req "reinstall-same-version" "$RE_RC" "^0$"
req "version-after-reinstall" "$(ver)" "^$NEW$"

sync
if [ "$FAILS" = 0 ]; then say "=== ALL PASS ==="; else say "=== FAIL: $FAILS check(s) ==="; fi
PAYLOAD
} | sed -e "s|@ARCHIVE@|$ARCHIVE|g" -e "s|@PKG@|$PKG|g" \
      -e "s|@OLD@|$OLD_VER|g" -e "s|@NEW@|$NEW_VER|g" > "$ESP/P6TEST.SH"
chmod +x "$ESP/P6TEST.SH"
printf '/usr/bin/bash /boot/P6TEST.SH\n' > "$ESP/WAVE.CFG"

python3 "$ROOT/tools/chrome/mk_chrome_disk.py" --out "$WORK/disk.img" \
  --debian-ext2 "$RAW" --esp-dir "$ESP" > "$WORK/mkdisk.log" 2>&1 \
  || { tail -20 "$WORK/mkdisk.log" | tee -a "$GATELOG"; die "disk assembly failed"; }
log "  $(tail -1 "$WORK/mkdisk.log")"

log "=== 5. boot (deadline ${TIMEOUT_S}s, $ACCEL) ==="
boot_arm64 "$LOG" "[P6] === ALL PASS ===" "p6" "$TIMEOUT_S" "$ROOT/hobbyos.elf" "$WORK/disk.img" "$ACCEL" \
  | tee -a "$GATELOG"
RC=${PIPESTATUS[0]}
[ -s "$LOG" ] || die "no serial output"
grep -aE '^\[P6\]' "$LOG" | sed 's/\r$//' | tee -a "$GATELOG"

log ""
if [ "$RC" = 0 ]; then
  log "VERDICT: PASS (upgrade $OLD_VER -> $NEW_VER from the archive, payload and"
  log "                CHANGELOG observable, dpkg --verify clean, bogus version refused)"
  rm -f "$WORK/rootfs.ext2"
  exit 0
else
  log "VERDICT: FAIL — see $LOG"
  exit 1
fi
