#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
WWW_DIR="$(cd "$SCRIPT_DIR/../www" && pwd)"

CLANG=""
for c in /opt/homebrew/opt/llvm/bin/clang "$(command -v clang 2>/dev/null || true)"; do
  if [ -n "$c" ] && [ -x "$c" ]; then
    if echo 'int f(void){return 1;}' | "$c" -x c --target=wasm32 -msimd128 -nostdlib -Wl,--no-entry -o /tmp/.wasm_probe.wasm - 2>/dev/null; then
      rm -f /tmp/.wasm_probe.wasm
      CLANG="$c"
      break
    fi
  fi
done

if [ -z "$CLANG" ]; then
  echo "ERROR: clang with --target=wasm32 -msimd128 and wasm-ld not found" >&2
  exit 1
fi

EXPORTS=(
  -Wl,--export=hbrdp_alloc
  -Wl,--export=hbrdp_free
  -Wl,--export=hbrdp_heap_mark
  -Wl,--export=hbrdp_heap_reset
  -Wl,--export=hbrdp_memcpy_simd
  -Wl,--export=hbrdp_memset_simd
  -Wl,--export=hbrdp_wasm_version
  -Wl,--export=hbrdp_has_simd
  -Wl,--export=hbrdp_parse_header
  -Wl,--export=hbrdp_h264_reset
  -Wl,--export=hbrdp_h264_parse_annexb
  -Wl,--export=hbrdp_h264_has_params
  -Wl,--export=hbrdp_h264_build_avcc
  -Wl,--export=hbrdp_h264_get_codec_string
  -Wl,--export=hbrdp_stats_reset
  -Wl,--export=hbrdp_stats_record
  -Wl,--export=hbrdp_stats_compute
  -Wl,--export=hbrdp_simd_bgra_to_rgba
  -Wl,--export=hbrdp_simd_checksum32
  -Wl,--export=hbrdp_sw_decode
  -Wl,--export=hbrdp_sw_decode_partial
)

"$CLANG" \
  --target=wasm32 \
  -O3 \
  -msimd128 \
  -nostdlib \
  -fvisibility=hidden \
  -Wl,--no-entry \
  -Wl,--initial-memory=4194304 \
  -Wl,--max-memory=67108864 \
  -Wl,--strip-all \
  "${EXPORTS[@]}" \
  -o "$WWW_DIR/decoder.wasm" \
  "$SCRIPT_DIR/hbrdp_wasm.c" \
  "$SCRIPT_DIR/hbrdp_jpeg_simd.c"

cp -f "$SCRIPT_DIR/decoder.js" "$WWW_DIR/decoder.js"

echo "Built $WWW_DIR/decoder.wasm ($(wc -c < "$WWW_DIR/decoder.wasm") bytes)"
