#!/usr/bin/env bash
# tools/chrome/mk_debian13_rootfs.sh
#
# Reproducible Debian 13 (Trixie, glibc 2.41) ext2 rootfs builder for HobbyOS
# Google Chrome bring-up (Gates C1, C3, C5, C8) — supports BOTH amd64 and arm64.
#
# Usage:
#   sudo bash tools/chrome/mk_debian13_rootfs.sh [options]
#
# Options:
#   --arch amd64|arm64|both     Target architecture (default: amd64)
#   --out-dir DIR               Output directory (default: /var/tmp/hobbyos-chrome-rootfs)
#   --mirror URL                Debian mirror (default: http://deb.debian.org/debian)
#   --size-mb N                 Minimum ext2 image size in MiB (default: 4096; auto-grows to keep >=1536 MiB free)
#   --nvk-icd-dir DIR           Optional dir containing HobbyOS NVK Vulkan ICD (.json + .so) for amd64
#   --hbrdp-dir DIR             Optional dir containing hbrdpd + www/ (+ optional certs/, auth.db) to stage in /opt/hbrdp
#   --verify-deb-amd64 PATH     Optional local google-chrome-stable_current_amd64.deb to dry-run verify deps
#   --verify-deb-arm64 PATH     Optional local google-chrome-stable_current_arm64.deb to dry-run verify deps
#   --no-tarball                Skip creating compressed .tar.zst rootfs archive
#   --keep-chroot               Preserve temporary chroot staging dir after build
#   -h, --help                  Show this help
#
# Outputs (per arch in --out-dir):
#   debian13-<arch>-rootfs.ext2          HobbyOS RW-compatible ext2 filesystem image (e2fsck -fn clean)
#   debian13-<arch>-rootfs.ext2.zst      Compressed sparse ext2 image (fast transfer to macOS/QEMU)
#   debian13-<arch>-rootfs.tar.zst       Full rootfs tarball preserving uid/gid/xattrs/setuid bits
#   debian13-<arch>-manifest.json        Package list, glibc version, ext2 superblock features, sizes, SHA-256
#   debian13-<arch>-rootfs.sha256        SHA-256 checksums

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

ARCH_MODE="amd64"
OUT_DIR="/var/tmp/hobbyos-chrome-rootfs"
MIRROR="http://deb.debian.org/debian"
MIN_SIZE_MB=4096
FREE_HEADROOM_MB=1536
NVK_ICD_DIR=""
HBRDP_DIR=""
VERIFY_DEB_AMD64=""
VERIFY_DEB_ARM64=""
MAKE_TARBALL=1
KEEP_CHROOT=0

usage() {
  sed -n '2,29p' "$0" | sed 's/^# \{0,1\}//'
  exit "${1:-0}"
}

while [ $# -gt 0 ]; do
  case "$1" in
    --arch) ARCH_MODE="$2"; shift 2 ;;
    --out-dir) OUT_DIR="$2"; shift 2 ;;
    --mirror) MIRROR="$2"; shift 2 ;;
    --size-mb) MIN_SIZE_MB="$2"; shift 2 ;;
    --nvk-icd-dir) NVK_ICD_DIR="$2"; shift 2 ;;
    --hbrdp-dir) HBRDP_DIR="$2"; shift 2 ;;
    --verify-deb-amd64) VERIFY_DEB_AMD64="$2"; shift 2 ;;
    --verify-deb-arm64) VERIFY_DEB_ARM64="$2"; shift 2 ;;
    --no-tarball) MAKE_TARBALL=0; shift ;;
    --keep-chroot) KEEP_CHROOT=1; shift ;;
    -h|--help) usage 0 ;;
    *) echo "mk_debian13_rootfs: unknown option: $1" >&2; usage 2 ;;
  esac
done

export PATH="/usr/sbin:/sbin:/usr/bin:/bin:$PATH"

if [ "$(id -u)" -ne 0 ]; then
  echo "mk_debian13_rootfs: must run as root (e.g. sudo bash $0 ...)" >&2
  exit 1
fi

for cmd in debootstrap mke2fs e2fsck debugfs dumpe2fs chroot tar sha256sum python3; do
  command -v "$cmd" >/dev/null || {
    echo "mk_debian13_rootfs: missing required tool: $cmd" >&2
    exit 1
  }
done

HOST_ARCH="$(dpkg --print-architecture)"
mkdir -p "$OUT_DIR"

# Full Debian 13 (Trixie, glibc 2.41) package set:
#   - Base APT/dpkg/auto-update & shell/network tools
#   - Desktop services (D-Bus, GNOME Keyring/Secret Service, PulseAudio/ALSA, Dunst, CUPS)
#   - Measured Gate C0 Chrome runtime Depends (docs/chrome-evidence-x64.md §2.2 & §3.1)
#   - GTK3, X11/DRI3/Vulkan, icon/MIME themes, full Latin + CJK + Color Emoji fonts
CORE_PKGS=(
  dpkg apt gpgv gnupg
  bash dash coreutils findutils sed gawk grep
  tar xz-utils zstd gzip bzip2
  curl wget ca-certificates openssl
  cron unattended-upgrades sudo passwd login util-linux procps
  iproute2 dnsutils locales python3
)

DESKTOP_SERVICE_PKGS=(
  dbus dbus-x11
  gnome-keyring libsecret-1-0 libsecret-tools
  pulseaudio pulseaudio-utils alsa-utils libasound2-plugins
  dunst libnotify-bin
  cups cups-client
  # terminal + dialog used by the Start-menu app installers (Chrome/Steam)
  xterm zenity
)

CHROME_RUNTIME_PKGS=(
  libasound2t64
  libatk-bridge2.0-0t64
  libatk1.0-0t64
  libatspi2.0-0t64
  libcairo2
  libcups2t64
  libcurl4t64
  libdbus-1-3
  libexpat1
  libgbm1
  libglib2.0-0t64
  libgtk-3-0t64
  libnspr4
  libnss3
  libpango-1.0-0
  libudev1
  libvulkan1
  libx11-6
  libxcb1
  libxcomposite1
  libxdamage1
  libxext6
  libxfixes3
  libxkbcommon0
  libxrandr2
  libxcursor1
  libxi6
  libxtst6
  libxss1
  libxrender1
  libxshmfence1
  libx11-xcb1
  libxcb-dri3-0
  libxcb-present0
  libxcb-sync1
  libdrm2
  libegl1
  libgl1
  libgles2
  mesa-vulkan-drivers
  adwaita-icon-theme
  hicolor-icon-theme
  shared-mime-info
  xdg-utils
  desktop-file-utils
  fontconfig
  fonts-liberation
  fonts-dejavu-core
  fonts-noto-core
  fonts-noto-cjk
  fonts-noto-color-emoji
)

ALL_PKGS=("${CORE_PKGS[@]}" "${DESKTOP_SERVICE_PKGS[@]}" "${CHROME_RUNTIME_PKGS[@]}")

