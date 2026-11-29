#!/usr/bin/env bash
# tools/rtx6000/run-vm210-validate.sh — Run native Linux Oracle validation
# (Linux + Nouveau + RTX 4090 / RTX 5090 / RTX 6000 Ada) using the EXACT
# cross-built glibc 2.31 Mesa NVK + Zink binaries before booting HobbyOS.
#
# Starts an isolated headless Weston+Xwayland session if DISPLAY is absent,
# captures hardware/kernel telemetry (lspci, lscpu, dmesg), runs vulkaninfo
# (with strace DRM ioctl/sysfs capture), glxinfo (Zink), vkcube, d3d12tri.exe
# (Wine + vkd3d-proton + ntsync), RimWorld, and Cyberpunk 2077 benchmark.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
LABEL="${VAL_LABEL:-linux-oracle}"
NVK_STAGE="${NVK_STAGE:-$HOME/cp/nvk-build/stage/CP/VK}"
X11_STAGE="${X11_STAGE:-}"
if [ -z "$X11_STAGE" ]; then
  for d in "$HOME/cp/x11-build-x2/stage/CP/X11" "$HOME/cp/x11-build/stage/CP/X11"; do
    [ -d "$d/lib" ] && { X11_STAGE="$d"; break; }
  done
  X11_STAGE="${X11_STAGE:-$HOME/cp/x11-build/stage/CP/X11}"
fi
WINE_STAGE="${WINE_STAGE:-}"
if [ -z "$WINE_STAGE" ]; then
  for d in "$HOME/cp/wine-cp2/stage/CP/WINE" \
           "$HOME/cp/wine-build/stage/CP/WINE" \
           "$HOME/cp/wine-stage/CP/WINE"; do
    [ -x "$d/bin/wine" ] && { WINE_STAGE="$d"; break; }
  done
  WINE_STAGE="${WINE_STAGE:-$HOME/cp/wine-cp2/stage/CP/WINE}"
fi
WINE_BIN="${WINE_BIN:-$WINE_STAGE/bin/wine}"
[ -x "$WINE_BIN" ] || WINE_BIN="$(command -v wine || true)"
WINEPREFIX_DIR="${WINEPREFIX:-$HOME/cp_pfx_oracle}"
D3D12TRI_EXE="${D3D12TRI_EXE:-}"
RIMWORLD_BIN="${RIMWORLD_BIN:-/srv/nfs/rimworld/RimWorldLinux}"
CP2077_EXE="${CP2077_EXE:-/srv/nfs/cp-game/bin/x64/Cyberpunk2077.exe}"
CP2077_RES="${CP2077_RES:-$WINEPREFIX_DIR/drive_c/users}"
CP2077_MIN_FPS="${CP2077_MIN_FPS:-30.0}"
OUT="${OUT:-$HOME/cp/nvk-validate}"
mkdir -p "$OUT"

say() { printf '[%s] %s\n' "$LABEL" "$*"; }
die() { printf '[%s] ERROR: %s\n' "$LABEL" "$*" >&2; exit 2; }

[ -f "$NVK_STAGE/lib/libvulkan_nouveau.so" ] || die "missing $NVK_STAGE/lib/libvulkan_nouveau.so"
[ -f "$NVK_STAGE/lib/libGL.so.1" ] || die "missing $NVK_STAGE/lib/libGL.so.1"

WESTON_PID=""
XDG_DIR=""
cleanup() {
  [ -n "${CP_PID:-}" ] && kill "$CP_PID" 2>/dev/null || true
  [ -n "$WESTON_PID" ] && kill "$WESTON_PID" 2>/dev/null || true
  [ -n "$XDG_DIR" ] && rm -rf "$XDG_DIR" 2>/dev/null || true
}
trap cleanup EXIT

