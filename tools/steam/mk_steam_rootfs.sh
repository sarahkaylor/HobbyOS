#!/usr/bin/env bash
# tools/steam/mk_steam_rootfs.sh
#
# Reproducible Debian 13 (Trixie, glibc 2.41) multiarch (amd64 + i386) ext2
# rootfs builder for HobbyOS Steam x86_64 bring-up (Gate S1).
#
# Produces /var/tmp/steam-x64-rootfs/debian13-steam-rootfs.ext2 (14336 MiB by
# default) with all measured Gate S0 runtime dependencies for BOTH ubuntu12_32
# (i386) and steamrt64 (amd64 + pressure-vessel/bwrap), WITHOUT pre-installing
# steam_latest.deb so Gate S1 tests authentic `apt-get install` inside HobbyOS.
#
# Usage:
#   sudo bash tools/steam/mk_steam_rootfs.sh [options]
#
# Options:
#   --out-dir DIR           Output directory (default: /var/tmp/steam-x64-rootfs)
#   --mirror URL            Debian mirror (default: http://deb.debian.org/debian)
#   --size-mb N             Minimum ext2 image size in MiB (default: 14336)
#   --verify-deb PATH       Optional local steam_latest.deb to dry-run verify deps
#   --no-zstd               Skip creating .ext2.zst compressed image
#   --keep-chroot           Preserve temporary chroot staging dir after build
#   -h, --help              Show this help
#
# Outputs (in --out-dir):
#   debian13-steam-rootfs.ext2          HobbyOS RW-compatible ext2 rootfs (e2fsck -fn == 0)
#   debian13-steam-rootfs.ext2.zst      Compressed sparse ext2 image (unless --no-zstd)
#   debian13-steam-manifest.json        Package list, glibc version, ext2 features, SHA-256
#   debian13-steam-rootfs.sha256        SHA-256 checksums

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

OUT_DIR="/var/tmp/steam-x64-rootfs"
MIRROR="http://deb.debian.org/debian"
MIN_SIZE_MB=14336
FREE_HEADROOM_MB=2048
VERIFY_DEB=""
MAKE_ZSTD=1
KEEP_CHROOT=0

usage() {
  sed -n '2,28p' "$0" | sed 's/^# \{0,1\}//'
  exit "${1:-0}"
}

while [ $# -gt 0 ]; do
  case "$1" in
    --out-dir) OUT_DIR="$2"; shift 2 ;;
    --mirror) MIRROR="$2"; shift 2 ;;
    --size-mb) MIN_SIZE_MB="$2"; shift 2 ;;
    --verify-deb) VERIFY_DEB="$2"; shift 2 ;;
    --no-zstd) MAKE_ZSTD=0; shift ;;
    --keep-chroot) KEEP_CHROOT=1; shift ;;
    -h|--help) usage 0 ;;
    *) echo "mk_steam_rootfs: unknown option: $1" >&2; usage 2 ;;
  esac
done

export PATH="/usr/sbin:/sbin:/usr/bin:/bin:$PATH"

if [ "$(id -u)" -ne 0 ]; then
  echo "mk_steam_rootfs: must run as root (e.g. sudo bash $0 ...)" >&2
  exit 1
fi

for cmd in debootstrap mke2fs e2fsck debugfs dumpe2fs chroot sha256sum python3; do
  command -v "$cmd" >/dev/null || {
    echo "mk_steam_rootfs: missing required tool: $cmd" >&2
    exit 1
  }
done

mkdir -p "$OUT_DIR"

CORE_PKGS=(
  dpkg apt gpgv gnupg
  bash dash coreutils findutils sed gawk grep
  tar xz-utils zstd gzip bzip2
  curl wget ca-certificates openssl
  sudo passwd login util-linux procps
  iproute2 dnsutils locales python3 python3-apt
  lsof file xdg-user-dirs pciutils pkexec
)

DESKTOP_SERVICE_PKGS=(
  dbus dbus-x11
  gnome-keyring libsecret-1-0 libsecret-tools
  pulseaudio pulseaudio-utils alsa-utils libasound2-plugins
  dunst libnotify-bin
  xterm zenity x11-utils
  xdg-desktop-portal xdg-desktop-portal-gtk xdg-utils
)

STEAM_AMD64_PKGS=(
  steam-libs
  libc6-i386
  libgl1 libglx-mesa0 libgl1-mesa-dri mesa-vulkan-drivers libvulkan1
  libxau6 libjson-glib-1.0-0 libelf1t64 libcap2 bubblewrap
  libgtk-3-0t64 libnss3 libnspr4 libibus-1.0-5 libudev1 libdrm2 libgbm1 libegl1
  libx11-6 libx11-xcb1 libxcb1 libxcb-dri3-0 libxcb-present0 libxcb-sync1
  libxcomposite1 libxdamage1 libxext6 libxfixes3 libxi6 libxrandr2
  libxrender1 libxtst6 libxshmfence1 libxkbcommon0
  libsdl2-2.0-0 libcurl3-gnutls libatk-bridge2.0-0 libatspi2.0-0 libcups2
  libxss1 libxcursor1 libxinerama1 libxxf86vm1 libxcb-randr0 libxcb-shape0
  libxcb-xfixes0 libxcb-xkb1 libxcb-screensaver0 libxcb-damage0
  libwayland-client0 libwayland-cursor0 libwayland-egl1 libdecor-0-0
  libopengl0 libgles2
  adwaita-icon-theme hicolor-icon-theme shared-mime-info desktop-file-utils
  fontconfig fonts-dejavu fonts-liberation fonts-noto-color-emoji
)

