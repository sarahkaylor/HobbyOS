#!/usr/bin/env bash
# tools/pkg/gate_apt_upgrade_arm64.sh — end-to-end apt upgrade gate on HobbyOS aarch64.
#
# Proves the installed HobbyOS rootfs (built by `make disk.img` with the apt
# stack + seeded dpkg database) updates the kernel, the core applications and
# the IceWM/X11 display stack with `apt update` + `apt upgrade`/`dist-upgrade`,
# then boots the upgraded kernel from the ESP via UEFI/Limine.
#
# Two boots on one disk image:
#   Boot 1 (MODE=test kernel, /boot/APT1.SH via WAVE.CFG): dpkg knows the seeded
#     v1 packages; apt-get update reads a signed two-version archive; apt-get
#     upgrade/dist-upgrade installs v2 of hobbyos-core, hobbyos-x11 and
#     hobbyos-kernel; dpkg --verify is clean; /boot/boot/hobbyos.bin hash changes
#     to the v2 kernel; the script switches /boot/WAVE.CFG so boot 2 runs the
#     host-staged /boot/VERIFY.SH on the ESP.
#   Boot 2 (UEFI + Limine, no -kernel): the upgraded ESP kernel (/boot/boot/hobbyos.bin)
#     boots and /boot/VERIFY.SH observes uname -r = 6.1-hobbyos-2 plus the v2
#     package versions/changelogs, printing the final marker.
#
# Usage:
#   tools/pkg/gate_apt_upgrade_arm64.sh [--verb dist-upgrade|upgrade]
#                                       [--timeout SEC] [--work-dir DIR]
#                                       [--accel hvf|tcg] [--no-build] [--keep]
# Exit: 0 PASS, 1 FAIL, 2 setup/build error.
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT" || exit 2
. "$ROOT/tools/pkg/lib/boot_arm64.sh"

VERB="dist-upgrade"
TIMEOUT_S=240
WORK=""
DO_BUILD=1
ACCEL=""
KEEP=0
PORT="${APT_GATE_PORT:-18099}"

usage() { sed -n '2,26p' "$0" | sed 's/^# \{0,1\}//'; exit "${1:-0}"; }
say() { printf '%s\n' "$*"; }
die() { printf '\nFATAL: %s\n' "$*" >&2; exit 2; }

while [ $# -gt 0 ]; do
  case "$1" in
    --verb)     VERB=$2; shift 2 ;;
    --timeout)  TIMEOUT_S=$2; shift 2 ;;
    --work-dir) WORK=$2; shift 2 ;;
    --accel)    ACCEL=$2; shift 2 ;;
    --no-build) DO_BUILD=0; shift ;;
    --keep)     KEEP=1; shift ;;
    -h|--help)  usage 0 ;;
    *) echo "unknown arg: $1" >&2; usage 2 ;;
  esac
done
case "$VERB" in upgrade|dist-upgrade) ;; *) die "--verb must be upgrade or dist-upgrade" ;; esac

RUNID="$(date -u +%Y%m%dT%H%M%SZ)"
[ -n "$WORK" ] || WORK="$ROOT/evidence/pkg-arm64/apt-upgrade-$RUNID"
mkdir -p "$WORK" || die "cannot create $WORK"
LOG1="$WORK/serial-boot1.log"
LOG2="$WORK/serial-boot2.log"
GATELOG="$WORK/gate.log"
: > "$GATELOG"
log() { printf '%s\n' "$*" | tee -a "$GATELOG"; }

ACCEL=${ACCEL:-hvf}
[ "$ACCEL" = "hvf" ] && [ "$(uname -s)-$(uname -m)" != "Darwin-arm64" ] && ACCEL=tcg
if [ "$ACCEL" != "hvf" ]; then die "this gate needs HVF on Darwin-arm64 for the UEFI boot phases"; fi

OBJCOPY="${OBJCOPY:-$(command -v llvm-objcopy || echo /opt/homebrew/opt/llvm/bin/llvm-objcopy)}"
[ -x "$OBJCOPY" ] || die "llvm-objcopy not found"
EDK2="${EDK2_AARCH64:-/opt/homebrew/share/qemu/edk2-aarch64-code.fd}"
[ -f "$EDK2" ] || die "aarch64 EDK2 firmware not found: $EDK2"
command -v python3 >/dev/null || die "python3 not found"
command -v qemu-system-aarch64 >/dev/null || die "qemu-system-aarch64 not found"

