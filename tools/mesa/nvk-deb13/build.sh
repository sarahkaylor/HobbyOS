#!/usr/bin/env bash
# tools/mesa/nvk-deb13/build.sh -- Build Mesa NVK (Vulkan 1.4 + Rust NAK),
# Venus (VirtIO Vulkan), and Zink (OpenGL 4.6 + EGL + GBM + GLX DRI3) natively
# against Debian 13 (Trixie, glibc 2.41) with X11 DRI3 WSI enabled
# (VK_KHR_xcb_surface, VK_KHR_xlib_surface, EGL_KHR_platform_x11).
#
# Designed to run on a Debian 13 x86_64 builder (e.g. 192.168.0.60) and stage
# two drop-in outputs for tools/chrome/mk_debian13_rootfs.sh:
#   1. $MESA_STAGE/nvk-icd/                 (--nvk-icd-dir drop-in for Vulkan ICDs)
#   2. $MESA_STAGE/mesa-deb13-overlay.tar.zst (full /usr/local NVK+Venus+Zink+EGL+GBM+GLX)
#
# Usage:
#   bash tools/mesa/nvk-deb13/build.sh [deps|source|patch|configure|build|stage|audit|all]
#
# Env:
#   MESA_APT_VER  Debian source version (default: 25.0.7-2+deb13u1)
#   MESA_WORK     build workspace (default: $HOME/mesa-deb13-build)
#   MESA_STAGE    staging output dir (default: /var/tmp/hobbyos-mesa-deb13)
#   MESA_SRC      optional pre-unpacked Mesa source dir
#   JOBS          parallel ninja jobs (default: $(nproc))
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
STEP="${1:-all}"
MESA_APT_VER="${MESA_APT_VER:-25.0.7-2+deb13u1}"
MESA_UPSTREAM_VER="${MESA_APT_VER%%-*}"
WORK="${MESA_WORK:-$HOME/mesa-deb13-build}"
STAGE="${MESA_STAGE:-/var/tmp/hobbyos-mesa-deb13}"
SRC="${MESA_SRC:-$WORK/src/mesa-$MESA_UPSTREAM_VER}"
BUILD_DIR="$WORK/build"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 8)}"
PREFIX="/usr/local"
LIBDIR="lib/x86_64-linux-gnu"

say() { printf '[mesa-deb13] %s\n' "$*"; }
die() { printf '[mesa-deb13] ERROR: %s\n' "$*" >&2; exit 2; }

do_deps() {
  say "installing Debian 13 build dependencies for mesa=$MESA_APT_VER"
  sudo DEBIAN_FRONTEND=noninteractive apt-get update -qq
  sudo DEBIAN_FRONTEND=noninteractive apt-get build-dep -y -qq "mesa=$MESA_APT_VER"
  sudo DEBIAN_FRONTEND=noninteractive apt-get install -y -qq zstd binutils
}

do_source() {
  if [ -d "$SRC/src/nouveau/vulkan" ]; then
    say "source already present at $SRC"
    return 0
  fi
  mkdir -p "$WORK/src"
  say "fetching Debian 13 source mesa=$MESA_APT_VER into $WORK/src"
  (cd "$WORK/src" && apt-get source -qq "mesa=$MESA_APT_VER")
  [ -d "$SRC/src/nouveau/vulkan" ] || die "expected unpacked source at $SRC"
}

do_patch() {
  do_source
  python3 "$ROOT/tools/mesa/nvk-deb13/patch_mesa_deb13.py" --src "$SRC"
}