STEAM_I386_PKGS=(
  steam-libs:i386
  libc6:i386
  libstdc++6:i386
  libgl1:i386
  libglx-mesa0:i386
  libgl1-mesa-dri:i386
  libegl1:i386
  libfreetype6:i386
  libfontconfig1:i386
  libgtk-3-0t64:i386
  libdrm2:i386
  libx11-6:i386
  libxext6:i386
  libxrandr2:i386
  libxrender1:i386
  libxi6:i386
  libxfixes3:i386
  libxcomposite1:i386
  libxdamage1:i386
  libxtst6:i386
  libglib2.0-0t64:i386
  libnss3:i386
  libdbus-1-3:i386
  libasound2t64:i386
  libpulse0:i386
  librtmp1:i386
  libvulkan1:i386
  mesa-vulkan-drivers:i386
)

ALL_PKGS=(
  "${CORE_PKGS[@]}"
  "${DESKTOP_SERVICE_PKGS[@]}"
  "${STEAM_AMD64_PKGS[@]}"
  "${STEAM_I386_PKGS[@]}"
)

log() {
  printf '[steam-rootfs] %s\n' "$*"
}

umount_chroot_fs() {
  local root="$1"
  for mp in dev/pts dev proc sys run; do
    if mountpoint -q "$root/$mp" 2>/dev/null; then
      umount -lf "$root/$mp" 2>/dev/null || true
    fi
  done
}

mount_chroot_fs() {
  local root="$1"
  mkdir -p "$root/proc" "$root/sys" "$root/dev" "$root/dev/pts" "$root/run"
  mount -t proc proc "$root/proc"
  mount -t sysfs sysfs "$root/sys"
  mount --bind /dev "$root/dev"
  mount --bind /dev/pts "$root/dev/pts"
}

write_rootfs_configs() {
  local root="$1"

  printf 'hobbyos\n' > "$root/etc/hostname"
  cat > "$root/etc/hosts" <<'EOF'
127.0.0.1	localhost hobbyos
::1		localhost ip6-localhost ip6-loopback
fe00::0		ip6-localnet
ff02::1		ip6-allnodes
ff02::2		ip6-allrouters
EOF
  cat > "$root/etc/nsswitch.conf" <<'EOF'
passwd:         files
group:          files
shadow:         files
hosts:          files dns
networks:       files
protocols:      db files
services:       db files
ethers:         db files
rpc:            db files
EOF
  cat > "$root/etc/resolv.conf" <<'EOF'
# Fallback resolver for QEMU user-mode networking; HobbyOS DHCP updates this at boot.
nameserver 10.0.2.3
nameserver 1.1.1.1
EOF

  local mid
  mid="$(printf 'hobbyos-debian13-steam-amd64' | sha256sum | cut -c1-32)"
  printf '%s\n' "$mid" > "$root/etc/machine-id"
  mkdir -p "$root/var/lib/dbus"
  printf '%s\n' "$mid" > "$root/var/lib/dbus/machine-id"

  rm -f "$root/etc/apt/sources.list"
  mkdir -p "$root/etc/apt/sources.list.d" "$root/etc/apt/apt.conf.d" "$root/etc/apt/preferences.d"
  cat > "$root/etc/apt/sources.list.d/debian.sources" <<EOF
Types: deb
URIs: $MIRROR
Suites: trixie trixie-updates
Components: main contrib non-free non-free-firmware
Signed-By: /usr/share/keyrings/debian-archive-keyring.gpg

Types: deb
URIs: http://security.debian.org/debian-security
Suites: trixie-security
Components: main contrib non-free non-free-firmware
Signed-By: /usr/share/keyrings/debian-archive-keyring.gpg

Types: deb
URIs: $MIRROR
Suites: trixie-backports
Components: main contrib non-free non-free-firmware
Signed-By: /usr/share/keyrings/debian-archive-keyring.gpg
EOF

  cat > "$root/etc/apt/preferences.d/20hobbyos-nvidia-fw" <<'EOF'
Explanation: Prefer Debian trixie-backports firmware-nvidia-graphics (r570 GSP + Blackwell)
Package: firmware-nvidia-graphics
Pin: release n=trixie-backports
Pin-Priority: 500
EOF
  chmod 0644 "$root/etc/apt/preferences.d/20hobbyos-nvidia-fw"

  cat > "$root/etc/apt/apt.conf.d/99hobbyos" <<'EOF'
Acquire::Languages "none";
APT::Install-Recommends "false";
APT::Install-Suggests "false";
EOF

  mkdir -p "$root/usr/local/sbin" "$root/usr/local/bin" "$root/usr/local/libexec" \
           "$root/etc/profile.d" "$root/etc/pulse" "$root/etc/dunst" "$root/etc/fonts" "$root/var/log"

  # HobbyOS default PATH for login (sh/bash) and interactive bash shells.
  # Mirrors src/user_include/hobbyos_path.h.
  cat > "$root/etc/profile.d/hobbyos-path.sh" <<'EOF'
# HobbyOS default PATH for login shells (sourced by /etc/profile after the
# Debian default PATH).  Keep in sync with src/user_include/hobbyos_path.h.
export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:/APPS:/TOOLS:/"
EOF
  chmod 0644 "$root/etc/profile.d/hobbyos-path.sh"
  if [ -f "$root/etc/bash.bashrc" ] && ! grep -q "HobbyOS default PATH" "$root/etc/bash.bashrc"; then
    cat >> "$root/etc/bash.bashrc" <<'EOF'

# HobbyOS default PATH for interactive bash (see /etc/profile.d/hobbyos-path.sh).
# Bash fills in a compiled-in PATH when the caller passed none; give
# interactive shells the canonical HobbyOS default unless the caller
# already has the HobbyOS native directories on PATH.
case ":${PATH:-}:" in
  *:/APPS:/TOOLS:/:*) ;;
  *) PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:/APPS:/TOOLS:/" ;;
