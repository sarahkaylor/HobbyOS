#!/usr/bin/env bash
# tools/mesa/nvk/stage-nvk-pkg.sh — stage built Mesa 26.2.6 NVK ICD
# (libvulkan_nouveau.so + hobbyos_nouveau_icd.json) into $OBJ_DIR/mesa-nvk/
# for tools/pkg/build.py (hobbyos-mesa-nvk.toml), without committing binaries
# to git.
#
# Usage:
#   bash tools/mesa/nvk/stage-nvk-pkg.sh --from-stage <nvk-stage/CP/VK> [--out-dir DIR]
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$HERE/../../.." && pwd)"
FROM_STAGE="${NVK_STAGE_VK:-$HOME/cp/nvk-build/stage/CP/VK}"
OUT_DIR="$REPO_ROOT/obj/intel/mesa-nvk"

while [ $# -gt 0 ]; do
  case "$1" in
    --from-stage)
      [ $# -ge 2 ] || { echo "stage-nvk-pkg: --from-stage requires a dir" >&2; exit 2; }
      FROM_STAGE="$2"; shift 2 ;;
    --out-dir)
      [ $# -ge 2 ] || { echo "stage-nvk-pkg: --out-dir requires a dir" >&2; exit 2; }
      OUT_DIR="$2"; shift 2 ;;
    -h|--help)
      sed -n '2,8p' "$0" | sed 's/^# \{0,1\}//'
      exit 0
      ;;
    *) echo "stage-nvk-pkg: unknown option: $1" >&2; exit 2 ;;
  esac
done

SRC_SO="$FROM_STAGE/lib/libvulkan_nouveau.so"
SRC_JSON=""
for j in \
    "$FROM_STAGE/share/vulkan/icd.d/nouveau_icd.x86_64.json" \
    "$FROM_STAGE/share/vulkan/icd.d/nouveau_icd.json" \
    "$FROM_STAGE/share/vulkan/icd.d/hobbyos_nouveau_icd.json"; do
  if [ -f "$j" ]; then
    SRC_JSON="$j"
    break
  fi
done

[ -f "$SRC_SO" ] || { echo "stage-nvk-pkg: missing $SRC_SO" >&2; exit 1; }
[ -n "$SRC_JSON" ] || { echo "stage-nvk-pkg: missing nouveau_icd JSON under $FROM_STAGE/share/vulkan/icd.d/" >&2; exit 1; }

mkdir -p "$OUT_DIR"
cp -fL "$SRC_SO" "$OUT_DIR/libvulkan_nouveau.so"
chmod 0755 "$OUT_DIR/libvulkan_nouveau.so"

python3 - "$SRC_JSON" "$OUT_DIR/hobbyos_nouveau_icd.json" <<'PY'
import json, sys
src_p, dst_p = sys.argv[1], sys.argv[2]
d = json.load(open(src_p, "r", encoding="utf-8"))
d["ICD"]["library_path"] = "/usr/local/lib/hobbyos-vulkan/libvulkan_nouveau.so"
with open(dst_p, "w", encoding="utf-8") as f:
    json.dump(d, f, indent=4)
    f.write("\n")
PY
chmod 0644 "$OUT_DIR/hobbyos_nouveau_icd.json"

# Gate binary hygiene (same invariants as tools/mesa/nvk/build.sh do_audit)
SO="$OUT_DIR/libvulkan_nouveau.so"
if command -v readelf >/dev/null 2>&1; then
  bad_glibc="$(readelf -V "$SO" 2>/dev/null \
    | grep -oE 'GLIBC_[0-9]+\.[0-9]+' | sort -u \
    | awk -F_ '{split($2,a,"."); if (a[1]*1000+a[2] > 2031) print $0}')"
  if [ -n "$bad_glibc" ]; then
    echo "stage-nvk-pkg: FATAL GLIBC > 2.31 in $SO: $bad_glibc" >&2
    exit 1
  fi
  if readelf --dyn-syms -W "$SO" | grep -E 'GLIBCXX_|CXXABI_' >/dev/null; then
    echo "stage-nvk-pkg: FATAL libstdc++ C++ ABI symbol leaked in $SO" >&2
    exit 1
  fi
  if readelf -dW "$SO" | grep -E 'NEEDED.*(libdrm|libelf|libstdc\+\+|libc\+\+|libXxf86vm|libLLVM)' >/dev/null; then
    echo "stage-nvk-pkg: FATAL forbidden DT_NEEDED in $SO" >&2
    exit 1
  fi
  if readelf -dW "$SO" | grep 'RPATH.*/home/' >/dev/null; then
    echo "stage-nvk-pkg: FATAL build-host RPATH leaked in $SO" >&2
    exit 1
  fi
  tls_hex="$(readelf -lW "$SO" | awk '$1 == "TLS" { print $6; exit }')"
  if [ -n "$tls_hex" ] && [ $((tls_hex)) -gt 1664 ]; then
    echo "stage-nvk-pkg: FATAL PT_TLS $((tls_hex)) > 1664 in $SO" >&2
    exit 1
  fi
  if ! readelf -dW "$SO" | grep 'NODELETE' >/dev/null; then
    echo "stage-nvk-pkg: FATAL missing DF_1_NODELETE in $SO" >&2
    exit 1
  fi
fi
if command -v nm >/dev/null 2>&1; then
  nm -D --defined-only "$SO" | grep 'vk_icdGetInstanceProcAddr' >/dev/null || {
    echo "stage-nvk-pkg: FATAL missing vk_icdGetInstanceProcAddr export in $SO" >&2
    exit 1
  }
fi

echo "stage-nvk-pkg: staged $SO ($(stat -c '%s' "$SO") B) + $OUT_DIR/hobbyos_nouveau_icd.json"