log() {
  printf '[rootfs-build] %s\n' "$*"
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
  local arch="$2"

  # 1. Hostname, hosts, NSS, fallback resolv.conf (overwritten by HobbyOS DHCP)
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

  # 2. Machine ID (required by dbus-daemon, pulseaudio, and Chrome)
  local mid
  mid="$(printf 'hobbyos-debian13-%s' "$arch" | sha256sum | cut -c1-32)"
  printf '%s\n' "$mid" > "$root/etc/machine-id"
  mkdir -p "$root/var/lib/dbus"
  printf '%s\n' "$mid" > "$root/var/lib/dbus/machine-id"

  # 3. APT DEB822 Debian 13 (Trixie) sources & lean defaults (keeps real _apt sandbox!)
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

  # 4. Auto-update configuration for Google Chrome (origin=Google LLC) + Debian security
  cat > "$root/etc/apt/apt.conf.d/20auto-upgrades" <<'EOF'
APT::Periodic::Update-Package-Lists "1";
APT::Periodic::Unattended-Upgrade "1";
EOF

  cat > "$root/etc/apt/apt.conf.d/50unattended-upgrades" <<'EOF'
// HobbyOS automatic upgrade policy: Google Chrome (origin=Google LLC) + Debian 13 security.
Unattended-Upgrade::Origins-Pattern {
        "origin=Google LLC,codename=stable";
        "origin=Google LLC,archive=stable";
        "origin=Google LLC";
        "origin=Debian,codename=${distro_codename},label=Debian-Security";
};

Unattended-Upgrade::Package-Blacklist {
};

Unattended-Upgrade::AutoFixInterruptedDpkg "true";
Unattended-Upgrade::MinimalSteps "true";
Unattended-Upgrade::InstallOnShutdown "false";
Unattended-Upgrade::Remove-Unused-Kernel-Packages "false";
Unattended-Upgrade::Remove-Unused-Dependencies "false";
Unattended-Upgrade::Automatic-Reboot "false";
Unattended-Upgrade::SyslogEnable "false";
EOF

  # 5. Lightweight cron / auto-update runner
  mkdir -p "$root/usr/local/sbin" "$root/usr/local/bin" "$root/usr/local/libexec" \
           "$root/etc/cron.d" "$root/etc/cron.daily" "$root/var/log"
  cat > "$root/usr/local/sbin/hobbyos-chrome-autoupdate" <<'EOF'
#!/usr/bin/env bash
# HobbyOS Google Chrome periodic auto-update runner (Gate C5).
# Executes Google's repo/keyring cron script, verifies signed APT metadata
# (NEVER --allow-unauthenticated), and upgrades google-chrome-stable.
set -euo pipefail

LOG_FILE="${HOBBYOS_AUTOUPDATE_LOG:-/var/log/hobbyos-chrome-autoupdate.log}"
export DEBIAN_FRONTEND=noninteractive
export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"

ts() { date -u +"%Y-%m-%dT%H:%M:%SZ"; }
log() { printf '[%s] [chrome-autoupdate] %s\n' "$(ts)" "$*" | tee -a "$LOG_FILE"; }

BEFORE_VER="$(dpkg-query -W -f='${Version}' google-chrome-stable 2>/dev/null || echo 'not-installed')"
log "starting (installed=$BEFORE_VER)"

if [ "${HOBBYOS_SKIP_GOOGLE_CRON:-0}" != "1" ] && [ -x /opt/google/chrome/cron/google-chrome ]; then
  log "running /opt/google/chrome/cron/google-chrome"
  /opt/google/chrome/cron/google-chrome >>"$LOG_FILE" 2>&1 || log "WARN: google-chrome cron helper exited non-zero"
fi

log "running apt-get update (strict GPG signature verification)"
apt-get update -o Acquire::AllowInsecureRepositories=false \
               -o Acquire::AllowDowngradeToInsecureRepositories=false >>"$LOG_FILE" 2>&1

if [ "$BEFORE_VER" = "not-installed" ]; then
  log "google-chrome-stable not installed; skipping upgrade"
  exit 0
fi

if [ "${HOBBYOS_USE_UNATTENDED_UPGRADES:-1}" = "1" ] && command -v unattended-upgrade >/dev/null 2>&1; then
  log "running unattended-upgrade"
  unattended-upgrade -v >>"$LOG_FILE" 2>&1 || true
fi

# Ensure google-chrome-stable is upgraded if a newer signed candidate exists
CANDIDATE_VER="$(apt-cache policy google-chrome-stable | awk '/Candidate:/ {print $2}')"
CURRENT_VER="$(dpkg-query -W -f='${Version}' google-chrome-stable 2>/dev/null || echo '')"
if [ -n "$CANDIDATE_VER" ] && [ "$CANDIDATE_VER" != "(none)" ] && [ "$CANDIDATE_VER" != "$CURRENT_VER" ]; then
  log "upgrading google-chrome-stable $CURRENT_VER -> $CANDIDATE_VER via apt-get"
  apt-get install --only-upgrade -y \
    -o Dpkg::Options::="--force-confdef" \
    -o Dpkg::Options::="--force-confold" \
    google-chrome-stable >>"$LOG_FILE" 2>&1
fi

AFTER_VER="$(dpkg-query -W -f='${Version}' google-chrome-stable 2>/dev/null || echo 'not-installed')"
log "finished (before=$BEFORE_VER after=$AFTER_VER)"
EOF
  chmod 0755 "$root/usr/local/sbin/hobbyos-chrome-autoupdate"

  cat > "$root/etc/cron.d/hobbyos-chrome-autoupdate" <<'EOF'
SHELL=/bin/bash
PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
# Check for signed Google Chrome updates every 6 hours
17 */6 * * * root /usr/local/sbin/hobbyos-chrome-autoupdate >/dev/null 2>&1
EOF
  chmod 0644 "$root/etc/cron.d/hobbyos-chrome-autoupdate"

  ln -sf /usr/local/sbin/hobbyos-chrome-autoupdate "$root/etc/cron.daily/hobbyos-chrome-autoupdate"

  # 6. Privilege-drop helper for running desktop user session as uid=1000 (hobby)
  cat > "$root/usr/local/bin/hobbyos-run-as-hobby" <<'EOF'
#!/bin/bash
# Drop privileges to uid=1000/gid=1000 (hobby) for desktop user session / Chrome.
# Once @kernel-sandbox C6a lands, setpriv/setresuid succeeds natively.
# Set HOBBYOS_REQUIRE_NONROOT=1 to forbid fallback when uid=1000 cannot be set.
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

echo "[hobbyos-run-as-hobby] WARN: setpriv uid=1000 unavailable (pre-C6a kernel); running as uid=$(id -u)" >&2
exec "$@"
EOF
  chmod 0755 "$root/usr/local/bin/hobbyos-run-as-hobby"

  # 7. PulseAudio HobbyOS config (48kHz multi-tab mixer sink bridged to HobbyOS ALSA plughw:0,0)
  mkdir -p "$root/etc/pulse"
  cat > "$root/etc/pulse/hobbyos-default.pa" <<'EOF'
#!/usr/bin/pulseaudio -nF
# HobbyOS PulseAudio configuration: 48 kHz stereo multi-tab mixer sink.
# Invoked with `pulseaudio -n -F /etc/pulse/hobbyos-default.pa --daemonize=no`
# so /etc/pulse/default.pa is never loaded first. hobbyos-session-services.sh
# bridges hobbyos_alsa.monitor -> aplay -D plughw:0,0 whenever /dev/snd/pcmC0D0p
# is present (avoiding alsa-lib's /dev/snd/timer open under module-alsa-sink
# period_event=1 while providing 0-xrun multi-tab mixing onto streams=1 ALSA).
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

  # 8. Dunst notification daemon config (org.freedesktop.Notifications)
  mkdir -p "$root/etc/dunst"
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

[urgency_low]
    background = "#222222"
    foreground = "#eeeeee"

[urgency_normal]
    background = "#285577"
    foreground = "#ffffff"

[urgency_critical]
    background = "#900000"
    foreground = "#ffffff"
    frame_color = "#ff0000"
EOF
  chmod 0644 "$root/etc/dunst/dunstrc"

  # 9. CUPS localhost-only config (no Bonjour/Avahi hang)
  mkdir -p "$root/etc/cups"
  cat > "$root/etc/cups/cupsd.conf" <<'EOF'
LogLevel warn
MaxLogSize 1048576
Listen localhost:631
Listen /run/cups/cups.sock
Browsing Off
DefaultAuthType Basic
WebInterface Yes
<Location />
  Order allow,deny
  Allow localhost
</Location>
<Location /admin>
  Order allow,deny
  Allow localhost
</Location>
EOF
  chmod 0640 "$root/etc/cups/cupsd.conf"

  # 10. Vulkan NVK ICD hook (for @gpu-dri3 on x86_64)
  mkdir -p "$root/usr/local/share/vulkan/icd.d" "$root/usr/local/lib/hobbyos-vulkan" "$root/etc/profile.d"
  cat > "$root/etc/profile.d/hobbyos-vulkan.sh" <<'EOF'
# Prefer HobbyOS NVK/Venus Vulkan ICD if staged by @gpu-dri3
if [ -d /usr/local/share/vulkan/icd.d ]; then
  _hb_icds=""
  for _f in /usr/local/share/vulkan/icd.d/*.json; do
    [ -f "$_f" ] || continue
    _hb_icds="${_hb_icds:+${_hb_icds}:}${_f}"
  done
  if [ -n "$_hb_icds" ]; then
    export VK_ADD_DRIVER_FILES="$_hb_icds"
  fi
  unset _hb_icds _f
fi
EOF
  chmod 0644 "$root/etc/profile.d/hobbyos-vulkan.sh"

  # 10a. HobbyOS default PATH for login (sh/bash) and interactive bash shells.
  # Mirrors src/user_include/hobbyos_path.h; tools/host/default_path_test.py
  # asserts the literal stays in sync.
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

  if [ "$arch" = "amd64" ] && [ -n "$NVK_ICD_DIR" ] && [ -d "$NVK_ICD_DIR" ]; then
    log "staging HobbyOS NVK Vulkan ICD from $NVK_ICD_DIR"
    find "$NVK_ICD_DIR" -maxdepth 1 -name '*.json' -exec cp -f {} "$root/usr/local/share/vulkan/icd.d/" \;
    find "$NVK_ICD_DIR" -maxdepth 1 -name '*.so*' -exec cp -af {} "$root/usr/local/lib/hobbyos-vulkan/" \;
  fi

  # 10b. Fontconfig local.conf so both Debian fonts (Noto/CJK/Emoji/Liberation) and HobbyOS /X11 fonts resolve
  mkdir -p "$root/etc/fonts"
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

  # 10c. Convenience IceWM / desktop launcher for official Google Chrome as uid=1000 (hobby)
  cat > "$root/usr/local/bin/hobbyos-launch-chrome" <<'EOF'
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
if [ -r /etc/fonts/fonts.conf ] && { [ -z "${FONTCONFIG_FILE:-}" ] || [ "${FONTCONFIG_FILE}" = "/X11/FONTS.CNF" ]; }; then
  export FONTCONFIG_FILE="/etc/fonts/fonts.conf"
fi
CHROME_BIN="/usr/bin/google-chrome-stable"
[ -x "$CHROME_BIN" ] || CHROME_BIN="/opt/google/chrome/google-chrome"
exec /usr/local/bin/hobbyos-run-as-hobby "$CHROME_BIN" "$@"
EOF
  chmod 0755 "$root/usr/local/bin/hobbyos-launch-chrome"

  # 10c-bis. App installer scripts: IceWM Start-menu launchers
  # ("Install Google Chrome" / "Install Steam") shipped on the USB image.
  cp -f "$REPO_ROOT/src/user/installers/hobbyos-install-chrome" "$root/usr/local/bin/hobbyos-install-chrome"
  chmod 0755 "$root/usr/local/bin/hobbyos-install-chrome"
  cp -f "$REPO_ROOT/src/user/installers/hobbyos-install-steam" "$root/usr/local/bin/hobbyos-install-steam"
  chmod 0755 "$root/usr/local/bin/hobbyos-install-steam"
  cp -f "$REPO_ROOT/src/user/installers/hobbyos-launch-steam" "$root/usr/local/bin/hobbyos-launch-steam"
  chmod 0755 "$root/usr/local/bin/hobbyos-launch-steam"
  # HobbyOS uname wrapper: normalize GNU coreutils' hardcoded GNU/Linux
  # operating-system field to HobbyOS in Linux-ABI shells.
  cp -f "$REPO_ROOT/src/user/uname.sh" "$root/usr/local/bin/uname"
  chmod 0755 "$root/usr/local/bin/uname"

  # 10d. Stage HobbyOS Remote Desktop (hbrdpd) into /opt/hbrdp when provided or auto-detected
  local hbrdp_bin_src="" hbrdp_www_src="" hbrdp_certs_src="" hbrdp_auth_src="" hbrdp_explicit=0
  if [ -n "$HBRDP_DIR" ]; then
    hbrdp_explicit=1
    if [ -f "$HBRDP_DIR/hbrdpd" ]; then
      hbrdp_bin_src="$HBRDP_DIR/hbrdpd"
    elif [ -f "$HBRDP_DIR/out/hbrdpd" ]; then
      hbrdp_bin_src="$HBRDP_DIR/out/hbrdpd"
    else
      echo "mk_debian13_rootfs: --hbrdp-dir $HBRDP_DIR missing hbrdpd" >&2
      exit 1
    fi
    if [ -d "$HBRDP_DIR/www" ]; then
      hbrdp_www_src="$HBRDP_DIR/www"
    elif [ -d "$(dirname "$HBRDP_DIR")/www" ]; then
      hbrdp_www_src="$(dirname "$HBRDP_DIR")/www"
    fi
    [ -d "$HBRDP_DIR/certs" ] && hbrdp_certs_src="$HBRDP_DIR/certs"
    [ -f "$HBRDP_DIR/auth.db" ] && hbrdp_auth_src="$HBRDP_DIR/auth.db"
  elif [ -f "$REPO_ROOT/src/user/hbrdp/out/hbrdpd" ] && [ -d "$REPO_ROOT/src/user/hbrdp/www" ]; then
    hbrdp_bin_src="$REPO_ROOT/src/user/hbrdp/out/hbrdpd"
    hbrdp_www_src="$REPO_ROOT/src/user/hbrdp/www"
    [ -d "$REPO_ROOT/src/user/hbrdp/out/certs" ] && hbrdp_certs_src="$REPO_ROOT/src/user/hbrdp/out/certs"
    [ -f "$REPO_ROOT/src/user/hbrdp/out/auth.db" ] && hbrdp_auth_src="$REPO_ROOT/src/user/hbrdp/out/auth.db"
  fi

  if [ -n "$hbrdp_bin_src" ]; then
    local stage_hbrdp=1
    if [ "$hbrdp_explicit" -eq 0 ]; then
      # Auto-detected binary: only stage if ELF machine matches target arch (62=amd64, 183=arm64)
      if ! python3 - "$hbrdp_bin_src" "$arch" <<'PY'
import struct, sys
path, arch = sys.argv[1], sys.argv[2]
with open(path, "rb") as f:
    hdr = f.read(20)
if len(hdr) < 20 or hdr[:4] != b"\x7fELF":
    sys.exit(1)
em = struct.unpack("<H", hdr[18:20])[0]
want = 62 if arch == "amd64" else (183 if arch == "arm64" else 0)
sys.exit(0 if em == want else 1)
PY
      then
        log "skipping auto-detected $hbrdp_bin_src (ELF arch != $arch)"
        stage_hbrdp=0
      fi
    fi
    if [ "$stage_hbrdp" -eq 1 ]; then
      log "staging HobbyOS Remote Desktop (hbrdpd) into /opt/hbrdp"
      mkdir -p "$root/opt/hbrdp/certs"
      cp -f "$hbrdp_bin_src" "$root/opt/hbrdp/hbrdpd"
      chmod 0755 "$root/opt/hbrdp/hbrdpd"
      if [ -n "$hbrdp_www_src" ] && [ -d "$hbrdp_www_src" ]; then
        rm -rf "$root/opt/hbrdp/www"
        cp -a "$hbrdp_www_src" "$root/opt/hbrdp/www"
      fi
      if [ -n "$hbrdp_certs_src" ] && [ -d "$hbrdp_certs_src" ]; then
        cp -a "$hbrdp_certs_src/." "$root/opt/hbrdp/certs/"
      fi
      if [ -n "$hbrdp_auth_src" ] && [ -f "$hbrdp_auth_src" ]; then
        cp -f "$hbrdp_auth_src" "$root/opt/hbrdp/auth.db"
        chmod 0644 "$root/opt/hbrdp/auth.db"
      fi
    fi
  fi

  # 11. Desktop Services Supervisor (launched by XSESSION.BIN)
  cat > "$root/usr/local/libexec/hobbyos-session-services.sh" <<'EOF'
#!/usr/bin/env bash
# HobbyOS Desktop Services Supervisor (Gate C8, launched by XSESSION.BIN).
#
# Starts and supervises:
#   System: dbus-daemon (--system), cupsd, cron, hbrdpd (Remote Desktop 8080/8443)
#   User (uid=1000 hobby): dbus-daemon (--session), gnome-keyring-daemon
#     (org.freedesktop.secrets unlocked), pulseaudio (ALSA + null fallback), dunst
#
# Writes /run/user/1000/hobbyos-session.env atomically so XSESSION.BIN and
# user apps inherit DBUS_SESSION_BUS_ADDRESS, PULSE_SERVER, XDG_RUNTIME_DIR,
# GNOME_KEYRING_CONTROL, and VK_ADD_DRIVER_FILES.
#
# Usage:
#   hobbyos-session-services.sh [--oneshot] [--no-stay]
set -u

export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:/APPS:/TOOLS:/"
DISPLAY="${DISPLAY:-:0}"
export DISPLAY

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
HBRDP_MANAGED=0
HBRDP_BIN=""
HBRDP_DIR=""
HBRDP_WWW=""
HBRDP_HOME=""
HBRDP_PID=""
HBRDP_START_SEC=0

log() {
  printf '[SERVICES] %s\n' "$*"
}

wait_path() {
  local p="$1" max_iters="${2:-15}" i=0
  while [ "$i" -lt "$max_iters" ]; do
    [ -e "$p" ] && return 0
    sleep 0.2
    i=$((i + 1))
  done
  return 1
}

start_hbrdpd() {
  [ -n "$HBRDP_BIN" ] || return 1
  HBRDP_START_SEC="$SECONDS"
  (
    printf '%s\n' -900 > /proc/self/oom_score_adj 2>/dev/null || true
    export DISPLAY="$DISPLAY" HOME="$HBRDP_HOME"
    exec "$HBRDP_BIN" \
      --http-port 8080 --https-port 8443 \
      --auth-db "$HBRDP_DIR/auth.db" \
      --www-dir "$HBRDP_WWW" \
      >>/var/log/hobbyos-hbrdpd.log 2>&1
  ) &
  HBRDP_PID=$!
  printf '%s\n' "$HBRDP_PID" > /run/hbrdpd.pid
  log "hbrdpd ready (pid=$HBRDP_PID bin=$HBRDP_BIN www=$HBRDP_WWW http=8080 https=8443)"
  return 0
}

cleanup() {
  STOPPING=1
  log "stopping desktop services"
  [ -n "$SLEEP_PID" ] && kill -TERM "$SLEEP_PID" 2>/dev/null || true
  [ -n "$HBRDP_PID" ] && kill -TERM "$HBRDP_PID" 2>/dev/null || true
  for pid in ${CHILD_PIDS[@]+"${CHILD_PIDS[@]}"}; do
    kill -TERM "$pid" 2>/dev/null || true
  done
  sleep 0.2
  [ -n "$SLEEP_PID" ] && kill -KILL "$SLEEP_PID" 2>/dev/null || true
  [ -n "$HBRDP_PID" ] && kill -KILL "$HBRDP_PID" 2>/dev/null || true
  for pid in ${CHILD_PIDS[@]+"${CHILD_PIDS[@]}"}; do
    kill -KILL "$pid" 2>/dev/null || true
  done
  [ "$HBRDP_MANAGED" -ne 0 ] && rm -f /run/hbrdpd.pid
  exit 0
}
trap cleanup TERM INT HUP

# Prepare runtime directories with proper ownership
mkdir -p /run/dbus /run/cups /var/run /tmp /tmp/.X11-unix /dev/shm "$RUNTIME_DIR" "$PULSE_DIR" \
         /home/hobby/.config /home/hobby/.cache /home/hobby/.local/share/keyrings
chmod 1777 /tmp /tmp/.X11-unix /dev/shm 2>/dev/null || true
chmod 0755 /run/dbus /run/cups 2>/dev/null || true
chown -R 1000:1000 "$RUNTIME_DIR" /home/hobby/.config /home/hobby/.cache /home/hobby/.local 2>/dev/null || true
chmod 0700 "$RUNTIME_DIR" "$PULSE_DIR" 2>/dev/null || true

# 1. System D-Bus (/run/dbus/system_bus_socket)
if [ ! -S /run/dbus/system_bus_socket ] && command -v dbus-daemon >/dev/null 2>&1; then
  rm -f /run/dbus/pid /run/dbus/system_bus_socket
  dbus-daemon --system --nofork --nopidfile >/var/log/hobbyos-dbus-sys.log 2>&1 &
  CHILD_PIDS+=($!)
  if wait_path /run/dbus/system_bus_socket 15; then
    log "system dbus ready (/run/dbus/system_bus_socket)"
  else
    log "WARN: system dbus socket did not appear within 3s"
  fi
fi

# 2. CUPS print daemon (localhost:631 + /run/cups/cups.sock)
if command -v cupsd >/dev/null 2>&1; then
  if [ ! -S /run/cups/cups.sock ]; then
    cupsd -f -c /etc/cups/cupsd.conf >/var/log/hobbyos-cupsd.log 2>&1 &
    CHILD_PIDS+=($!)
    wait_path /run/cups/cups.sock 10 && log "cupsd ready (/run/cups/cups.sock)" || true
  fi
fi

# 3. Cron daemon (for periodic Google Chrome auto-updates)
if command -v cron >/dev/null 2>&1; then
  if [ ! -f /var/run/crond.pid ]; then
    cron -f >/var/log/hobbyos-cron.log 2>&1 &
    CHILD_PIDS+=($!)
    log "cron started"
  fi
fi

# 3a. OpenSSH server (sshd, port 22, key-only).  hobbyos-sshd-start generates
# the RSA/ECDSA/Ed25519 host keys on first start and runs sshd in the
# foreground with logs on stderr.
if [ -x /usr/local/sbin/hobbyos-sshd-start ]; then
  if [ -r /run/sshd.pid ] && kill -0 "$(cat /run/sshd.pid 2>/dev/null)" 2>/dev/null; then
    log "sshd already running (pid=$(cat /run/sshd.pid 2>/dev/null))"
  else
    /usr/local/sbin/hobbyos-sshd-start >>/var/log/hobbyos-sshd.log 2>&1 &
    CHILD_PIDS+=($!)
    log "sshd starting (log /var/log/hobbyos-sshd.log)"
  fi
fi

# 3b. HobbyOS Remote Desktop daemon (hbrdpd on HTTP 8080 / HTTPS 8443)
if [ "${XSESS_NO_HBRDP:-0}" != "1" ]; then
  hbrdp_running=0
  if [ -r /run/hbrdpd.pid ]; then
    hbrdp_old_pid="$(cat /run/hbrdpd.pid 2>/dev/null || true)"
    if [ -n "$hbrdp_old_pid" ] && kill -0 "$hbrdp_old_pid" 2>/dev/null; then
      hbrdp_running=1
      log "hbrdpd already running (pid=$hbrdp_old_pid)"
    else
      rm -f /run/hbrdpd.pid
    fi
  fi
  if [ "$hbrdp_running" -eq 0 ]; then
    hbrdp_bin=""
    for cand in /opt/hbrdp/hbrdpd /EXT/hbrdp/hbrdpd /CP/EXT/hbrdp/hbrdpd; do
      if [ -x "$cand" ]; then
        hbrdp_bin="$cand"
        break
      fi
    done
    if [ -n "$hbrdp_bin" ]; then
      hbrdp_dir="$(dirname "$hbrdp_bin")"
      hbrdp_www="$hbrdp_dir/www"
      if [ ! -d "$hbrdp_www" ]; then
        for wcand in /opt/hbrdp/www /EXT/hbrdp/www /CP/EXT/hbrdp/www; do
          if [ -d "$wcand" ]; then
            hbrdp_www="$wcand"
            break
          fi
        done
      fi
      HBRDP_BIN="$hbrdp_bin"
      HBRDP_DIR="$hbrdp_dir"
      HBRDP_WWW="$hbrdp_www"
      HBRDP_HOME="$(dirname "$hbrdp_dir")"
      HBRDP_MANAGED=1
      : > /var/log/hobbyos-hbrdpd.log
      start_hbrdpd || true
    fi
  fi
else
  log "hbrdpd disabled (XSESS_NO_HBRDP=1)"
fi

# 4. Session D-Bus (as uid=1000 hobby on /run/user/1000/bus)
if [ ! -S "$SESSION_BUS_SOCK" ] && command -v dbus-daemon >/dev/null 2>&1; then
  rm -f "$SESSION_BUS_SOCK"
  /usr/local/bin/hobbyos-run-as-hobby \
    dbus-daemon --session --address="$SESSION_BUS_ADDR" --nofork --nopidfile &
  CHILD_PIDS+=($!)
  if wait_path "$SESSION_BUS_SOCK" 15; then
    log "session dbus ready ($SESSION_BUS_ADDR)"
  else
    log "WARN: session dbus socket did not appear within 3s"
  fi
fi

# 5. GNOME Keyring (org.freedesktop.secrets unlocked for Chrome os_crypt)
GNOME_KEYRING_CONTROL=""
if command -v gnome-keyring-daemon >/dev/null 2>&1; then
  # Pre-seed an empty login keyring password unlock so Chrome never falls back to basic store
  gk_out="$(printf 'hobby\n' | \
    DBUS_SESSION_BUS_ADDRESS="$SESSION_BUS_ADDR" \
    XDG_RUNTIME_DIR="$RUNTIME_DIR" \
    timeout 5 /usr/local/bin/hobbyos-run-as-hobby \
    gnome-keyring-daemon --unlock --daemonize --components=secrets 2>/dev/null || true)"
  if [ -z "$gk_out" ]; then
    gk_out="$(DBUS_SESSION_BUS_ADDRESS="$SESSION_BUS_ADDR" \
      XDG_RUNTIME_DIR="$RUNTIME_DIR" \
      timeout 5 /usr/local/bin/hobbyos-run-as-hobby \
      gnome-keyring-daemon --start --daemonize --components=secrets 2>/dev/null || true)"
  fi
  GNOME_KEYRING_CONTROL="$(printf '%s\n' "$gk_out" | sed -n 's/^GNOME_KEYRING_CONTROL=//p' | head -1)"
  log "gnome-keyring-daemon started (control=${GNOME_KEYRING_CONTROL:-default})"
fi

# 6. PulseAudio (multi-tab 48kHz audio mixing + live ALSA bridge to HobbyOS /dev/snd/pcmC0D0p)
if command -v pulseaudio >/dev/null 2>&1; then
  if [ ! -S "$PULSE_SOCK" ]; then
    rm -f "$PULSE_SOCK" "$PULSE_DIR/pid"
    DBUS_SESSION_BUS_ADDRESS="$SESSION_BUS_ADDR" \
    XDG_RUNTIME_DIR="$RUNTIME_DIR" \
    PULSE_RUNTIME_PATH="$PULSE_DIR" \
    /usr/local/bin/hobbyos-run-as-hobby \
    pulseaudio -n -F /etc/pulse/hobbyos-default.pa \
      --daemonize=no --exit-idle-time=-1 --disallow-exit >/var/log/hobbyos-pulse.log 2>&1 &
    CHILD_PIDS+=($!)
    if wait_path "$PULSE_SOCK" 15; then
      log "pulseaudio ready ($PULSE_SOCK)"
      if [ -e /dev/snd/pcmC0D0p ] && command -v parec >/dev/null 2>&1 && command -v aplay >/dev/null 2>&1; then
        DBUS_SESSION_BUS_ADDRESS="$SESSION_BUS_ADDR" \
        XDG_RUNTIME_DIR="$RUNTIME_DIR" \
        PULSE_SERVER="unix:$PULSE_SOCK" \
        /usr/local/bin/hobbyos-run-as-hobby \
        bash -c 'exec parec --device=hobbyos_alsa.monitor --rate=48000 --channels=2 --format=s16le --latency-msec=40 | exec aplay -q -D plughw:0,0 -t raw -f S16_LE -r 48000 -c 2' \
          >/var/log/hobbyos-alsa-bridge.log 2>&1 &
        CHILD_PIDS+=($!)
        log "pulseaudio ALSA bridge started (hobbyos_alsa -> plughw:0,0)"
      fi
    else
      log "WARN: pulseaudio socket did not appear within 3s (non-fatal)"
    fi
  fi
fi

# 7. Dunst notification daemon (org.freedesktop.Notifications)
if command -v dunst >/dev/null 2>&1 && [ -e "$SESSION_BUS_SOCK" ]; then
  DBUS_SESSION_BUS_ADDRESS="$SESSION_BUS_ADDR" \
  XDG_RUNTIME_DIR="$RUNTIME_DIR" \
  DISPLAY="$DISPLAY" \
  /usr/local/bin/hobbyos-run-as-hobby \
  dunst -conf /etc/dunst/dunstrc >/dev/null 2>&1 &
  CHILD_PIDS+=($!)
  log "dunst notification daemon started"
fi

# 8. Vulkan ICD discovery
VK_ADD_DRIVER_FILES=""
if [ -d /usr/local/share/vulkan/icd.d ]; then
  for f in /usr/local/share/vulkan/icd.d/*.json; do
    [ -f "$f" ] || continue
    VK_ADD_DRIVER_FILES="${VK_ADD_DRIVER_FILES:+${VK_ADD_DRIVER_FILES}:}${f}"
  done
fi

# 9. Atomically publish session environment file for XSESSION.BIN & user clients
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
  [ -n "$GNOME_KEYRING_CONTROL" ] && printf 'GNOME_KEYRING_CONTROL=%s\n' "$GNOME_KEYRING_CONTROL"
  [ -n "$VK_ADD_DRIVER_FILES" ] && printf 'VK_ADD_DRIVER_FILES=%s\n' "$VK_ADD_DRIVER_FILES"
} > "$ENV_TMP"
chmod 0644 "$ENV_TMP"
chown 1000:1000 "$ENV_TMP" 2>/dev/null || true
mv -f "$ENV_TMP" "$ENV_FILE"
log "session services ready (env=$ENV_FILE)"

if [ "$STAY_ALIVE" -eq 0 ]; then
  exit 0
fi

# Supervise background services (and restart hbrdpd on unexpected exit) until
# SIGTERM from XSESSION.BIN. Avoids periodic idle fork churn.
HBRDP_BACKOFF=2
while [ "$STOPPING" -eq 0 ]; do
  if [ "$HBRDP_MANAGED" -ne 0 ]; then
    if [ -n "$HBRDP_PID" ]; then
      wait "$HBRDP_PID"
      hbrdp_rc=$?
      [ "$STOPPING" -ne 0 ] && break
      rm -f /run/hbrdpd.pid
      uptime_sec=$((SECONDS - HBRDP_START_SEC))
      if [ "$uptime_sec" -ge 60 ]; then
        HBRDP_BACKOFF=2
      fi
      log "WARN: hbrdpd pid=$HBRDP_PID exited rc=$hbrdp_rc after ${uptime_sec}s; restarting in ${HBRDP_BACKOFF}s"
      HBRDP_PID=""
    fi
    sleep "$HBRDP_BACKOFF" &
    SLEEP_PID=$!
    wait "$SLEEP_PID" || true
    SLEEP_PID=""
    [ "$STOPPING" -ne 0 ] && break
    if [ "$HBRDP_BACKOFF" -lt 5 ]; then
      HBRDP_BACKOFF=5
    elif [ "$HBRDP_BACKOFF" -lt 10 ]; then
      HBRDP_BACKOFF=10
    fi
    start_hbrdpd || true
  else
    sleep 3600 &
    SLEEP_PID=$!
    wait "$SLEEP_PID" || true
    SLEEP_PID=""
  fi
done
EOF
  chmod 0755 "$root/usr/local/libexec/hobbyos-session-services.sh"
}

verify_ext2_image() {
  local img="$1"
  local arch="$2"

  log "verifying $img with e2fsck -fn"
  e2fsck -fn "$img" >/dev/null

  log "verifying ext2 superblock features match HobbyOS RW allowlist"
  local features
  features="$(dumpe2fs -h "$img" 2>/dev/null | sed -n 's/^Filesystem features: *//p')"
  log "  features ($arch): $features"

  # HobbyOS ext2.c RW contract (src/include/ext2.h):
  #   INCOMPAT allowed for RW: filetype ONLY (extents makes it RO; anything else refuses mount)
  #   RO_COMPAT allowed for RW: sparse_super, large_file ONLY
  #   COMPAT disallowed: dir_index, has_journal, ext_attr, resize_inode
  local bad=""
  for f in $features; do
    case "$f" in
      filetype|sparse_super|large_file) ;;
      *) bad="$bad $f" ;;
    esac
  done
  if [ -n "$bad" ]; then
    echo "mk_debian13_rootfs: FATAL unsupported ext2 features for HobbyOS RW mount:$bad" >&2
    exit 1
  fi

  local isz bs
  isz="$(dumpe2fs -h "$img" 2>/dev/null | sed -n 's/^Inode size: *//p')"
  bs="$(dumpe2fs -h "$img" 2>/dev/null | sed -n 's/^Block size: *//p')"
  [ "$bs" = "4096" ] || { echo "mk_debian13_rootfs: FATAL block size=$bs (want 4096)" >&2; exit 1; }
  [ "$isz" = "256" ] || [ "$isz" = "128" ] || { echo "mk_debian13_rootfs: FATAL inode size=$isz" >&2; exit 1; }

  # Verify critical metadata inside the ext2 image via debugfs
  local sudo_mode hobby_uid dev_fd_stat
  sudo_mode="$(debugfs -R 'stat /usr/bin/sudo' "$img" 2>/dev/null | sed -n 's/.*Mode: *\([0-7]*\).*/\1/p' | head -1)"
  if [ "$sudo_mode" != "04755" ]; then
    echo "mk_debian13_rootfs: FATAL /usr/bin/sudo mode=$sudo_mode (want 04755)" >&2
    exit 1
  fi
  hobby_uid="$(debugfs -R 'stat /home/hobby' "$img" 2>/dev/null | sed -n 's/.*User: *\([0-9]*\).*/\1/p' | head -1)"
  if [ "$hobby_uid" != "1000" ]; then
    echo "mk_debian13_rootfs: FATAL /home/hobby uid=$hobby_uid (want 1000)" >&2
    exit 1
  fi
  dev_fd_stat="$(debugfs -R 'stat /dev/fd' "$img" 2>/dev/null || true)"
  if ! printf '%s\n' "$dev_fd_stat" | grep -q 'Type: symlink'; then
    echo "mk_debian13_rootfs: FATAL /dev/fd is not a symlink in ext2 image" >&2
    exit 1
  fi
  for must in /etc/apt/apt.conf.d/50unattended-upgrades /usr/local/sbin/hobbyos-chrome-autoupdate /usr/local/libexec/hobbyos-session-services.sh /usr/local/bin/hobbyos-run-as-hobby /usr/local/bin/hobbyos-launch-chrome /usr/local/bin/hobbyos-launch-steam /usr/local/bin/hobbyos-install-chrome /usr/local/bin/hobbyos-install-steam /usr/local/bin/uname /usr/bin/xterm /etc/fonts/local.conf /etc/profile.d/hobbyos-path.sh /dev/shm /etc/sudoers.d/hobby /usr/sbin/sshd /usr/lib/openssh/sshd-session /usr/lib/openssh/sshd-auth /etc/ssh/sshd_config /usr/local/sbin/hobbyos-sshd-start /usr/bin/ssh-copy-id; do
    debugfs -R "stat $must" "$img" 2>&1 | grep -q 'Inode:' || {
      echo "mk_debian13_rootfs: FATAL missing $must in ext2 image" >&2
      exit 1
    }
  done
  log "  ext2 metadata verification PASSED (sudo=04755, hobby=1000, /dev/fd symlink, configs present)"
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
  CURRENT_WORKDIR=""
  CURRENT_ROOTFS=""
}
trap cleanup_current EXIT