esac
export PATH
EOF
  fi

  cat > "$root/usr/local/bin/hobbyos-run-as-hobby" <<'EOF'
#!/bin/bash
set -euo pipefail

if [ $# -lt 1 ]; then
  echo "usage: hobbyos-run-as-hobby <cmd> [args...]" >&2
  exit 2
fi

export USER=hobby
export LOGNAME=hobby
export HOME=/home/hobby
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/1000}"
export DBUS_SESSION_BUS_ADDRESS="${DBUS_SESSION_BUS_ADDRESS:-unix:path=/run/user/1000/bus}"
export PULSE_SERVER="${PULSE_SERVER:-unix:/run/user/1000/pulse/native}"
export PULSE_RUNTIME_PATH="${PULSE_RUNTIME_PATH:-/run/user/1000/pulse}"
export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:/APPS:/TOOLS:/"

if [ "$(id -u)" -eq 1000 ]; then
  exec "$@"
fi

if command -v setpriv >/dev/null 2>&1; then
  TRUE_BIN="$(type -P true 2>/dev/null || echo true)"
  if setpriv --reuid=1000 --regid=1000 --init-groups "$TRUE_BIN" 2>/dev/null; then
    exec setpriv --reuid=1000 --regid=1000 --init-groups "$@"
  fi
fi

if [ "${HOBBYOS_REQUIRE_NONROOT:-0}" = "1" ]; then
  echo "[hobbyos-run-as-hobby] ERROR: cannot drop privileges to uid=1000 and HOBBYOS_REQUIRE_NONROOT=1" >&2
  exit 1
fi

echo "[hobbyos-run-as-hobby] WARN: setpriv uid=1000 unavailable; running as uid=$(id -u)" >&2
exec "$@"
EOF
  chmod 0755 "$root/usr/local/bin/hobbyos-run-as-hobby"

  cat > "$root/usr/local/bin/hobbyos-launch-steam" <<'EOF'
#!/bin/bash
set -euo pipefail
export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:${PATH:-/}"
if [ -r /run/user/1000/hobbyos-session.env ]; then
  set -a
  # shellcheck disable=SC1091
  . /run/user/1000/hobbyos-session.env
  set +a
fi
export DISPLAY="${DISPLAY:-:0}"
# Default Steam's own 32-bit UI / CEF steamwebhelper to software GL (llvmpipe)
# so it neither hits classic nouveau GEM_PUSHBUF (-EINVAL) nor crash-loops on
# 32-bit Zink (no 32-bit NVK ICD). 64-bit games launched through hobbyos-wine
# explicitly clear LIBGL_ALWAYS_SOFTWARE and select hardware NVK + Zink.
_steam_gl="${HOBBYOS_STEAM_GL_DRIVER:-llvmpipe}"
export GALLIUM_DRIVER="$_steam_gl"
export MESA_LOADER_DRIVER_OVERRIDE="$_steam_gl"
if [ "$_steam_gl" = "llvmpipe" ] || [ "$_steam_gl" = "softpipe" ]; then
  export LIBGL_ALWAYS_SOFTWARE=1
fi
if [ -r /etc/fonts/fonts.conf ] && { [ -z "${FONTCONFIG_FILE:-}" ] || [ "${FONTCONFIG_FILE}" = "/X11/FONTS.CNF" ]; }; then
  export FONTCONFIG_FILE="/etc/fonts/fonts.conf"
fi
if [ "${HOBBYOS_DISABLE_STEAM_PATCH:-0}" != "1" ]; then
  _hobbyos_patch_so=""
  for _cand in \
    "${HOBBYOS_STEAM_PATCH_SO:-}" \
    "/usr/local/lib/hobbyos/steamclient_login_patch.so" \
    "/home/hobby/.local/lib/hobbyos/steamclient_login_patch.so" \
    "/home/hobby/steamclient_login_patch.so"; do
    if [ -n "$_cand" ] && [ -r "$_cand" ]; then
      _hobbyos_patch_so="$_cand"
      break
    fi
  done
  if [ -n "$_hobbyos_patch_so" ]; then
    case ":${LD_PRELOAD:-}:" in
      *":$_hobbyos_patch_so:"*) ;;
      *) export LD_PRELOAD="${_hobbyos_patch_so}${LD_PRELOAD:+:${LD_PRELOAD}}" ;;
    esac
  fi
fi
if [ ! -x /usr/bin/steam ]; then
  echo "[hobbyos-launch-steam] /usr/bin/steam not installed yet" >&2
  exit 1
fi
exec /usr/local/bin/hobbyos-run-as-hobby /usr/bin/steam "$@"
EOF
  chmod 0755 "$root/usr/local/bin/hobbyos-launch-steam"

  # App installer scripts: IceWM Start-menu launchers ("Install Google
  # Chrome" / "Install Steam") shipped on the USB installer image.
  cp -f "$REPO_ROOT/src/user/installers/hobbyos-install-chrome" "$root/usr/local/bin/hobbyos-install-chrome"
  chmod 0755 "$root/usr/local/bin/hobbyos-install-chrome"
  cp -f "$REPO_ROOT/src/user/installers/hobbyos-install-steam" "$root/usr/local/bin/hobbyos-install-steam"
  chmod 0755 "$root/usr/local/bin/hobbyos-install-steam"
  cp -f "$REPO_ROOT/src/user/installers/hobbyos-launch-chrome" "$root/usr/local/bin/hobbyos-launch-chrome"
  chmod 0755 "$root/usr/local/bin/hobbyos-launch-chrome"
  # HobbyOS uname wrapper: normalize GNU coreutils' hardcoded GNU/Linux
  # operating-system field to HobbyOS in Linux-ABI shells.
  cp -f "$REPO_ROOT/src/user/uname.sh" "$root/usr/local/bin/uname"
  chmod 0755 "$root/usr/local/bin/uname"

  cat > "$root/etc/pulse/hobbyos-default.pa" <<'EOF'
