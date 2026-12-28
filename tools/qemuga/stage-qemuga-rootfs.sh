#!/usr/bin/env bash
# tools/qemuga/stage-qemuga-rootfs.sh — install the native QEMU guest agent
# into a staged HobbyOS rootfs.
#
#   bash tools/qemuga/stage-qemuga-rootfs.sh --root <ROOT_STAGE>
#
# Installs /usr/local/sbin/hobbyos-guest-agent (a copy of the root
# /GUESTAGT.BIN staged by the Makefile) and adds the XSESSION autostart line
# "@root /GUESTAGT.BIN" to /XSTART.TXT.  The kernel also autostarts the
# agent when a named virtio-serial port is present; the XSTART line keeps
# apt-installed agents working on images with an older kernel, and the
# driver's one-opener rule makes a duplicate launch exit quietly.
set -euo pipefail

ROOT=""
while [ $# -gt 0 ]; do
  case "$1" in
    --root) ROOT=$2; shift 2 ;;
    -h|--help) sed -n '2,15p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "stage-qemuga-rootfs: unknown argument: $1" >&2; exit 2 ;;
  esac
done
[ -n "$ROOT" ] || { echo "stage-qemuga-rootfs: --root is required" >&2; exit 2; }
[ -d "$ROOT" ] || { echo "stage-qemuga-rootfs: no such root: $ROOT" >&2; exit 2; }

BIN="$ROOT/GUESTAGT.BIN"
if [ ! -f "$BIN" ]; then
  echo "stage-qemuga-rootfs: $BIN missing (the Makefile stages it before this script)" >&2
  exit 1
fi

mkdir -p "$ROOT/usr/local/sbin"
cp -f "$BIN" "$ROOT/usr/local/sbin/hobbyos-guest-agent"
chmod 0755 "$ROOT/usr/local/sbin/hobbyos-guest-agent" "$BIN"

LINE='@root /GUESTAGT.BIN'
XSTART="$ROOT/XSTART.TXT"
if [ ! -f "$XSTART" ]; then
  printf '%s\n' "$LINE" > "$XSTART"
  chmod 0644 "$XSTART"
elif ! grep -qF "$LINE" "$XSTART"; then
  printf '%s\n' "$LINE" >> "$XSTART"
fi
echo "[qemuga] staged /GUESTAGT.BIN and /usr/local/sbin/hobbyos-guest-agent"