do_configure() {
  do_patch
  for t in meson ninja gcc g++ rustc bindgen pkg-config; do
    command -v "$t" >/dev/null || die "missing build tool '$t' (run: $0 deps)"
  done

  export MESON_PACKAGE_CACHE_DIR="${MESON_PACKAGE_CACHE_DIR:-/usr/share/cargo/registry/}"
  [ -d "$MESON_PACKAGE_CACHE_DIR" ] || die "missing Debian cargo registry at $MESON_PACKAGE_CACHE_DIR (run: $0 deps)"

  # Rewrite Mesa's Rust crate wraps (same as Debian mesa debian/rules) so Meson
  # consumes the pre-installed Debian /usr/share/cargo/registry crates offline.
  if [ ! -f "$SRC/subprojects/.hb-rewrite" ]; then
    for crate in paste proc-macro2 quote syn unicode-ident; do
      local match
      match="$(ls -d "$MESON_PACKAGE_CACHE_DIR/${crate}-"* 2>/dev/null | head -1 || true)"
      [ -n "$match" ] || die "missing Rust crate '$crate' in $MESON_PACKAGE_CACHE_DIR"
      local crate_namever
      crate_namever="$(basename "$match")"
      sed -e '/^source/d' -e "s,${crate}-.*,${crate_namever}," -i "$SRC/subprojects/${crate}.wrap"
    done
    touch "$SRC/subprojects/.hb-rewrite"
  fi

  rm -rf "$BUILD_DIR"
  mkdir -p "$WORK"
  say "configuring Mesa $MESA_UPSTREAM_VER (NVK + Venus + Zink + EGL + GBM + GLX DRI3, X11 WSI)"
  local rpath="-Wl,-z,nodelete -Wl,-rpath,\$ORIGIN:/usr/local/lib/x86_64-linux-gnu"
  meson setup "$BUILD_DIR" "$SRC" \
    --prefix="$PREFIX" \
    --libdir="$LIBDIR" \
    --buildtype=release \
    --wrap-mode=nodownload \
    -Db_ndebug=true \
    -Dplatforms=x11 \
    -Dvulkan-drivers=nouveau,virtio \
    -Dgallium-drivers=zink,llvmpipe \
    -Dvulkan-layers=device-select \
    -Dopengl=true \
    -Dgles1=disabled \
    -Dgles2=enabled \
    -Degl=enabled \
    -Dgbm=enabled \
    -Dglx=dri \
    -Dglx-direct=true \
    -Dglvnd=enabled \
    -Dllvm=enabled \
    -Dshared-llvm=enabled \
    -Dgallium-va=disabled \
    -Dgallium-vdpau=disabled \
    -Dgallium-opencl=disabled \
    -Dgallium-rusticl=false \
    -Dgallium-xa=disabled \
    -Dgallium-nine=false \
    -Dvideo-codecs= \
    -Dvalgrind=disabled \
    -Dlibunwind=disabled \
    -Dlmsensors=disabled \
    -Dbuild-tests=false \
    -Dc_link_args="$rpath" \
    -Dcpp_link_args="$rpath" \
    > "$WORK/configure.log" 2>&1 || {
      tail -50 "$WORK/configure.log"
      die "meson setup failed (see $WORK/configure.log)"
    }
  say "configure ok"
}

do_build() {
  [ -f "$BUILD_DIR/build.ninja" ] || die "not configured (run: $0 configure)"
  say "building Mesa NVK + Venus + Zink (-j$JOBS, log $WORK/build.log)"
  ninja -C "$BUILD_DIR" -j"$JOBS" > "$WORK/build.log" 2>&1 || {
    grep -E 'error(:|\[)|undefined reference' "$WORK/build.log" | head -40
    tail -30 "$WORK/build.log"
    die "ninja build failed (see $WORK/build.log)"
  }
  say "build ok"
}