#!/usr/bin/pulseaudio -nF
.fail
load-module module-device-restore
load-module module-stream-restore
load-module module-card-restore
load-module module-native-protocol-unix auth-anonymous=1 socket=/run/user/1000/pulse/native
load-module module-default-device-restore
load-module module-null-sink sink_name=hobbyos_alsa rate=48000 channels=2 format=s16le sink_properties="device.description='HobbyOS ALSA Audio'"
set-default-sink hobbyos_alsa
EOF
  chmod 0644 "$root/etc/pulse/hobbyos-default.pa"

  cat > "$root/etc/dunst/dunstrc" <<'EOF'
[global]
    monitor = 0
    follow = none
    width = 360
    height = (0, 200)
    origin = top-right
    offset = (16, 16)
    font = DejaVu Sans 10
    format = "<b>%s</b>\n%b"
    timeout = 5
    frame_width = 2
    frame_color = "#4a90d9"
EOF
  chmod 0644 "$root/etc/dunst/dunstrc"

  cat > "$root/etc/fonts/local.conf" <<'EOF'
<?xml version="1.0"?>
<!DOCTYPE fontconfig SYSTEM "urn:fontconfig:fonts.dtd">
<fontconfig>
  <dir>/usr/share/fonts</dir>
  <dir>/usr/local/share/fonts</dir>
  <dir>/X11/fonts</dir>
</fontconfig>
EOF
  chmod 0644 "$root/etc/fonts/local.conf"

  cat > "$root/usr/local/libexec/hobbyos-session-services.sh" <<'EOF'
#!/usr/bin/env bash
# HobbyOS Desktop Services Supervisor (launched by XSESSION.BIN).
set -u

export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:/APPS:/TOOLS:/"
DISPLAY="${DISPLAY:-:0}"
export DISPLAY
# dbus-activated clients (xdg-desktop-portal-gtk etc.) inherit the session
# dbus-daemon environment; without this they open classic nouveau GL and hit
# HobbyOS's rejected GEM_PUSHBUF (-EINVAL) then segfault.
export GALLIUM_DRIVER="${GALLIUM_DRIVER:-zink}"
export MESA_LOADER_DRIVER_OVERRIDE="${MESA_LOADER_DRIVER_OVERRIDE:-zink}"

STAY_ALIVE=1
for arg in "$@"; do
  case "$arg" in
    --oneshot|--no-stay) STAY_ALIVE=0 ;;
  esac
done

RUNTIME_DIR="/run/user/1000"
SESSION_BUS_SOCK="$RUNTIME_DIR/bus"
SESSION_BUS_ADDR="unix:path=$SESSION_BUS_SOCK"
PULSE_DIR="$RUNTIME_DIR/pulse"
PULSE_SOCK="$PULSE_DIR/native"
ENV_FILE="$RUNTIME_DIR/hobbyos-session.env"
ENV_TMP="$RUNTIME_DIR/hobbyos-session.env.tmp"
CHILD_PIDS=()
STOPPING=0
SLEEP_PID=""

log() { printf '[SERVICES] %s\n' "$*"; }

wait_path() {
  local p="$1" max_iters="${2:-15}" i=0
  while [ "$i" -lt "$max_iters" ]; do
    [ -e "$p" ] && return 0
    sleep 0.2
    i=$((i + 1))
  done
  return 1
}

cleanup() {
  STOPPING=1
  log "stopping desktop services"
  [ -n "$SLEEP_PID" ] && kill -TERM "$SLEEP_PID" 2>/dev/null || true
  for pid in ${CHILD_PIDS[@]+"${CHILD_PIDS[@]}"}; do
    kill -TERM "$pid" 2>/dev/null || true
  done
  sleep 0.2
  [ -n "$SLEEP_PID" ] && kill -KILL "$SLEEP_PID" 2>/dev/null || true
  for pid in ${CHILD_PIDS[@]+"${CHILD_PIDS[@]}"}; do
    kill -KILL "$pid" 2>/dev/null || true
  done
  exit 0
}
trap cleanup TERM INT HUP

mkdir -p /run/dbus /var/run /tmp /tmp/.X11-unix /dev/shm "$RUNTIME_DIR" "$PULSE_DIR" \
         /home/hobby/.config /home/hobby/.cache /home/hobby/.local/share/keyrings
chmod 1777 /tmp /tmp/.X11-unix /dev/shm 2>/dev/null || true
chmod 0755 /run/dbus 2>/dev/null || true
chown -R 1000:1000 "$RUNTIME_DIR" /home/hobby/.config /home/hobby/.cache /home/hobby/.local 2>/dev/null || true
chmod 0700 "$RUNTIME_DIR" "$PULSE_DIR" 2>/dev/null || true

if [ ! -S /run/dbus/system_bus_socket ] && command -v dbus-daemon >/dev/null 2>&1; then
  rm -f /run/dbus/pid /run/dbus/system_bus_socket
  dbus-daemon --system --nofork --nopidfile >/var/log/hobbyos-dbus-sys.log 2>&1 &
  CHILD_PIDS+=($!)
  wait_path /run/dbus/system_bus_socket 15 && log "system dbus ready" || log "WARN: system dbus timeout"
fi

