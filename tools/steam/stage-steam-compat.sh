#!/usr/bin/env bash
# tools/steam/stage-steam-compat.sh — compile steamclient_login_patch.c into
# $OBJ_DIR/steam-compat/steamclient_login_patch.so for hobbyos-steam-compat.toml.
#
# Usage:
#   bash tools/steam/stage-steam-compat.sh [OUT_DIR]
#   python3 tools/pkg/build.py --arch amd64 --pkg hobbyos-steam-compat --out-dir obj/pkg
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$HERE/../.." && pwd)"
OUT_DIR="${1:-$REPO_ROOT/obj/intel/steam-compat}"
OUT_SO="$OUT_DIR/steamclient_login_patch.so"
CC="${CC:-gcc}"

mkdir -p "$OUT_DIR"
"$CC" -std=gnu11 -shared -fPIC -O1 -Wall -Wextra -Werror \
  -o "$OUT_SO" "$HERE/steamclient_login_patch.c" -lpthread
chmod 0755 "$OUT_SO"

if command -v readelf >/dev/null 2>&1; then
  bad_syms="$(readelf -V "$OUT_SO" 2>/dev/null \
    | grep -oE 'GLIBC_[0-9]+\.[0-9]+' | sort -u \
    | awk -F_ '{split($2,a,"."); if (a[1]*1000+a[2] > 2034) print $0}')"
  if [ -n "$bad_syms" ]; then
    echo "stage-steam-compat: FATAL glibc symbol > 2.34: $bad_syms" >&2
    exit 1
  fi
fi

echo "stage-steam-compat: staged $OUT_SO ($(stat -c '%s' "$OUT_SO") B)"