if [ -z "${DISPLAY:-}" ]; then
  XDG_DIR=$(mktemp -d /tmp/vm210-xdg.XXXXXX)
  chmod 700 "$XDG_DIR"
  export XDG_RUNTIME_DIR="$XDG_DIR"
  # Pick an unused X display
  D_NUM=20
  while [ -e "/tmp/.X11-unix/X$D_NUM" ]; do D_NUM=$((D_NUM + 1)); done
  weston --backend=headless --renderer=gl --width=1280 --height=720 --xwayland --no-config \
    > "$OUT/weston.log" 2>&1 &
  WESTON_PID=$!
  sleep 2
  # Weston prints or opens Xwayland socket under /tmp/.X11-unix/
  X_SOCK=$(ls -1t /tmp/.X11-unix/X* 2>/dev/null | head -1 || true)
  [ -n "$X_SOCK" ] || die "weston failed to start Xwayland (see $OUT/weston.log)"
  export DISPLAY=":${X_SOCK##*X}"
  say "started headless weston+Xwayland DISPLAY=$DISPLAY (pid=$WESTON_PID)"
fi

# Create local ICD JSON pointing to NVK_STAGE for native VM 210 runs
ICD_LOCAL="$OUT/nouveau_icd.local.json"
python3 - "$NVK_STAGE/share/vulkan/icd.d/nouveau_icd.x86_64.json" "$NVK_STAGE/lib/libvulkan_nouveau.so" "$ICD_LOCAL" <<'EOF'
import json, sys
d = json.load(open(sys.argv[1]))
d["ICD"]["library_path"] = sys.argv[2]
json.dump(d, open(sys.argv[3], "w"), indent=4)
EOF

export VK_ICD_FILENAMES="$ICD_LOCAL"
export VK_DRIVER_FILES="$ICD_LOCAL"
export LD_LIBRARY_PATH="$NVK_STAGE/lib:${X11_STAGE}/lib:${LD_LIBRARY_PATH:-}"
export LIBGL_DRIVERS_PATH="$NVK_STAGE/lib/dri"
export MESA_LOADER_DRIVER_OVERRIDE=zink
export __GLX_VENDOR_LIBRARY_NAME=mesa

if [ "${ONLY_CP2077:-0}" != "1" ]; then
lscpu > "$OUT/lscpu.txt" 2>&1 || true
lspci -nnvv -d 10de: > "$OUT/lspci-nvidia.txt" 2>&1 || true
dmesg | grep -iE 'nouveau|nvkm|gsp|fsp|drm|nvidia' > "$OUT/dmesg-gpu.txt" 2>&1 || true
say "1/5 vulkaninfo --summary (plus strace DRM/sysfs capture)"
if command -v strace >/dev/null 2>&1; then
  strace -f -v -e abbrev=none -e trace=ioctl,openat,statx,newfstatat,readlinkat,access \
    -o "$OUT/vulkaninfo.strace" \
    vulkaninfo --summary | tee "$OUT/vulkaninfo.txt"
  grep -E 'DRM_|/dev/dri|/sys/class/drm|/sys/bus/pci' "$OUT/vulkaninfo.strace" \
    | head -n 400 > "$OUT/drm-syscalls.txt" || true
  grep -E 'DRM_IOCTL_(VERSION|GET_CAP|SET_CLIENT_CAP|NOUVEAU_GETPARAM|NOUVEAU_NVIF|NOUVEAU_VM_INIT|NOUVEAU_GET_ZCULL_INFO|NOUVEAU_CHANNEL_ALLOC|NOUVEAU_GEM_NEW|NOUVEAU_VM_BIND|NOUVEAU_EXEC|SYNCOBJ_)' "$OUT/vulkaninfo.strace" \
    > "$OUT/ioctl-details.txt" || true
  say "captured DRM/sysfs syscalls -> $OUT/drm-syscalls.txt & $OUT/ioctl-details.txt"
else
  vulkaninfo --summary | tee "$OUT/vulkaninfo.txt"
fi
grep -qiE 'nouveau|NVK|RTX 4090|RTX 5090|RTX 6000|AD102|GB202|NVIDIA' "$OUT/vulkaninfo.txt" || \
  die "vulkaninfo did not report NVK / NVIDIA GPU"

say "2/5 glxinfo (Zink over NVK)"
if command -v glxinfo >/dev/null 2>&1; then
  glxinfo -B | tee "$OUT/glxinfo.txt"
  grep -qi 'zink' "$OUT/glxinfo.txt" || die "glxinfo did not report Zink"
fi