# OpenSSH server (sshd, port 22, key-only).  hobbyos-sshd-start generates the
# RSA/ECDSA/Ed25519 host keys on first start and runs sshd in the foreground.
if [ -x /usr/local/sbin/hobbyos-sshd-start ]; then
  if [ -r /run/sshd.pid ] && kill -0 "$(cat /run/sshd.pid 2>/dev/null)" 2>/dev/null; then
    log "sshd already running (pid=$(cat /run/sshd.pid 2>/dev/null))"
  else
    /usr/local/sbin/hobbyos-sshd-start >>/var/log/hobbyos-sshd.log 2>&1 &
    CHILD_PIDS+=($!)
    log "sshd starting (log /var/log/hobbyos-sshd.log)"
  fi
fi

if [ ! -S "$SESSION_BUS_SOCK" ] && command -v dbus-daemon >/dev/null 2>&1; then
  rm -f "$SESSION_BUS_SOCK"
  /usr/local/bin/hobbyos-run-as-hobby \
    dbus-daemon --session --address="$SESSION_BUS_ADDR" --nofork --nopidfile &
  CHILD_PIDS+=($!)
  wait_path "$SESSION_BUS_SOCK" 15 && log "session dbus ready" || log "WARN: session dbus timeout"
fi

if command -v pulseaudio >/dev/null 2>&1 && [ ! -S "$PULSE_SOCK" ]; then
  rm -f "$PULSE_SOCK" "$PULSE_DIR/pid"
  DBUS_SESSION_BUS_ADDRESS="$SESSION_BUS_ADDR" \
  XDG_RUNTIME_DIR="$RUNTIME_DIR" \
  PULSE_RUNTIME_PATH="$PULSE_DIR" \
  /usr/local/bin/hobbyos-run-as-hobby \
  pulseaudio -n -F /etc/pulse/hobbyos-default.pa \
    --daemonize=no --exit-idle-time=-1 --disallow-exit >/var/log/hobbyos-pulse.log 2>&1 &
  CHILD_PIDS+=($!)
  wait_path "$PULSE_SOCK" 15 && log "pulseaudio ready" || true
fi

if command -v dunst >/dev/null 2>&1 && [ -e "$SESSION_BUS_SOCK" ]; then
  DBUS_SESSION_BUS_ADDRESS="$SESSION_BUS_ADDR" \
  XDG_RUNTIME_DIR="$RUNTIME_DIR" \
  DISPLAY="$DISPLAY" \
  /usr/local/bin/hobbyos-run-as-hobby \
  dunst -conf /etc/dunst/dunstrc >/dev/null 2>&1 &
  CHILD_PIDS+=($!)
fi

{
  printf 'HOME=/home/hobby\n'
  printf 'USER=hobby\n'
  printf 'LOGNAME=hobby\n'
  printf 'SHELL=/bin/bash\n'
  printf 'PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:/APPS:/TOOLS:/\n'
  printf 'XDG_RUNTIME_DIR=%s\n' "$RUNTIME_DIR"
  printf 'XDG_DATA_DIRS=/usr/local/share:/usr/share\n'
  printf 'XDG_CONFIG_DIRS=/etc/xdg\n'
  [ -r /etc/fonts/fonts.conf ] && printf 'FONTCONFIG_FILE=/etc/fonts/fonts.conf\n'
  printf 'DBUS_SESSION_BUS_ADDRESS=%s\n' "$SESSION_BUS_ADDR"
  printf 'PULSE_SERVER=unix:%s\n' "$PULSE_SOCK"
  printf 'PULSE_RUNTIME_PATH=%s\n' "$PULSE_DIR"
  printf 'GALLIUM_DRIVER=zink\n'
  printf 'MESA_LOADER_DRIVER_OVERRIDE=zink\n'
} > "$ENV_TMP"
chmod 0644 "$ENV_TMP"
chown 1000:1000 "$ENV_TMP" 2>/dev/null || true
mv -f "$ENV_TMP" "$ENV_FILE"
log "session services ready (env=$ENV_FILE)"

[ "$STAY_ALIVE" -eq 0 ] && exit 0
while [ "$STOPPING" -eq 0 ]; do
  sleep 3600 &
  SLEEP_PID=$!
  wait "$SLEEP_PID" || true
  SLEEP_PID=""
done
EOF
  chmod 0755 "$root/usr/local/libexec/hobbyos-session-services.sh"
}

