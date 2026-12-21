#!/usr/bin/env bash
# update-runtime.sh - pack a built OpenSSH stage tree into the git-tracked
# runtime tarball and refresh third_party/openssh/SHA256SUMS.
#
# Usage:
#   bash tools/openssh/update-runtime.sh <stage-dir> [version] [amd64|arm64]
#
# The resulting third_party/openssh/hobbyos-openssh-<version>-<debarch>.tar.xz
# is verified by tools/openssh/stage-openssh-rootfs.sh on every rootfs build.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
STAGE="${1:-}"
VER="${2:-10.6p2}"
DEBARCH="${3:-amd64}"
if [ -z "$STAGE" ] || [ ! -d "$STAGE" ]; then
  echo "usage: $0 <stage-dir> [version] [amd64|arm64]" >&2
  exit 2
fi
case "$DEBARCH" in
  amd64|arm64|intel|arm)
    case "$DEBARCH" in
      intel) DEBARCH=amd64 ;;
      arm) DEBARCH=arm64 ;;
    esac
    ;;
  *) echo "update-runtime: unsupported arch: $DEBARCH" >&2; exit 2 ;;
esac

# Validate the staged ELF architecture against the requested Debian arch so an
# arm64 stage can never overwrite the amd64 payload (or vice versa).
elf_mach="$(od -An -tx1 -j18 -N2 "$STAGE/usr/sbin/sshd" 2>/dev/null | tr -d ' \n')"
case "$DEBARCH" in
  amd64) want_mach=3e00 ;;
  arm64) want_mach=b700 ;;
esac
if [ "$elf_mach" != "$want_mach" ]; then
  echo "update-runtime: $STAGE/usr/sbin/sshd ELF machine 0x$elf_mach does not match $DEBARCH (want 0x$want_mach)" >&2
  exit 1
fi

for f in \
  usr/sbin/sshd \
  usr/lib/openssh/sshd-session \
  usr/lib/openssh/sshd-auth \
  usr/lib/openssh/sftp-server \
  usr/bin/ssh \
  usr/bin/ssh-keygen \
  usr/share/openssh/ssh-copy-id \
  etc/ssh/moduli; do
  [ -f "$STAGE/$f" ] || { echo "update-runtime: $STAGE missing $f" >&2; exit 1; }
done

OUT="$ROOT/third_party/openssh/hobbyos-openssh-${VER}-${DEBARCH}.tar.xz"
mkdir -p "$ROOT/third_party/openssh"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
members=()
for m in usr etc; do
  [ -e "$STAGE/$m" ] && members+=("$m")
done
tar -C "$STAGE" -I 'xz -T0 -6' -cf "$OUT.tmp" "${members[@]}"
mv -f "$OUT.tmp" "$OUT"

SUMS="$ROOT/third_party/openssh/SHA256SUMS"
base="$(basename "$OUT")"
new="$(cd "$(dirname "$OUT")" && sha256sum "$base" | awk '{print $1}')"
touch "$SUMS"
tmp="$SUMS.tmp"
awk -v f="$base" -v h="$new" '
  $2 == f || $2 == "*" f { next }
  { print }
  END { print h "  " f }
' "$SUMS" > "$tmp"
mv -f "$tmp" "$SUMS"
echo "packed $OUT ($(du -h "$OUT" | awk '{print $1}'))"
cat "$SUMS"
