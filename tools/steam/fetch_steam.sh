#!/usr/bin/env bash
# tools/steam/fetch_steam.sh — fetch the REAL Steam client (steamrt64, x86-64)
# bootstrapper from Valve's CDN into obj/steam/dl, verified against the sha256
# the manifest itself publishes.
#
# Why the manifest and not a pinned URL: Valve revs the package name every
# build (`steam_steamrt_ubuntu12.zip.<gitsha>`), so a hardcoded URL rots within
# days.  The manifest `steam_client_steamrt64` is the stable endpoint; it names
# the current file and its sha2, and we verify what we downloaded against that
# number rather than trusting the transport.
#
# Usage:  tools/steam/fetch_steam.sh [--client] [--dir DIR]
#   (default)   fetch + extract the bootstrapper only (~11 MB)
#   --client    also fetch every client package and lay down a full install
#               tree (~1.5 GB unpacked) — the "already installed" state, so a
#               boot never has to download during the test.
set -u
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
D="${STEAM_DL_DIR:-$ROOT/obj/steam/dl}"
MANIFEST_BASE="${STEAM_MANIFEST_BASE:-https://client-update.steamstatic.com}"
WANT_CLIENT=0
while [ $# -gt 0 ]; do
  case "$1" in
  --client) WANT_CLIENT=1 ;;
  --dir) shift; D="$1" ;;
  -h | --help) sed -n '2,20p' "$0"; exit 0 ;;
  *) echo "fetch_steam: unknown argument $1" >&2; exit 2 ;;
  esac
  shift
done
mkdir -p "$D" || exit 2

get() { # get <url> <out>
  if [ -s "$2" ]; then return 0; fi
  echo "fetch_steam: GET $1"
  curl -fS --retry 3 --retry-delay 2 -o "$2.part" "$1" || {
    rm -f "$2.part"
    echo "fetch_steam: download failed: $1" >&2
    return 1
  }
  mv -f "$2.part" "$2"
}

# --- manifest ------------------------------------------------------------
M="$D/steam_client_steamrt64.manifest"
get "$MANIFEST_BASE/steam_client_steamrt64" "$M" || exit 2

# The manifest is Valve's KeyValues text: block name, then "file"/"size"/"sha2".
# Emit  <block> <file> <size> <sha2>  for every block that has all three.
python3 - "$M" <<'PY' > "$D/packages.txt" || exit 2
import re, sys
txt = open(sys.argv[1], "r", errors="replace").read()
# tokenize: quoted strings and braces
toks = re.findall(r'"[^"]*"|[{}]', txt)
out, stack, cur = [], [], {}

def flush():
    if cur.get("file") and cur.get("sha2"):
        out.append((stack[-1] if stack else "?", cur["file"],
                    int(cur.get("size", "0")), cur["sha2"]))

i = 0
while i < len(toks):
    t = toks[i]
    if t == "{":
        i += 1
        continue
    if t == "}":
        flush()
        cur = {}
        if stack:
            stack.pop()
        i += 1
        continue
    name = t.strip('"')
    # a key is followed by a value or by a block
    if i + 1 < len(toks):
        nxt = toks[i + 1]
        if nxt == "{":
            flush()
            cur = {}
            stack.append(name)
            i += 2
            continue
        if nxt.startswith('"'):
            cur[name] = nxt.strip('"')
            i += 2
            continue
    i += 1
for blk, f, sz, sha in out:
    print(f"{blk}\t{f}\t{sz}\t{sha}")
PY

echo "fetch_steam: manifest $(grep -c . "$D/packages.txt") packages"

# --- bootstrapper: the block whose file is the steamrt launcher zip ---------
# The package name is manifest-specific: the ubuntu12 manifest calls it
# `steam_steamrt_ubuntu12.zip.<sha>`, the steamrt64 manifest
# `steam_steamrt_steamrt64.zip.<sha>` (and an older 64-bit launcher is
# `steam_steamrt64.zip.<sha>`).  All three contain `steamrt64/steam`; take the
# first that exists rather than pinning one spelling.
BOOT_LINE=""
for pat in '^steam_steamrt_ubuntu12[.]zip[.]' '^steam_steamrt_steamrt64[.]zip[.]' '^steam_steamrt64[.]zip[.]'; do
  BOOT_LINE="$(awk -F'\t' -v p="$pat" '$2 ~ p {print; exit}' "$D/packages.txt")"
  [ -n "$BOOT_LINE" ] && break
done
[ -n "$BOOT_LINE" ] || { echo "fetch_steam: no steam_steamrt_ubuntu12.zip in manifest" >&2; exit 2; }
B_FILE="$(printf '%s' "$BOOT_LINE" | cut -f2)"
B_SIZE="$(printf '%s' "$BOOT_LINE" | cut -f3)"
B_SHA="$(printf '%s' "$BOOT_LINE" | cut -f4)"

get "$MANIFEST_BASE/$B_FILE" "$D/$B_FILE" || exit 2
echo "$B_SHA  $D/$B_FILE" | sha256sum -c --quiet - || {
  echo "fetch_steam: SHA256 MISMATCH on $B_FILE (manifest $B_SIZE bytes)" >&2
  exit 2
}
rm -rf "$D/boot" && mkdir -p "$D/boot"
( cd "$D/boot" && unzip -q -o "../$B_FILE" ) || exit 2
[ -f "$D/boot/steamrt64/steam" ] || { echo "fetch_steam: bootstrapper not in $B_FILE" >&2; exit 2; }
echo "fetch_steam: bootstrapper $B_FILE ($B_SIZE bytes, sha256 OK) -> $D/boot/steamrt64/steam"

# --- optional: the whole client, so the guest does not have to download ------
if [ "$WANT_CLIENT" = 1 ]; then
  OUT="$D/install"
  mkdir -p "$OUT"
  while IFS=$'\t' read -r blk f sz sha; do
    [ -n "$f" ] || continue
    case "$f" in *.zip) ;; *) continue ;; esac
    get "$MANIFEST_BASE/$f" "$D/$f" || exit 2
    echo "$sha  $D/$f" | sha256sum -c --quiet - || {
      echo "fetch_steam: SHA256 MISMATCH on $f" >&2
      exit 2
    }
    ( cd "$OUT" && unzip -q -o "../$f" ) || { echo "fetch_steam: unzip $f failed" >&2; exit 2; }
    echo "fetch_steam: staged $blk ($f)"
  done < "$D/packages.txt"
  echo "fetch_steam: full install tree at $OUT ($(du -sh "$OUT" | cut -f1))"
fi