verify_ext2_image() {
  local img="$1"

  log "verifying $img with e2fsck -fn"
  e2fsck -fn "$img" >/dev/null

  log "verifying ext2 superblock features match HobbyOS RW allowlist"
  local features
  features="$(dumpe2fs -h "$img" 2>/dev/null | sed -n 's/^Filesystem features: *//p')"
  log "  features: $features"

  local bad=""
  for f in $features; do
    case "$f" in
      filetype|sparse_super|large_file) ;;
      *) bad="$bad $f" ;;
    esac
  done
  if [ -n "$bad" ]; then
    echo "mk_steam_rootfs: FATAL unsupported ext2 features for HobbyOS RW mount:$bad" >&2
    exit 1
  fi

  local isz bs
  bs="$(dumpe2fs -h "$img" 2>/dev/null | sed -n 's/^Block size: *//p')"
  isz="$(dumpe2fs -h "$img" 2>/dev/null | sed -n 's/^Inode size: *//p')"
  [ "$bs" = "4096" ] || { echo "mk_steam_rootfs: FATAL block size=$bs (want 4096)" >&2; exit 1; }
  [ "$isz" = "256" ] || [ "$isz" = "128" ] || { echo "mk_steam_rootfs: FATAL inode size=$isz" >&2; exit 1; }

  local sudo_mode hobby_uid
  sudo_mode="$(debugfs -R 'stat /usr/bin/sudo' "$img" 2>/dev/null | sed -n 's/.*Mode: *\([0-7]*\).*/\1/p' | head -1)"
  [ "$sudo_mode" = "04755" ] || { echo "mk_steam_rootfs: FATAL /usr/bin/sudo mode=$sudo_mode (want 04755)" >&2; exit 1; }
  hobby_uid="$(debugfs -R 'stat /home/hobby' "$img" 2>/dev/null | sed -n 's/.*User: *\([0-9]*\).*/\1/p' | head -1)"
  [ "$hobby_uid" = "1000" ] || { echo "mk_steam_rootfs: FATAL /home/hobby uid=$hobby_uid (want 1000)" >&2; exit 1; }

  debugfs -R 'stat /dev/fd' "$img" 2>/dev/null | grep -q 'Type: symlink' || {
    echo "mk_steam_rootfs: FATAL /dev/fd is not a symlink in ext2 image" >&2
    exit 1
  }

  for must in /usr/bin/bwrap /usr/bin/xterm /usr/bin/zenity /usr/bin/curl \
              /usr/local/bin/hobbyos-run-as-hobby /usr/local/bin/hobbyos-launch-steam \
              /usr/local/bin/hobbyos-launch-chrome \
              /usr/local/bin/hobbyos-install-chrome /usr/local/bin/hobbyos-install-steam \
              /usr/local/bin/uname \
              /usr/local/libexec/hobbyos-session-services.sh /etc/sudoers.d/hobby /dev/shm \
              /usr/sbin/sshd /usr/lib/openssh/sshd-session /usr/lib/openssh/sshd-auth \
              /etc/ssh/sshd_config /usr/local/sbin/hobbyos-sshd-start /usr/bin/ssh-copy-id; do
    debugfs -R "stat $must" "$img" 2>&1 | grep -q 'Inode:' || {
      echo "mk_steam_rootfs: FATAL missing $must in ext2 image" >&2
      exit 1
    }
  done
  log "  ext2 metadata verification PASSED (sudo=04755, hobby=1000, /dev/fd symlink, i386+amd64 deps present)"
}

CURRENT_WORKDIR=""
CURRENT_ROOTFS=""

cleanup_current() {
  if [ -n "$CURRENT_ROOTFS" ] && [ -d "$CURRENT_ROOTFS" ]; then
    umount_chroot_fs "$CURRENT_ROOTFS"
  fi
  if [ -n "$CURRENT_WORKDIR" ] && [ -d "$CURRENT_WORKDIR" ]; then
    if [ "$KEEP_CHROOT" -eq 0 ]; then
      rm -rf "$CURRENT_WORKDIR"
    else
      log "kept chroot workdir: $CURRENT_WORKDIR"
    fi
  fi
}
trap cleanup_current EXIT

WORKDIR="$(mktemp -d "${OUT_DIR}/.work-steam-XXXXXX")"
ROOTFS="$WORKDIR/rootfs"
CURRENT_WORKDIR="$WORKDIR"
CURRENT_ROOTFS="$ROOTFS"

log "=== Building Debian 13 (Trixie) multiarch (amd64 + i386) Steam rootfs ==="
mkdir -p "$ROOTFS"
debootstrap --arch=amd64 --variant=minbase --include=ca-certificates,gnupg,apt-utils \
  trixie "$ROOTFS" "$MIRROR"

cat > "$ROOTFS/usr/sbin/policy-rc.d" <<'EOF'
#!/bin/sh
exit 101
EOF
chmod 0755 "$ROOTFS/usr/sbin/policy-rc.d"

write_rootfs_configs "$ROOTFS"
mount_chroot_fs "$ROOTFS"

