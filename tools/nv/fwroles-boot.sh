#!/bin/bash
# =============================================================================
# tools/nv/fwroles-boot.sh -- one boot of a named VM with the image under test,
# under the VM's own lock, and a capture that names its own sha.
#
# Why this exists rather than a bare `qm start`: the shared disk and the shared
# serial log are the two things two lanes can silently swap under each other.
# This script owns the whole window in ONE ssh process that holds
# flock(<remote dir>/.boot.lock) from the image swap to the last capture byte,
# so a second lane (however it starts a boot) sees a busy lock or a different
# image, never a half-swapped one.
#
# Usage: tools/nv/fwroles-boot.sh <vmid> <image> <tag> [pattern]
#
#   300 -> /root/hobbyos-nv   (RTX 4090, AD102)   default pattern: 'stage5 result'
#   313 -> /root/hobbyos5090  (RTX 5090, GB202)   default pattern: '^\[NV-FW\] check'
#
# The pattern is the row after which the boot is done for this card: the SEC2
# launch result on the 4090, the firmware-set check row on the 5090.  The
# capture is taken one settle later and the VM is stopped, so the log does not
# grow with user-space test rows.
#
# Prints, and keeps in evidence/nv/fwroles-<tag>.log:
#   PROV vmid=... image_sha256=... remote_sha256=... image_match=1
#   PROV serial_inode=... capture=... bytes=... pattern_seen=1 qm_after=stopped
# Exit: 0 capture kept, 1 image mismatch / boot failure, 75 lock timeout.
# =============================================================================
set -u

VMID=${1:?usage: fwroles-boot.sh <vmid> <image> <tag> [pattern]}
IMG=${2:?usage: fwroles-boot.sh <vmid> <image> <tag> [pattern]}
TAG=${3:?usage: fwroles-boot.sh <vmid> <image> <tag> [pattern]}
case "$VMID" in
300) RDIR=/root/hobbyos-nv; DEFPAT='stage5 result' ;;
313) RDIR=/root/hobbyos5090; DEFPAT='^\[NV-FW\] check' ;;
*) echo "unknown vmid $VMID (300 or 313)" >&2; exit 2 ;;
esac
PATTERN=${4:-$DEFPAT}
LOG=evidence/nv/fwroles-${TAG}.log
mkdir -p evidence/nv

[ -f "$IMG" ] || { echo "no image at $IMG" >&2; exit 2; }
SHA=$(sha256sum "$IMG" | cut -c1-64)
echo "[fwroles] vm=$VMID tag=$TAG image=$IMG sha256=$SHA pattern='$PATTERN'"

# The other card's VM must be idle: the two GPUs are different, but the lane
# that boots one of them also uses r1's CPU/RAM budget, and a boot of both at
# once is not a measurement either card asked for.
OTHER=313; [ "$VMID" = 313 ] && OTHER=300
OTHER_ST=$(ssh -F "$HOME/.ssh/config" r1 "qm status $OTHER 2>/dev/null | awk '{print \$2}'")
case "$OTHER_ST" in
""|stopped) : ;;
*) echo "[fwroles] refusing: VM $OTHER is $OTHER_ST (the other card's lane owns it)" >&2; exit 1 ;;
esac

PROV=$(gzip -1 -c "$IMG" | ssh -F "$HOME/.ssh/config" r1 "
set -u
exec 9>$RDIR/.boot.lock
flock -w 900 9 || { echo 'PROV lock=timeout'; exit 75; }
st=\$(qm status $VMID 2>/dev/null | awk '{print \$2}')
[ \"\$st\" = stopped ] || { echo \"PROV vm=$VMID state=\$st running=1\"; exit 1; }
gunzip -c > $RDIR/disk.img.in || exit 1
mv -f $RDIR/disk.img.in $RDIR/disk.img.new
got=\$(sha256sum $RDIR/disk.img.new | cut -c1-64)
echo \"PROV vmid=$VMID image_sha256=$SHA remote_sha256=\$got image_match=\$([ \"\$got\" = \"$SHA\" ] && echo 1 || echo 0)\"
[ \"\$got\" = \"$SHA\" ] || exit 1
mv -f $RDIR/disk.img.new $RDIR/disk.img
: > $RDIR/serial.log
ino=\$(stat -c %i $RDIR/serial.log)
qm start $VMID >/dev/null || exit 1
seen=0
i=0
while [ \$i -lt 200 ]; do
  sleep 2
  i=\$((i + 1))
  if grep -aq -e '$PATTERN' $RDIR/serial.log; then seen=1; break; fi
done
sleep 3
cp $RDIR/serial.log $RDIR/serial.capture.$TAG.log
qm stop $VMID >/dev/null 2>&1
sleep 1
after=\$(qm status $VMID 2>/dev/null | awk '{print \$2}')
bytes=\$(wc -c < $RDIR/serial.capture.$TAG.log)
echo \"PROV serial_inode=\$ino capture=$RDIR/serial.capture.$TAG.log bytes=\$bytes pattern_seen=\$seen qm_after=\$after\"
echo \"PROV vm=$VMID image=$IMG tag=$TAG utc=\$(date -u +%Y-%m-%dT%H:%M:%SZ)\"
") || { echo "$PROV"; echo "[fwroles] boot window failed" >&2; exit 1; }

echo "$PROV"
case "$PROV" in
*"pattern_seen=1"*) : ;;
*) echo "[fwroles] the pattern never appeared; keeping the capture anyway under .miss" >&2
   ssh -F "$HOME/.ssh/config" r1 "cat $RDIR/serial.capture.$TAG.log" > "$LOG.miss"
   echo "[fwroles] wrote $LOG.miss"; exit 1 ;;
esac
case "$PROV" in
*"image_match=1"*) : ;;
*) echo "[fwroles] image sha mismatch on r1; not keeping a capture" >&2; exit 1 ;;
esac

ssh -F "$HOME/.ssh/config" r1 "cat $RDIR/serial.capture.$TAG.log" > "$LOG" || exit 1
{
  echo "# tools/nv/fwroles-boot.sh $(date -u +%Y-%m-%dT%H:%M:%SZ)"
  echo "# $PROV" | tr '\n' ' '
  echo
  echo "# local sha256 of the kept capture: $(sha256sum "$LOG" | cut -c1-64)"
} > "$LOG.meta"
echo "[fwroles] kept $LOG ($(wc -c < "$LOG") bytes); meta in $LOG.meta"