V1=1.0.0-1
V2=1.0.0-2
PKGS="hobbyos-core hobbyos-x11 hobbyos-kernel"
ARCHIVE="http://10.0.2.2:$PORT/hobbyos"

cleanup() {
  [ -n "${HTTP_PID:-}" ] && kill "$HTTP_PID" 2>/dev/null
  if [ "$KEEP" = 0 ] && [ -n "${WORK:-}" ] && [ -d "$WORK" ]; then
    rm -f "$WORK/disk.img" "$WORK/rootfs-copy.img" 2>/dev/null
  fi
}
trap cleanup EXIT

log "=== apt upgrade gate (verb=$VERB, arch=arm64, accel=$ACCEL, deadline=${TIMEOUT_S}s) ==="
log "  work: $WORK"

# ---------------------------------------------------------------- 1. build ---
if [ "$DO_BUILD" = 1 ]; then
  log "=== 1. build installed HobbyOS disk (MODE=test, DESKTOP=icewm, apt stack) ==="
  if ! make -j8 ARCH=arm MODE=test DESKTOP=icewm TOOLS_SKIP=1 BROWSER_SKIP=1 X11_JOBS=1 \
        APT_STACK=1 APT_REPO_URL="$ARCHIVE" KERNEL_RELEASE=6.1-hobbyos-1 disk.img \
        > "$WORK/build-v1.log" 2>&1; then
    tail -30 "$WORK/build-v1.log" | tee -a "$GATELOG"
    die "disk build failed"
  fi
  grep -E "stage_apt_stack:|seed_rootfs_dpkg:" "$WORK/build-v1.log" | tee -a "$GATELOG" || true
  [ -f "$ROOT/hobbyos.elf" ] || die "hobbyos.elf missing"
  file "$ROOT/hobbyos.elf" | grep -q "ARM aarch64" || die "hobbyos.elf is not aarch64"

  mkdir -p "$WORK/v1" "$WORK/v2" "$WORK/v2obj"
  cp -f "$ROOT/hobbyos.elf" "$WORK/v1/hobbyos.elf"
  cp -f "$ROOT/obj/arm/hobbyos.bin" "$WORK/v1/hobbyos.bin"
  rm -rf "$WORK/esp"; cp -R "$ROOT/obj/arm/esp_stage" "$WORK/esp"

  log "=== 2. rebuild v2 kernel (KERNEL_RELEASE=6.1-hobbyos-2) ==="
  if ! make -j8 ARCH=arm MODE=test DESKTOP=icewm TOOLS_SKIP=1 BROWSER_SKIP=1 X11_JOBS=1 \
        KERNEL_RELEASE=6.1-hobbyos-2 hobbyos.elf > "$WORK/build-v2-kernel.log" 2>&1; then
    tail -30 "$WORK/build-v2-kernel.log" | tee -a "$GATELOG"
    die "v2 kernel build failed"
  fi
  "$OBJCOPY" -O binary "$ROOT/hobbyos.elf" "$WORK/v2/hobbyos.bin" || die "v2 objcopy failed"
  cp -f "$WORK/v2/hobbyos.bin" "$WORK/v2obj/hobbyos.bin"
fi

for f in "$WORK/v1/hobbyos.elf" "$WORK/v1/hobbyos.bin" "$WORK/v2/hobbyos.bin" "$WORK/esp/boot/hobbyos.bin"; do
  [ -f "$f" ] || die "missing build artifact: $f (run without --no-build)"
done
V1HASH="$(python3 -c 'import hashlib,sys;print(hashlib.sha256(open(sys.argv[1],"rb").read()).hexdigest())' "$WORK/v1/hobbyos.bin")"
V2HASH="$(python3 -c 'import hashlib,sys;print(hashlib.sha256(open(sys.argv[1],"rb").read()).hexdigest())' "$WORK/v2/hobbyos.bin")"
[ "$V1HASH" != "$V2HASH" ] || die "v1 and v2 kernel payloads are identical"
log "  v1 kernel sha256: $V1HASH"
log "  v2 kernel sha256: $V2HASH"