do_stage() {
  [ -f "$BUILD_DIR/build.ninja" ] || die "not built (run: $0 build)"
  rm -rf "$STAGE"
  mkdir -p "$STAGE/overlay" "$STAGE/nvk-icd"

  DESTDIR="$STAGE/overlay" meson install -C "$BUILD_DIR" --no-rebuild --skip-subprojects \
    > "$WORK/install.log" 2>&1 || {
      tail -30 "$WORK/install.log"
      die "meson install failed"
    }

  local OLIB="$STAGE/overlay$PREFIX/$LIBDIR"
  local OICD="$STAGE/overlay$PREFIX/share/vulkan/icd.d"
  local OVULK="$STAGE/overlay$PREFIX/lib/hobbyos-vulkan"
  mkdir -p "$OVULK" "$OICD" \
           "$STAGE/overlay/etc/ld.so.conf.d" \
           "$STAGE/overlay$PREFIX/share/glvnd/egl_vendor.d"

  # Strip debug info to keep ext2 rootfs compact
  find "$OLIB" -name '*.so*' -type f -exec strip --strip-debug {} + 2>/dev/null || true

  # Populate both:
  #   (a) $STAGE/nvk-icd/  (exact --nvk-icd-dir contract for mk_debian13_rootfs.sh)
  #   (b) $STAGE/overlay/usr/local/lib/hobbyos-vulkan/ + icd.d/ (overlay tarball)
  for drv in nouveau virtio; do
    local so="$OLIB/libvulkan_${drv}.so"
    [ -f "$so" ] || die "missing $so after install"
    cp -f "$so" "$OVULK/libvulkan_${drv}.so"
    cp -f "$so" "$STAGE/nvk-icd/libvulkan_${drv}.so"

    local raw_json
    raw_json="$(ls "$OICD/${drv}_icd"*.json 2>/dev/null | head -1 || true)"
    [ -n "$raw_json" ] || die "missing ${drv}_icd JSON in $OICD"
    local dst_json="$OICD/${drv}_icd.x86_64.json"
    if [ "$raw_json" != "$dst_json" ]; then
      mv -f "$raw_json" "$dst_json"
    fi
    python3 - "$dst_json" "/usr/local/lib/hobbyos-vulkan/libvulkan_${drv}.so" <<'PY'
import json, sys
p, lib = sys.argv[1], sys.argv[2]
d = json.load(open(p, "r", encoding="utf-8"))
d["ICD"]["library_path"] = lib
with open(p, "w", encoding="utf-8") as f:
    json.dump(d, f, indent=4)
    f.write("\n")
PY
    cp -f "$dst_json" "$STAGE/nvk-icd/${drv}_icd.x86_64.json"
  done

  # Prefer HobbyOS /usr/local Mesa in dynamic linker & GLVND EGL vendor search
  printf '/usr/local/lib/x86_64-linux-gnu\n' > "$STAGE/overlay/etc/ld.so.conf.d/00-hobbyos-mesa.conf"
  cat > "$STAGE/overlay$PREFIX/share/glvnd/egl_vendor.d/40_hobbyos_mesa.json" <<'EOF'
{
    "file_format_version" : "1.0.0",
    "ICD" : {
        "library_path" : "/usr/local/lib/x86_64-linux-gnu/libEGL_mesa.so.0"
    }
}
EOF

  # Pack reproducible drop-in tarball + checksums
  tar --sort=name --numeric-owner -C "$STAGE/overlay" -cf - . \
    | zstd -q -T0 -9 -o "$STAGE/mesa-deb13-overlay.tar.zst"
  (
    cd "$STAGE"
    sha256sum mesa-deb13-overlay.tar.zst nvk-icd/* > mesa-deb13.sha256
  )
  say "staged drop-ins into $STAGE (nvk-icd/ + mesa-deb13-overlay.tar.zst)"
}

audit_so() {
  local so="$1"
  local need_dri3="${2:-1}"
  local base
  base="$(basename "$so")"
  local bad=0

  echo "=== AUDIT $base ===" | tee -a "$WORK/audit.txt"
  readelf -dW "$so" | grep -E 'NEEDED|RPATH|RUNPATH|FLAGS_1' | tee -a "$WORK/audit.txt"

  # 1. glibc <= 2.41
  local maxv
  maxv="$(readelf --dyn-syms -W "$so" | sed -n 's/.*@GLIBC_\([0-9.]*\).*/\1/p' | sort -V | tail -1 || true)"
  maxv="${maxv:-0.0}"
  echo "  max GLIBC_ symbol: $maxv" | tee -a "$WORK/audit.txt"
  if [ "$(printf '%s\n2.41\n' "$maxv" | sort -V | tail -1)" != "2.41" ]; then
    say "FAIL $base: GLIBC_$maxv > 2.41"
    bad=1
  fi

  # 2. PT_TLS <= 1664
  local tls_hex tls_dec
  tls_hex="$(readelf -lW "$so" | awk '$1 == "TLS" { print $6; exit }')"
  if [ -n "$tls_hex" ]; then
    tls_dec=$((tls_hex))
    echo "  PT_TLS MemSiz: $tls_dec bytes (limit 1664)" | tee -a "$WORK/audit.txt"
    if [ "$tls_dec" -gt 1664 ]; then
      say "FAIL $base: PT_TLS $tls_dec > 1664"
      bad=1
    fi
  else
    echo "  PT_TLS MemSiz: 0 bytes" | tee -a "$WORK/audit.txt"
  fi

  # 3. DF_1_NODELETE
  local dyn_info
  dyn_info="$(readelf -dW "$so")"
  if ! grep -q 'NODELETE' <<< "$dyn_info"; then
    say "FAIL $base: missing DF_1_NODELETE (-Wl,-z,nodelete)"
    bad=1
  fi

  # 4. No build-host /home RPATH/RUNPATH leak
  if grep -E 'RPATH|RUNPATH' <<< "$dyn_info" | grep -q '/home/'; then
    say "FAIL $base: build-host /home RPATH leaked"
    bad=1
  fi

  # 5. DRI3 X11 WSI links
  if [ "$need_dri3" = "1" ]; then
    for dep in libxcb-dri3.so.0 libxcb-present.so.0; do
      if ! grep -q "NEEDED.*\[$dep\]" <<< "$dyn_info"; then
        say "FAIL $base: missing DT_NEEDED $dep (X11 DRI3 WSI disabled?)"
        bad=1
      fi
    done
  fi

  return "$bad"
}

do_audit() {
  local OLIB="$STAGE/overlay$PREFIX/$LIBDIR"
  local OVULK="$STAGE/nvk-icd"
  : > "$WORK/audit.txt"
  local bad=0

  [ -f "$OVULK/libvulkan_nouveau.so" ] || die "missing $OVULK/libvulkan_nouveau.so"
  [ -f "$OVULK/libvulkan_virtio.so" ]  || die "missing $OVULK/libvulkan_virtio.so"
  [ -f "$OLIB/libEGL_mesa.so.0" ]      || die "missing $OLIB/libEGL_mesa.so.0"
  [ -f "$OLIB/libGLX_mesa.so.0" ]      || die "missing $OLIB/libGLX_mesa.so.0"
  [ -f "$OLIB/libgbm.so.1" ]           || die "missing $OLIB/libgbm.so.1"

  audit_so "$OVULK/libvulkan_nouveau.so" 1 || bad=1
  audit_so "$OVULK/libvulkan_virtio.so"  1 || bad=1
  audit_so "$OLIB/libEGL_mesa.so.0"      1 || bad=1
  audit_so "$OLIB/libGLX_mesa.so.0"      1 || bad=1
  audit_so "$OLIB/libgbm.so.1"           0 || bad=1
  for g in "$OLIB"/libgallium-*.so; do
    [ -f "$g" ] && { audit_so "$g" 1 || bad=1; }
  done

  # Verify required Vulkan & EGL X11 WSI extensions are present (avoid pipefail SIGPIPE)
  for vk in "$OVULK/libvulkan_nouveau.so" "$OVULK/libvulkan_virtio.so"; do
    local syms
    syms="$(nm -D --defined-only "$vk")"
    grep -q 'vk_icdGetInstanceProcAddr' <<< "$syms" || {
      say "FAIL $(basename "$vk"): missing vk_icdGetInstanceProcAddr"; bad=1;
    }
    for ext in VK_KHR_xcb_surface VK_KHR_xlib_surface; do
      grep -aFq "$ext" "$vk" || {
        say "FAIL $(basename "$vk"): missing $ext"; bad=1;
      }
    done
  done

  grep -aFq 'EGL_KHR_platform_x11' "$OLIB/libEGL_mesa.so.0" || {
    say "FAIL libEGL_mesa.so.0: missing EGL_KHR_platform_x11"; bad=1;
  }

  # Verify ICD JSONs parse cleanly and point to /usr/local/lib/hobbyos-vulkan/
  for j in "$OVULK/nouveau_icd.x86_64.json" "$OVULK/virtio_icd.x86_64.json"; do
    python3 - "$j" <<'PY' || bad=1
import json, sys
d = json.load(open(sys.argv[1]))
p = d["ICD"]["library_path"]
assert p.startswith("/usr/local/lib/hobbyos-vulkan/libvulkan_"), f"bad path {p}"
print(f"  ICD JSON ok: {sys.argv[1]} -> {p}")
PY
  done

  [ "$bad" -eq 0 ] || die "audit FAILED (see $WORK/audit.txt)"
  say "ALL AUDITS PASSED (glibc <= 2.41, PT_TLS <= 1664, NODELETE, X11 DRI3/Present WSI, VK_KHR_xcb/xlib_surface, EGL_KHR_platform_x11)"
}

case "$STEP" in
  deps)      do_deps ;;
  source)    do_source ;;
  patch)     do_patch ;;
  configure) do_configure ;;
  build)     do_build ;;
  stage)     do_stage ;;
  audit)     do_audit ;;
  all)       do_configure; do_build; do_stage; do_audit ;;
  *)         die "unknown step '$STEP'" ;;
esac