build_arch() {
  local arch="$1"
  local verify_deb="$2"
  local workdir
  workdir="$(mktemp -d "${OUT_DIR}/.work-${arch}-XXXXXX")"
  local rootfs="$workdir/rootfs"
  local copied_qemu=0
  CURRENT_WORKDIR="$workdir"
  CURRENT_ROOTFS="$rootfs"

  log "=== Building Debian 13 (Trixie) rootfs for arch=$arch (host=$HOST_ARCH) ==="
  mkdir -p "$rootfs"

  if [ "$arch" = "$HOST_ARCH" ]; then
    debootstrap --arch="$arch" --variant=minbase --include=ca-certificates,gnupg,apt-utils \
      trixie "$rootfs" "$MIRROR"
  else
    if [ "$arch" = "arm64" ]; then
      if [ ! -e /proc/sys/fs/binfmt_misc/qemu-aarch64 ] && [ ! -x /usr/bin/qemu-aarch64-static ]; then
        echo "mk_debian13_rootfs: need qemu-user-static / binfmt_misc for foreign arm64 build" >&2
        exit 1
      fi
      debootstrap --arch=arm64 --foreign --variant=minbase --include=ca-certificates,gnupg,apt-utils \
        trixie "$rootfs" "$MIRROR"
      # Copy static qemu binary into chroot if binfmt_misc lacks fix-binary (F) flag
      if ! grep -q 'flags:.*F' /proc/sys/fs/binfmt_misc/qemu-aarch64 2>/dev/null; then
        local qbin
        qbin="$(readlink -f /usr/bin/qemu-aarch64-static 2>/dev/null || readlink -f /usr/bin/qemu-aarch64)"
        cp -f "$qbin" "$rootfs/usr/bin/qemu-aarch64-static"
        chmod 0755 "$rootfs/usr/bin/qemu-aarch64-static"
        copied_qemu=1
      fi
      log "running debootstrap --second-stage for arm64"
      chroot "$rootfs" /debootstrap/debootstrap --second-stage
    else
      echo "mk_debian13_rootfs: unsupported cross arch=$arch on host=$HOST_ARCH" >&2
      exit 1
    fi
  fi

  # Prevent maintainer scripts from starting host-visible daemons during build
  cat > "$rootfs/usr/sbin/policy-rc.d" <<'EOF'
#!/bin/sh
exit 101
EOF
  chmod 0755 "$rootfs/usr/sbin/policy-rc.d"

  write_rootfs_configs "$rootfs" "$arch"

  mount_chroot_fs "$rootfs"

  log "updating APT and installing full Chrome + Desktop Services closure ($arch)"
  chroot "$rootfs" /usr/bin/env -i \
    HOME=/root TERM=xterm PATH=/usr/sbin:/usr/bin:/sbin:/bin \
    DEBIAN_FRONTEND=noninteractive LANG=C.UTF-8 \
    /bin/bash -euo pipefail -c "
      apt-get update
      apt-get install -y --no-install-recommends ${ALL_PKGS[*]}
      # Configure en_US.UTF-8 locale
      sed -i 's/^# *en_US.UTF-8 UTF-8/en_US.UTF-8 UTF-8/' /etc/locale.gen
      locale-gen en_US.UTF-8
      update-locale LANG=en_US.UTF-8
      # Ensure system groups exist (with -r so they never claim GID 1000!) and create uid=1000 hobby user
      for g in audio video render sudo; do getent group \"\$g\" >/dev/null || groupadd -r \"\$g\"; done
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
      # Ensure _apt cache partial ownership is intact for apt sandbox drop
      mkdir -p /var/cache/apt/archives/partial
      chown _apt:root /var/cache/apt/archives/partial 2>/dev/null || true
      chmod 0700 /var/cache/apt/archives/partial
      # Prepare user dirs & build fontconfig cache so first boot is instant
      mkdir -p /home/hobby/.config /home/hobby/.cache /home/hobby/.local/share/keyrings /home/hobby/.icewm /run/user/1000
      chown -R 1000:1000 /home/hobby /run/user/1000
      chmod 0700 /run/user/1000
      fc-cache -f
      # Clean downloaded .debs (keep apt lists optional? clean lists to keep image clean & reproducible)
      apt-get clean
    "

  # OpenSSH 10.6p2 payload + /etc/ssh configs + sshd/user wiring (shared stager;
  # also used by the native rootfs tree and the Steam rootfs builder).
  bash "$REPO_ROOT/tools/openssh/stage-openssh-rootfs.sh" --root "$rootfs" --arch "$arch" || {
    echo "mk_debian13_rootfs: FATAL OpenSSH staging failed" >&2
    exit 1
  }

  # Optional dry-run dependency verification against official Google Chrome .deb
  local deb_verify_status="skipped"
  if [ -n "$verify_deb" ] && [ -f "$verify_deb" ]; then
    log "verifying official Chrome .deb dependency closure inside $arch chroot: $verify_deb"
    cp -f "$verify_deb" "$rootfs/tmp/chrome_verify.deb"
    chroot "$rootfs" /usr/bin/env -i \
      HOME=/root PATH=/usr/sbin:/usr/bin:/sbin:/bin DEBIAN_FRONTEND=noninteractive \
      /bin/bash -euo pipefail -c '
        apt-get install --simulate -y /tmp/chrome_verify.deb > /tmp/chrome_sim.log 2>&1
        cat /tmp/chrome_sim.log | tail -n 15
        # Assert zero additional Debian packages are needed (0 newly installed beyond google-chrome-stable itself)
        if ! grep -q "1 upgraded\|1 newly installed" /tmp/chrome_sim.log; then
          echo "ERROR: unexpected apt simulate output" >&2
          cat /tmp/chrome_sim.log >&2
          exit 1
        fi
        # Ensure no missing/broken deps
        if grep -qiE "unmet dependencies|broken packages|not going to be installed" /tmp/chrome_sim.log; then
          echo "ERROR: unmet Chrome dependencies!" >&2
          cat /tmp/chrome_sim.log >&2
          exit 1
        fi
      '
    local extra_deps
    extra_deps="$(grep -E '^[0-9]+ upgraded,' "$rootfs/tmp/chrome_sim.log" | head -1)"
    log "  Chrome .deb dependency simulation ($arch): $extra_deps"
    deb_verify_status="passed ($extra_deps)"
    rm -f "$rootfs/tmp/chrome_verify.deb" "$rootfs/tmp/chrome_sim.log"
  fi

  # Collect package list & glibc version before unmounting
  local glibc_ver pkg_count
  glibc_ver="$(chroot "$rootfs" dpkg-query -W -f='${Version}' libc6)"
  pkg_count="$(chroot "$rootfs" dpkg-query -W -f='${Package}\n' | wc -l | tr -d ' ')"
  chroot "$rootfs" dpkg-query -W -f='${Package}\t${Version}\t${Architecture}\n' | sort > "$workdir/packages.tsv"
  log "installed $pkg_count packages (libc6=$glibc_ver) for $arch"

  umount_chroot_fs "$rootfs"

  # Remove build-only helpers
  rm -f "$rootfs/usr/sbin/policy-rc.d"
  if [ "$copied_qemu" -eq 1 ]; then
    rm -f "$rootfs/usr/bin/qemu-aarch64-static"
  fi
  rm -rf "$rootfs/var/lib/apt/lists/"* "$rootfs/tmp/"* "$rootfs/var/tmp/"*

  # Populate static /dev mountpoints & symlinks needed on HobbyOS boot
  rm -rf "$rootfs/dev/"*
  mkdir -p "$rootfs/dev/shm" "$rootfs/dev/pts" "$rootfs/proc" "$rootfs/sys" \
           "$rootfs/tmp/.X11-unix" "$rootfs/run/dbus" "$rootfs/run/cups" \
           "$rootfs/run/user/1000" "$rootfs/boot" "$rootfs/EXT"
  chmod 1777 "$rootfs/dev/shm" "$rootfs/tmp" "$rootfs/tmp/.X11-unix"
  chmod 0755 "$rootfs/run/dbus" "$rootfs/run/cups"
  chown 1000:1000 "$rootfs/run/user/1000"
  chmod 0700 "$rootfs/run/user/1000"
  ln -sfn /proc/self/fd "$rootfs/dev/fd"
  ln -sfn /proc/self/fd/0 "$rootfs/dev/stdin"
  ln -sfn /proc/self/fd/1 "$rootfs/dev/stdout"
  ln -sfn /proc/self/fd/2 "$rootfs/dev/stderr"

  # Re-assert custom configs in case package postinst touched cupsd.conf/50unattended-upgrades
  write_rootfs_configs "$rootfs" "$arch"

  # Compute required ext2 image size (used + 35% ext2 overhead + FREE_HEADROOM_MB)
  local used_mb size_mb blocks
  used_mb="$(du -sm "$rootfs" | awk '{print $1}')"
  local needed_mb=$(( (used_mb * 135) / 100 + FREE_HEADROOM_MB ))
  size_mb="$MIN_SIZE_MB"
  if [ "$needed_mb" -gt "$size_mb" ]; then
    size_mb="$needed_mb"
  fi
  # Align to 16 MiB
  size_mb=$(( ((size_mb + 15) / 16) * 16 ))
  blocks=$(( size_mb * 256 ))  # 4096-byte blocks per MiB = 256

  local out_ext2="$OUT_DIR/debian13-${arch}-rootfs.ext2"
  local out_ext2_tmp="${out_ext2}.tmp"
  rm -f "$out_ext2_tmp"
  truncate -s "${size_mb}M" "$out_ext2_tmp"

  log "creating HobbyOS RW ext2 image (${size_mb} MiB, content=${used_mb} MiB): $out_ext2"
  mke2fs -t ext2 -b 4096 -I 256 \
    -O filetype,sparse_super,large_file,^dir_index,^resize_inode,^ext_attr \
    -m 0 -L HOBBYROOT -F -q \
    -d "$rootfs" \
    "$out_ext2_tmp" "$blocks"

  verify_ext2_image "$out_ext2_tmp" "$arch"
  mv -f "$out_ext2_tmp" "$out_ext2"

  local out_ext2_zst=""
  if command -v zstd >/dev/null 2>&1; then
    out_ext2_zst="${out_ext2}.zst"
    log "compressing ext2 image -> $out_ext2_zst"
    zstd -T0 -3 -f -q "$out_ext2" -o "$out_ext2_zst"
  fi

  local out_tar=""
  if [ "$MAKE_TARBALL" -eq 1 ]; then
    if command -v zstd >/dev/null 2>&1; then
      out_tar="$OUT_DIR/debian13-${arch}-rootfs.tar.zst"
      log "creating rootfs archive -> $out_tar"
      tar --numeric-owner --xattrs -C "$rootfs" -cf - . | zstd -T0 -3 -f -q -o "$out_tar"
    else
      out_tar="$OUT_DIR/debian13-${arch}-rootfs.tar.gz"
      log "creating rootfs archive -> $out_tar"
      tar --numeric-owner -C "$rootfs" -czf "$out_tar" .
    fi
  fi

  # Write checksums and JSON manifest
  local sha_file="$OUT_DIR/debian13-${arch}-rootfs.sha256"
  (
    cd "$OUT_DIR"
    local files=("$(basename "$out_ext2")")
    [ -n "$out_ext2_zst" ] && files+=("$(basename "$out_ext2_zst")")
    [ -n "$out_tar" ] && files+=("$(basename "$out_tar")")
    sha256sum "${files[@]}" > "$sha_file"
  )

  local features_str ext2_sha
  features_str="$(dumpe2fs -h "$out_ext2" 2>/dev/null | sed -n 's/^Filesystem features: *//p')"
  ext2_sha="$(sha256sum "$out_ext2" | awk '{print $1}')"

  python3 - "$OUT_DIR/debian13-${arch}-manifest.json" "$workdir/packages.tsv" \
    "$arch" "$glibc_ver" "$pkg_count" "$used_mb" "$size_mb" "$features_str" \
    "$ext2_sha" "$deb_verify_status" "$out_ext2" "$out_ext2_zst" "$out_tar" <<'PY'
import json, os, sys, time
(manifest_path, pkg_tsv, arch, glibc_ver, pkg_count, used_mb, size_mb,
 features, ext2_sha, deb_verify, out_ext2, out_ext2_zst, out_tar) = sys.argv[1:]
pkgs = []
with open(pkg_tsv) as f:
    for line in f:
        p, v, a = line.rstrip("\n").split("\t")
        pkgs.append({"package": p, "version": v, "arch": a})
doc = {
    "distro": "debian-13-trixie",
    "arch": arch,
    "built_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
    "libc6_version": glibc_ver,
    "package_count": int(pkg_count),
    "content_mb": int(used_mb),
    "ext2_size_mb": int(size_mb),
    "ext2_features": features.split(),
    "ext2_path": out_ext2,
    "ext2_sha256": ext2_sha,
    "ext2_zst_path": out_ext2_zst or None,
    "ext2_zst_bytes": os.path.getsize(out_ext2_zst) if out_ext2_zst and os.path.exists(out_ext2_zst) else None,
    "tar_path": out_tar or None,
    "tar_bytes": os.path.getsize(out_tar) if out_tar and os.path.exists(out_tar) else None,
    "chrome_deb_dep_verify": deb_verify,
    "packages": pkgs,
}
with open(manifest_path, "w") as f:
    json.dump(doc, f, indent=2)
PY

  log "DONE ($arch): $out_ext2 (${size_mb} MiB, content=${used_mb} MiB, sha256=${ext2_sha:0:16}...)"
  cleanup_current
}

case "$ARCH_MODE" in
  amd64) build_arch amd64 "$VERIFY_DEB_AMD64" ;;
  arm64) build_arch arm64 "$VERIFY_DEB_ARM64" ;;
  both)
    build_arch amd64 "$VERIFY_DEB_AMD64"
    build_arch arm64 "$VERIFY_DEB_ARM64"
    ;;
  *)
    echo "mk_debian13_rootfs: --arch must be amd64, arm64, or both (got: $ARCH_MODE)" >&2
    exit 2
    ;;
esac