log "enabling i386 multiarch and installing Steam amd64 + i386 dependency closure"
IFS= read -r -d '' CHROOT_INSTALL_SCRIPT <<'CHROOT_EOF' || true
  dpkg --add-architecture i386
  apt-get update
  apt-get install -y --no-install-recommends "$@"
  sed -i 's/^# *en_US.UTF-8 UTF-8/en_US.UTF-8 UTF-8/' /etc/locale.gen
  locale-gen en_US.UTF-8
  update-locale LANG=en_US.UTF-8
  for g in audio video render sudo; do getent group "$g" >/dev/null || groupadd -r "$g"; done
  if ! id -u hobby >/dev/null 2>&1; then
    getent group hobby >/dev/null || groupadd -g 1000 hobby
    useradd -m -u 1000 -g 1000 -G sudo,audio,video,render -s /bin/bash hobby
  fi
  # OpenSSH privilege-separation user (uid/gid 105) + runtime dir + ~/.ssh
  getent group sshd >/dev/null || groupadd -r -g 105 sshd
  id -u sshd >/dev/null 2>&1 || useradd -r -u 105 -g 105 -d /run/sshd -s /usr/sbin/nologin sshd
  mkdir -p /run/sshd /home/hobby/.ssh
  chown 0:0 /run/sshd && chmod 0755 /run/sshd
  chown 1000:1000 /home/hobby/.ssh && chmod 0700 /home/hobby/.ssh
  echo 'hobby:hobby' | chpasswd
  echo 'root:hobbyos' | chpasswd
  mkdir -p /etc/sudoers.d
  printf 'Defaults !use_pty\nhobby ALL=(ALL:ALL) NOPASSWD: ALL\n' > /etc/sudoers.d/hobby
  chmod 0440 /etc/sudoers.d/hobby
  visudo -cf /etc/sudoers.d/hobby
  mkdir -p /var/cache/apt/archives/partial
  chown _apt:root /var/cache/apt/archives/partial 2>/dev/null || true
  chmod 0700 /var/cache/apt/archives/partial
  mkdir -p /home/hobby/.config /home/hobby/.cache /home/hobby/.local/share/keyrings /home/hobby/.icewm /run/user/1000
  chown -R 1000:1000 /home/hobby /run/user/1000
  chmod 0700 /run/user/1000
  fc-cache -f
  if [ -e /usr/lib/i386-linux-gnu/libGLX.so.0 ] && [ ! -e /usr/lib/i386-linux-gnu/libGLX.so ]; then
    ln -sf libGLX.so.0 /usr/lib/i386-linux-gnu/libGLX.so
  fi
  # Legacy i386 sonames needed by older native 32-bit games (e.g. Tomb Raider
  # 203160 links libidn.so.11, librtmp.so.0, liblber-2.4.so.2 and
  # libldap_r-2.4.so.2, which trixie no longer ships). librtmp1:i386 is in the
  # archive, so point librtmp.so.0 at its librtmp.so.1; the other three come
  # from the last Ubuntu/Debian packages that shipped them.
  if [ -e /usr/lib/i386-linux-gnu/librtmp.so.1 ] && [ ! -e /usr/lib/i386-linux-gnu/librtmp.so.0 ]; then
    ln -sf librtmp.so.1 /usr/lib/i386-linux-gnu/librtmp.so.0
  fi
  compat_tmp=$(mktemp -d)
  for spec in \
    "libidn.so.11 http://old-releases.ubuntu.com/ubuntu/pool/main/libi/libidn/libidn11_1.33-2.2ubuntu2_i386.deb http://archive.ubuntu.com/ubuntu/pool/main/libi/libidn/libidn11_1.33-2.2ubuntu2_i386.deb" \
    "liblber-2.4.so.2 http://deb.debian.org/debian/pool/main/o/openldap/libldap-2.4-2_2.4.57+dfsg-3+deb11u1_i386.deb" \
    "libldap_r-2.4.so.2 http://deb.debian.org/debian/pool/main/o/openldap/libldap-2.4-2_2.4.57+dfsg-3+deb11u1_i386.deb"; do
    set -- $spec
    so=$1
    shift
    if [ -e "/usr/lib/i386-linux-gnu/$so" ]; then continue; fi
    got=0
    for u in "$@"; do
      if curl -fsSL --retry 2 -o "$compat_tmp/p.deb" "$u"; then
        rm -rf "$compat_tmp/x"; mkdir -p "$compat_tmp/x"
        dpkg-deb -x "$compat_tmp/p.deb" "$compat_tmp/x" || continue
        for d in usr/lib/i386-linux-gnu lib/i386-linux-gnu; do
          if [ -e "$compat_tmp/x/$d/$so" ]; then
            cp -aL "$compat_tmp/x/$d/$so" /usr/lib/i386-linux-gnu/ && got=1 && break
          fi
        done
        [ "$got" = 1 ] && break
      fi
    done
    [ "$got" = 1 ] || echo "WARN: legacy i386 soname $so not staged" >&2
  done
  rm -rf "$compat_tmp"
  test -e /lib/ld-linux.so.2
  apt-get clean
CHROOT_EOF
chroot "$ROOTFS" /usr/bin/env -i \
  HOME=/root TERM=xterm PATH=/usr/sbin:/usr/bin:/sbin:/bin \
  DEBIAN_FRONTEND=noninteractive LANG=C.UTF-8 \
  /bin/bash -euo pipefail -c "$CHROOT_INSTALL_SCRIPT" _ "${ALL_PKGS[@]}"

# Assert steam_latest.deb is NOT pre-installed
if chroot "$ROOTFS" dpkg-query -W steam-launcher >/dev/null 2>&1; then
  echo "mk_steam_rootfs: FATAL steam-launcher must NOT be pre-installed in base rootfs" >&2
  exit 1
fi

DEB_VERIFY_STATUS="skipped"
if [ -n "$VERIFY_DEB" ] && [ -f "$VERIFY_DEB" ]; then
  log "dry-run verifying steam_latest.deb dependencies inside chroot: $VERIFY_DEB"
  cp -f "$VERIFY_DEB" "$ROOTFS/tmp/steam_verify.deb"
  chroot "$ROOTFS" /usr/bin/env -i \
    HOME=/root PATH=/usr/sbin:/usr/bin:/sbin:/bin DEBIAN_FRONTEND=noninteractive \
    /bin/bash -euo pipefail -c '
      apt-get install --dry-run -y /tmp/steam_verify.deb > /tmp/steam_sim.log 2>&1
      cat /tmp/steam_sim.log | tail -n 15
      if grep -qiE "unmet dependencies|broken packages|not going to be installed" /tmp/steam_sim.log; then
        echo "ERROR: unmet Steam dependencies!" >&2
        cat /tmp/steam_sim.log >&2
        exit 1
      fi
      grep -qE "^0 upgraded, 1 newly installed, 0 to remove" /tmp/steam_sim.log || {
        echo "ERROR: expected zero extra dependencies for steam_latest.deb" >&2
        cat /tmp/steam_sim.log >&2
        exit 1
      }
    '
  EXTRA_DEPS="$(grep -E '^[0-9]+ upgraded,' "$ROOTFS/tmp/steam_sim.log" | head -1)"
  DEB_VERIFY_STATUS="passed ($EXTRA_DEPS)"
  rm -f "$ROOTFS/tmp/steam_verify.deb" "$ROOTFS/tmp/steam_sim.log"
fi

GLIBC_VER="$(chroot "$ROOTFS" dpkg-query -W -f='${Version}' libc6:amd64)"
PKG_COUNT="$(chroot "$ROOTFS" dpkg-query -W -f='${Package}\n' | wc -l | tr -d ' ')"
chroot "$ROOTFS" dpkg-query -W -f='${Package}\t${Version}\t${Architecture}\n' | sort > "$WORKDIR/packages.tsv"
log "installed $PKG_COUNT packages (libc6:amd64=$GLIBC_VER)"

umount_chroot_fs "$ROOTFS"