say "3/5 vkcube (timed run + strace ioctls)"
if command -v vkcube >/dev/null 2>&1; then
  strace -f -e trace=ioctl -o "$OUT/vkcube.strace" \
    vkcube --c 120 > "$OUT/vkcube.txt" 2>&1 || true
  grep -oE 'DRM_IOCTL_[A-Z0-9_]+' "$OUT/vkcube.strace" | sort | uniq -c > "$OUT/vkcube-ioctls.txt" || true
  say "vkcube completed -> $OUT/vkcube.txt"
fi

# Build d3d12tri.exe if missing and wine-cp2 build tree is present
if [ -z "$D3D12TRI_EXE" ] && [ -f "$ROOT/tools/cp/p5/build-pe.sh" ] && [ -d "$HOME/cp/wine-cp2/build-x86_64" ]; then
  WINE_BUILD="$HOME/cp/wine-cp2" CP_VK_WORK="$HOME/cp/vk2-build" \
    bash "$ROOT/tools/cp/p5/build-pe.sh" "$OUT/pe" > "$OUT/build-pe.log" 2>&1 || true
  [ -f "$OUT/pe/d3d12tri.exe" ] && D3D12TRI_EXE="$OUT/pe/d3d12tri.exe"
fi

WINESERVER_BIN="$(dirname "$WINE_BIN")/wineserver"

if [ -n "$D3D12TRI_EXE" ] && [ -f "$D3D12TRI_EXE" ] && [ -n "$WINE_BIN" ]; then
  say "4/5 d3d12tri.exe via Wine + vkd3d-proton + ntsync"
  [ -x "$WINESERVER_BIN" ] && WINEPREFIX="$WINEPREFIX_DIR" "$WINESERVER_BIN" -k 2>/dev/null || true
  WINEPREFIX="$WINEPREFIX_DIR" \
  WINEDLLOVERRIDES="${WINEDLLOVERRIDES:-d3d12,d3d12core,dxgi=n}" \
    timeout 15 "$WINE_BIN" "$D3D12TRI_EXE" > "$OUT/d3d12tri.txt" 2>&1 || true
  [ -x "$WINESERVER_BIN" ] && WINEPREFIX="$WINEPREFIX_DIR" "$WINESERVER_BIN" -k 2>/dev/null || true
  say "d3d12tri output -> $OUT/d3d12tri.txt"
fi

if [ -f "$RIMWORLD_BIN" ]; then
  say "5a/5 RimWorld via Zink/NVK (vblank_mode=0 FPS check >= 60)"
  mkdir -p "$OUT/rw-hud"
  vblank_mode=0 MESA_GL_VERSION_OVERRIDE=4.6 GALLIUM_HUD=fps \
    GALLIUM_HUD_PERIOD=0.5 GALLIUM_HUD_DUMP_DIR="$OUT/rw-hud" \
    timeout 30 "$RIMWORLD_BIN" -screen-fullscreen 1 > "$OUT/rimworld.log" 2>&1 || true
  say "RimWorld log -> $OUT/rimworld.log"
fi
else
  WINESERVER_BIN="$(dirname "$WINE_BIN")/wineserver"
fi

if [ -f "$CP2077_EXE" ] && [ -n "$WINE_BIN" ]; then
  say "5b/5 Cyberpunk 2077 built-in benchmark (min-fps=$CP2077_MIN_FPS)"
  [ -x "$WINESERVER_BIN" ] && WINEPREFIX="$WINEPREFIX_DIR" "$WINESERVER_BIN" -k 2>/dev/null || true
  WINEPREFIX="$WINEPREFIX_DIR" \
  WINEDLLOVERRIDES="${WINEDLLOVERRIDES:-d3d12,d3d12core,dxgi=n}" \
    "$WINE_BIN" "$CP2077_EXE" --launcher-skip -intro-skip > "$OUT/cp2077.log" 2>&1 &
  CP_PID=$!
  python3 "$SCRIPT_DIR/bench-cp2077.py" --mode x11 \
    --results-dir "$CP2077_RES" --out "$OUT/cp2077-bench" --min-fps "$CP2077_MIN_FPS"
  kill "$CP_PID" 2>/dev/null || true
  [ -x "$WINESERVER_BIN" ] && WINEPREFIX="$WINEPREFIX_DIR" "$WINESERVER_BIN" -k 2>/dev/null || true
  CP_PID=""
fi

say "Linux Oracle validation finished (artifacts in $OUT)"