# ------------------------------------------------------ 3. two-version repo ---
log "=== 3. build v1 + v2 packages and signed archive ==="
MANS="$WORK/manifests-v2"
rm -rf "$MANS"; cp -R "$ROOT/tools/pkg/pkgs" "$MANS"
python3 - "$MANS" "$V2" <<'PY' || die "could not derive v2 manifests"
import os, re, sys
mans, newver = sys.argv[1], sys.argv[2]
for pkg in ("hobbyos-core", "hobbyos-x11", "hobbyos-kernel"):
    path = os.path.join(mans, pkg + ".toml")
    s = open(path).read()
    s2, n = re.subn(r'^version = "[^"]+"', f'version = "{newver}"', s, count=1, flags=re.M)
    if n != 1:
        sys.exit(f"no version line in {path}")
    entry = ('  { dest = "/usr/share/doc/%s/CHANGELOG", mode = "0644", text = """'
             '%s %s\\n""" },\n' % (pkg, pkg, newver))
    s2 = s2.replace("files = [\n", "files = [\n" + entry, 1)
    open(path, "w").write(s2)
    print(f"derived {pkg} -> {newver}")
PY

DEBS_ALL="$WORK/debs-all"; rm -rf "$DEBS_ALL"; mkdir -p "$DEBS_ALL"
cp "$ROOT"/obj/arm/pkg-debs/hobbyos-base_*.deb "$DEBS_ALL/" 2>/dev/null || true
cp "$ROOT"/obj/arm/pkg-debs/hobbyos-archive-keyring_*.deb "$DEBS_ALL/" 2>/dev/null || true
cp "$ROOT"/obj/arm/pkg-debs/hobbyos-kernel_${V1}_arm64.deb "$DEBS_ALL/" || die "v1 kernel deb missing"
cp "$ROOT"/obj/arm/pkg-debs/hobbyos-core_${V1}_arm64.deb "$DEBS_ALL/" || die "v1 core deb missing"
cp "$ROOT"/obj/arm/pkg-debs/hobbyos-x11_${V1}_arm64.deb "$DEBS_ALL/" || die "v1 x11 deb missing"

DEBS_V2="$WORK/debs-v2"; rm -rf "$DEBS_V2"; mkdir -p "$DEBS_V2"
python3 tools/pkg/build.py --manifests "$MANS" --pkg hobbyos-core --pkg hobbyos-x11 \
    --arch arm64 --build-dir obj/arm --out-dir "$DEBS_V2" > "$WORK/build-v2-pkgs.log" 2>&1 \
  || { tail -20 "$WORK/build-v2-pkgs.log" | tee -a "$GATELOG"; die "v2 core/x11 package build failed"; }
python3 tools/pkg/build.py --manifests "$MANS" --pkg hobbyos-kernel \
    --arch arm64 --build-dir "$WORK/v2obj" --out-dir "$DEBS_V2" > "$WORK/build-v2-kernel-pkg.log" 2>&1 \
  || { tail -20 "$WORK/build-v2-kernel-pkg.log" | tee -a "$GATELOG"; die "v2 kernel package build failed"; }