rm -f "$ROOTFS/usr/sbin/policy-rc.d"
rm -rf "$ROOTFS/var/lib/apt/lists/"* "$ROOTFS/tmp/"* "$ROOTFS/var/tmp/"*

rm -rf "$ROOTFS/dev/"*
mkdir -p "$ROOTFS/dev/shm" "$ROOTFS/dev/pts" "$ROOTFS/proc" "$ROOTFS/sys" \
         "$ROOTFS/tmp/.X11-unix" "$ROOTFS/run/dbus" "$ROOTFS/run/user/1000" \
         "$ROOTFS/boot" "$ROOTFS/EXT"
chmod 1777 "$ROOTFS/dev/shm" "$ROOTFS/tmp" "$ROOTFS/tmp/.X11-unix"
chmod 0755 "$ROOTFS/run/dbus"
chown 1000:1000 "$ROOTFS/run/user/1000"
chmod 0700 "$ROOTFS/run/user/1000"
ln -sfn /proc/self/fd "$ROOTFS/dev/fd"
ln -sfn /proc/self/fd/0 "$ROOTFS/dev/stdin"
ln -sfn /proc/self/fd/1 "$ROOTFS/dev/stdout"
ln -sfn /proc/self/fd/2 "$ROOTFS/dev/stderr"

write_rootfs_configs "$ROOTFS"

# OpenSSH 10.6p2 payload + /etc/ssh configs + sshd/user wiring (shared stager).
bash "$REPO_ROOT/tools/openssh/stage-openssh-rootfs.sh" --root "$ROOTFS" --arch intel || {
  echo "mk_steam_rootfs: FATAL OpenSSH staging failed" >&2
  exit 1
}

USED_MB="$(du -sm "$ROOTFS" | awk '{print $1}')"
NEEDED_MB=$(( (USED_MB * 135) / 100 + FREE_HEADROOM_MB ))
SIZE_MB="$MIN_SIZE_MB"
if [ "$NEEDED_MB" -gt "$SIZE_MB" ]; then
  SIZE_MB="$NEEDED_MB"
fi
SIZE_MB=$(( ((SIZE_MB + 15) / 16) * 16 ))
BLOCKS=$(( SIZE_MB * 256 ))

OUT_EXT2="$OUT_DIR/debian13-steam-rootfs.ext2"
OUT_EXT2_TMP="${OUT_EXT2}.tmp"
rm -f "$OUT_EXT2_TMP"
truncate -s "${SIZE_MB}M" "$OUT_EXT2_TMP"

log "creating HobbyOS RW ext2 image (${SIZE_MB} MiB, content=${USED_MB} MiB): $OUT_EXT2"
mke2fs -t ext2 -b 4096 -I 256 \
  -O filetype,sparse_super,large_file,^dir_index,^resize_inode,^ext_attr \
  -m 0 -L HOBBYROOT -F -q \
  -d "$ROOTFS" \
  "$OUT_EXT2_TMP" "$BLOCKS"

verify_ext2_image "$OUT_EXT2_TMP"
mv -f "$OUT_EXT2_TMP" "$OUT_EXT2"

OUT_ZST=""
if [ "$MAKE_ZSTD" -eq 1 ] && command -v zstd >/dev/null 2>&1; then
  OUT_ZST="${OUT_EXT2}.zst"
  log "compressing ext2 image -> $OUT_ZST"
  zstd -T0 -3 -f -q "$OUT_EXT2" -o "$OUT_ZST"
fi

SHA_FILE="$OUT_DIR/debian13-steam-rootfs.sha256"
(
  cd "$OUT_DIR"
  FILES=("$(basename "$OUT_EXT2")")
  [ -n "$OUT_ZST" ] && FILES+=("$(basename "$OUT_ZST")")
  sha256sum "${FILES[@]}" > "$SHA_FILE"
)

FEATURES_STR="$(dumpe2fs -h "$OUT_EXT2" 2>/dev/null | sed -n 's/^Filesystem features: *//p')"
EXT2_SHA="$(sha256sum "$OUT_EXT2" | awk '{print $1}')"

python3 - "$OUT_DIR/debian13-steam-manifest.json" "$WORKDIR/packages.tsv" \
  "$GLIBC_VER" "$PKG_COUNT" "$USED_MB" "$SIZE_MB" "$FEATURES_STR" \
  "$EXT2_SHA" "$DEB_VERIFY_STATUS" "$OUT_EXT2" "$OUT_ZST" <<'PY'
import json, os, sys, time
(manifest_path, pkg_tsv, glibc_ver, pkg_count, used_mb, size_mb,
 features, ext2_sha, deb_verify, out_ext2, out_zst) = sys.argv[1:]
pkgs = []
with open(pkg_tsv) as f:
    for line in f:
        p, v, a = line.rstrip("\n").split("\t")
        pkgs.append({"package": p, "version": v, "arch": a})
doc = {
    "distro": "debian-13-trixie",
    "arch": "amd64+i386",
    "built_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
    "libc6_version": glibc_ver,
    "package_count": int(pkg_count),
    "content_mb": int(used_mb),
    "ext2_size_mb": int(size_mb),
    "ext2_features": features.split(),
    "ext2_path": out_ext2,
    "ext2_sha256": ext2_sha,
    "ext2_zst_path": out_zst or None,
    "ext2_zst_bytes": os.path.getsize(out_zst) if out_zst and os.path.exists(out_zst) else None,
    "steam_deb_dep_verify": deb_verify,
    "packages": pkgs,
}
with open(manifest_path, "w") as f:
    json.dump(doc, f, indent=2)
PY

log "DONE: $OUT_EXT2 (${SIZE_MB} MiB, content=${USED_MB} MiB, sha256=${EXT2_SHA:0:16}...)"