cp "$DEBS_V2"/*.deb "$DEBS_ALL/" || die "no v2 debs built"
ls "$DEBS_ALL" | sed 's/^/    /' | tee -a "$GATELOG"

REPO="$WORK/repo/hobbyos"; rm -rf "$WORK/repo"; mkdir -p "$REPO"
python3 tools/pkg/repo.py --deb-dir "$DEBS_ALL" --repo-dir "$REPO" \
    --architectures "arm64 all" --gpg-home tools/pkg/keys/gnupg > "$WORK/repo.log" 2>&1 \
  || { tail -15 "$WORK/repo.log" | tee -a "$GATELOG"; die "repo.py failed"; }
python3 tools/pkg/verify.py --repo "$REPO" --keyring tools/pkg/keys/hobbyos-archive.gpg \
    > "$WORK/verify.log" 2>&1 || { tail -15 "$WORK/verify.log" | tee -a "$GATELOG"; die "verify.py failed"; }
log "  archive: $(tail -1 "$WORK/verify.log")"
log "  stanzas: $(grep -c '^Package:' "$REPO/dists/stable/main/binary-arm64/Packages") arm64 entries"

# ------------------------------------------- 4. serve repo on host loopback ---
( cd "$WORK/repo" && exec python3 -m http.server "$PORT" --bind 127.0.0.1 ) \
    > "$WORK/httpd.log" 2>&1 &
HTTP_PID=$!
trap cleanup EXIT
ok=0
for _ in $(seq 1 30); do
  if python3 - "http://127.0.0.1:$PORT/hobbyos/dists/stable/Release" <<'PY'
import sys, urllib.request
try:
    with urllib.request.urlopen(sys.argv[1], timeout=1) as r:
        sys.exit(0 if r.status == 200 else 1)
except Exception:
    sys.exit(1)
PY
  then ok=1; break; fi
  sleep 0.2
done
[ "$ok" = 1 ] || die "local archive server did not come up on port $PORT"
log "=== 4. archive served at $ARCHIVE (host 127.0.0.1:$PORT) ==="

# ------------------------------------------------- 5. boot-1 disk + script ---
cat > "$WORK/esp/VERIFY.SH" <<'VEOF'
#!/usr/bin/bash
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export HOME=/root LC_ALL=C DEBIAN_FRONTEND=noninteractive
P="[APTUP2]"
FAILS=0
say() { echo "$P $*"; }
req() {
  if echo "$2" | grep -Eq "$3"; then say "check-ok: $1 = $2"; else say "check-FAIL: $1 = $2 (want /$3/)"; FAILS=$((FAILS+1)); fi
}
ver() { dpkg-query -W -f='${Version}' "$1" 2>/dev/null; }
say "=== boot 2: UEFI/Limine boot of the upgraded ESP kernel ==="
req "upgraded-kernel-release" "$(uname -r)" "^6\\.1-hobbyos-2$"
req "boot2-core-version" "$(ver hobbyos-core)" "^1\\.0\\.0-2$"
req "boot2-x11-version" "$(ver hobbyos-x11)" "^1\\.0\\.0-2$"
req "boot2-kernel-version" "$(ver hobbyos-kernel)" "^1\\.0\\.0-2$"
req "boot2-kernel-payload" "$(sha256sum /boot/boot/hobbyos.bin 2>/dev/null | cut -d' ' -f1)" "^@V2HASH@$"
req "boot2-core-doc" "$(head -1 /usr/share/doc/hobbyos-core/CHANGELOG 2>/dev/null)" "^hobbyos-core 1\\.0\\.0-2$"
if [ "$FAILS" = 0 ]; then say "=== ALL PASS ==="; else say "=== FAIL: $FAILS check(s) ==="; fi
sync
VEOF
sed -i.bak -e "s/@V2HASH@/$V2HASH/g" "$WORK/esp/VERIFY.SH"
chmod +x "$WORK/esp/VERIFY.SH"
cat > "$WORK/esp/APT1.SH" <<'APTSH'
#!/usr/bin/bash
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export HOME=/root LC_ALL=C DEBIAN_FRONTEND=noninteractive
P="[APTUP1]"
FAILS=0
say() { echo "$P $*"; }
req() {
  if echo "$2" | grep -Eq "$3"; then say "check-ok: $1 = $2"; else say "check-FAIL: $1 = $2 (want /$3/)"; FAILS=$((FAILS+1)); fi
}
ver() { dpkg-query -W -f='${Version}' "$1" 2>/dev/null; }
say "=== boot 1: apt update + apt @VERB@ ==="
say "kernel: $(uname -r)"
req "seeded-core-version" "$(ver hobbyos-core)" "^1\.0\.0-1$"
req "seeded-x11-version" "$(ver hobbyos-x11)" "^1\.0\.0-1$"
req "seeded-kernel-version" "$(ver hobbyos-kernel)" "^1\.0\.0-1$"
for sp in hobbyos-desktop-apps hobbyos-games hobbyos-gnu-tools hobbyos-build-tools hobbyos-ldso hobbyos-installer hobbyos-fbcon hobbyos-fsck hobbyos-nano hobbyos-net-tools hobbyos-proc-tools hobbyos-x11-apps hobbyos-curses hobbyos-selfhost; do
  req "seeded-$sp-version" "$(ver $sp)" "^1\.0\.0-1$"
done
req "seeded-package-count" "$(dpkg-query -W -f='${Package}\n' 2>/dev/null | wc -l | tr -d ' ')" "^19$"
req "apt-source-configured" "$(grep -c 'URIs: http://10.0.2.2:@PORT@/hobbyos' /etc/apt/sources.list.d/hobbyos.sources 2>/dev/null)" "^1$"
req "kernel-payload-before" "$(sha256sum /boot/boot/hobbyos.bin 2>/dev/null | cut -d' ' -f1)" "^@V1HASH@$"
say "update: BEGIN"
apt-get -o Acquire::Languages=none update > /tmp/upd.log 2>&1
UPD_RC=$?
say "update-rc: $UPD_RC"
req "apt-update" "$UPD_RC" "^0$"
grep -E '^(Get|Hit):' /tmp/upd.log | sed "s|^|$P upd: |"
say "candidate-core: $(apt-cache policy hobbyos-core 2>/dev/null | grep 'Candidate:')"
say "@VERB@: BEGIN"
apt-get -y @VERB@ > /tmp/upg.log 2>&1
UPG_RC=$?
say "@VERB@-rc: $UPG_RC"
req "apt-@VERB@" "$UPG_RC" "^0$"
grep -E '^(Unpacking|Setting up|Preparing to unpack) ' /tmp/upg.log | sed 's/^/APTUP1 upg: /' | head -40
grep -E '(^E:|^dpkg: |Errors were|error while|unable to|failed)' /tmp/upg.log | sed "s|^|$P err: |" | tail -25
if [ "$UPG_RC" != 0 ]; then tail -30 /tmp/upg.log | sed "s|^|$P upglog: |"; fi
grep -E 'upgraded, [0-9]+ newly installed' /tmp/upg.log | tail -1 | sed 's/^/APTUP1 summary: /'
req "post-core-version" "$(ver hobbyos-core)" "^1\.0\.0-2$"
req "post-x11-version" "$(ver hobbyos-x11)" "^1\.0\.0-2$"
req "post-kernel-version" "$(ver hobbyos-kernel)" "^1\.0\.0-2$"
req "core-changelog" "$(head -1 /usr/share/doc/hobbyos-core/CHANGELOG 2>/dev/null)" "^hobbyos-core 1\.0\.0-2$"
req "x11-changelog" "$(head -1 /usr/share/doc/hobbyos-x11/CHANGELOG 2>/dev/null)" "^hobbyos-x11 1\.0\.0-2$"
req "kernel-changelog" "$(head -1 /usr/share/doc/hobbyos-kernel/CHANGELOG 2>/dev/null)" "^hobbyos-kernel 1\.0\.0-2$"
req "kernel-payload-after" "$(sha256sum /boot/boot/hobbyos.bin 2>/dev/null | cut -d' ' -f1)" "^@V2HASH@$"
req "core-payload-present" "$(test -f /SH.BIN && echo present || echo absent)" "^present$"
req "x11-payload-present" "$(test -f /XSESSION.BIN && test -f /ICEWM.BIN && test -d /ICEWM/themes && echo present || echo absent)" "^present$"
dpkg --verify hobbyos-core > /tmp/vc.log 2>&1; VRC=$?
say "verify-core-rc: $VRC lines=$(wc -l < /tmp/vc.log | tr -d ' ')"
req "dpkg-verify-core" "$VRC" "^0$"
req "dpkg-verify-core-lines" "$(wc -l < /tmp/vc.log | tr -d ' ')" "^0$"
dpkg --verify hobbyos-x11 > /tmp/vx.log 2>&1; VXRC=$?
say "verify-x11-rc: $VXRC lines=$(wc -l < /tmp/vx.log | tr -d ' ')"
req "dpkg-verify-x11" "$VXRC" "^0$"
req "dpkg-verify-x11-lines" "$(wc -l < /tmp/vx.log | tr -d ' ')" "^0$"
dpkg --verify hobbyos-kernel > /tmp/vk.log 2>&1; VKRC=$?
say "verify-kernel-rc: $VKRC lines=$(wc -l < /tmp/vk.log | tr -d ' ')"
req "dpkg-verify-kernel" "$VKRC" "^0$"
req "dpkg-verify-kernel-lines" "$(wc -l < /tmp/vk.log | tr -d ' ')" "^0$"
dpkg --verify > /tmp/vall.log 2>&1; VARC=$?
say "verify-all-rc: $VARC lines=$(wc -l < /tmp/vall.log | tr -d ' ')"
req "dpkg-verify-all" "$VARC" "^0$"
req "dpkg-verify-all-lines" "$(wc -l < /tmp/vall.log | tr -d ' ')" "^0$"
req "up-to-date-after-upgrade" "$(apt-get -s upgrade 2>/dev/null | grep -c '^Inst ')" "^0$"

printf '/usr/bin/bash /boot/VERIFY.SH\n' > /boot/WAVE.CFG
sync
if [ "$FAILS" = 0 ]; then say "=== ALL PASS ==="; else say "=== FAIL: $FAILS check(s) ==="; fi
APTSH
# Expand the placeholders in the generated boot-1 script (and the nested
# VERIFY.SH heredoc, whose placeholders are intentionally left for the guest
# shell to inherit already-expanded values).
sed -i.bak -e "s/@VERB@/$VERB/g" -e "s/@PORT@/$PORT/g" \
    -e "s/@V1HASH@/$V1HASH/g" -e "s/@V2HASH@/$V2HASH/g" "$WORK/esp/APT1.SH"
chmod +x "$WORK/esp/APT1.SH"
printf '/usr/bin/bash /boot/APT1.SH\n' > "$WORK/esp/WAVE.CFG"
log "=== 5. boot 1: apt update + apt $VERB (kernel $V1 -> $V2) ==="
python3 tools/mkdisk_ext2.py --fs ext4 --out "$WORK/disk.img" --esp-dir "$WORK/esp" \
    --root-dir "$ROOT/obj/arm/rootfs_stage" --disk-mb 1200 --swapfile-mb 0 \
    > "$WORK/mkdisk.log" 2>&1 || { tail -10 "$WORK/mkdisk.log" | tee -a "$GATELOG"; die "mkdisk failed"; }
boot_arm64 "$LOG1" "[APTUP1] === ALL PASS ===" aptup1 "$TIMEOUT_S" "$WORK/v1/hobbyos.elf" "$WORK/disk.img" "$ACCEL" \
  | tee -a "$GATELOG"
RC1=${PIPESTATUS[0]}
[ -s "$LOG1" ] || die "no serial output from boot 1"
grep -aE '^\[APTUP1\]' "$LOG1" | sed 's/\r$//' | tee -a "$GATELOG"
if [ "$RC1" != 0 ]; then
  log "VERDICT: FAIL in boot 1 — see $LOG1"
  exit 1
fi

# ------------------------------------------------------------- 6. boot 2 ---
log "=== 6. boot 2: UEFI/Limine boots the upgraded /boot/hobbyos.bin ==="
rm -f "$LOG2" "$LOG2.qemu.err"
python3 - "$TIMEOUT_S" "$LOG2" "[APTUP2] === ALL PASS ===" qemu-system-aarch64 \
    -M virt,gic-version=3,highmem=on -cpu host -accel hvf -smp 8 -m 16384M \
    -bios "$EDK2" -display none -serial "file:$LOG2" -action shutdown=poweroff \
    -drive "if=none,file=$WORK/disk.img,format=raw,id=hd0" \
    -device virtio-blk-device,drive=hd0 \
    -device virtio-gpu-device -device virtio-keyboard-device -device virtio-tablet-device \
    -netdev user,id=net0 -device virtio-net-device,netdev=net0,mac=52:54:00:12:34:56 <<'PY' | tee -a "$GATELOG"
import os, re, signal, subprocess, sys, time
timeout_s = float(sys.argv[1]); log = sys.argv[2]; marker = sys.argv[3]
cmd = sys.argv[4:]
pat = re.compile(re.escape(marker))
t0 = time.monotonic(); seen = False
with open(log + ".qemu.err", "wb") as errf:
    p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=errf)
    while time.monotonic() - t0 < timeout_s:
        if p.poll() is not None:
            break
        try:
            txt = open(log, "rb").read().decode("utf-8", "replace")
        except OSError:
            txt = ""
        if pat.search(txt):
            seen = True; time.sleep(1.0); break
        time.sleep(0.5)
    if p.poll() is None:
        p.send_signal(signal.SIGTERM)
        for _ in range(10):
            if p.poll() is not None: break
            time.sleep(0.5)
        if p.poll() is None:
            p.send_signal(signal.SIGKILL)
        p.wait()
try:
    final = open(log, "rb").read().decode("utf-8", "replace")
except OSError:
    final = ""
seen = seen or bool(pat.search(final))
print(f"  [aptup2] QEMU rc={p.returncode} marker={'yes' if seen else 'no'}")
sys.exit(0 if seen else 1)
PY
RC2=${PIPESTATUS[0]}
[ -s "$LOG2" ] || { tail -20 "$LOG2.qemu.err" | tee -a "$GATELOG"; die "no serial output from boot 2"; }
grep -aE '^\[APTUP2\]' "$LOG2" | sed 's/\r$//' | tee -a "$GATELOG"
if [ "$RC2" != 0 ] || ! grep -aqF "[APTUP2] === ALL PASS ===" "$LOG2"; then
  log "VERDICT: FAIL in boot 2 — see $LOG2"
  exit 1
fi

log ""
log "VERDICT: PASS — apt update + apt $VERB upgraded hobbyos-core, hobbyos-x11 and"
log "         hobbyos-kernel $V1 -> $V2; dpkg --verify clean; the upgraded ESP"
log "         kernel (uname -r 6.1-hobbyos-2) booted via UEFI/Limine."
exit 0
