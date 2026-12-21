#!/usr/bin/env bash
# stage-openssh-rootfs.sh - install the HobbyOS OpenSSH 10.6p2 server + client
# into a rootfs staging tree (native obj/<arch>/rootfs_stage or a Debian 13
# rootfs chroot directory).
#
# Usage:
#   bash tools/openssh/stage-openssh-rootfs.sh --root <root> --arch intel|arm [--authorized-keys FILE] [--no-xstart]
# Env:
#   OPENSSH_TARBALL  override payload tarball path
#   OPENSSH_SKIP_SHA=1 skip checksum verification (development only)
set -euo pipefail

ROOT=""
ARCH="intel"
AUTHORIZED_KEYS=""
NO_XSTART=0
while [ $# -gt 0 ]; do
  case "$1" in
    --root) ROOT="${2:-}"; shift 2 ;;
    --arch) ARCH="${2:-}"; shift 2 ;;
    --authorized-keys) AUTHORIZED_KEYS="${2:-}"; shift 2 ;;
    --no-xstart) NO_XSTART=1; shift ;;
    -h|--help) sed -n '2,12p' "$0"; exit 0 ;;
    *) echo "stage-openssh-rootfs: unknown argument: $1" >&2; exit 2 ;;
  esac
done

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
VERSION="10.6p2"
SSH_DIR="$REPO_ROOT/tools/openssh"

case "$ARCH" in
  intel|amd64) DEBARCH=amd64 ;;
  arm|arm64) DEBARCH=arm64 ;;
  *) echo "stage-openssh-rootfs: unsupported arch: $ARCH" >&2; exit 2 ;;
esac

TARBALL="${OPENSSH_TARBALL:-$REPO_ROOT/third_party/openssh/hobbyos-openssh-${VERSION}-${DEBARCH}.tar.xz}"

if [ -z "$ROOT" ]; then
  echo "stage-openssh-rootfs: --root <rootfs_stage> is required" >&2
  exit 2
fi
if [ ! -d "$ROOT" ]; then
  echo "stage-openssh-rootfs: rootfs stage directory not found: $ROOT" >&2
  exit 1
fi
if [ ! -f "$TARBALL" ]; then
  echo "[openssh] ARCH=$ARCH: no $DEBARCH payload at $TARBALL; skipping OpenSSH staging"
  exit 0
fi

if [ "${OPENSSH_SKIP_SHA:-0}" != "1" ]; then
  sha_file="$REPO_ROOT/third_party/openssh/SHA256SUMS"
  base="$(basename "$TARBALL")"
  want="$(awk -v f="$base" '$2 == f || $2 == "*" f {print $1}' "$sha_file" 2>/dev/null | head -1)"
  if [ -z "$want" ]; then
    echo "stage-openssh-rootfs: no checksum entry for $base in $sha_file" >&2
    exit 1
  fi
  got="$(sha256sum "$TARBALL" | awk '{print $1}')"
  if [ "$got" != "$want" ]; then
    echo "stage-openssh-rootfs: SHA-256 mismatch for $base" >&2
    echo "  expected $want" >&2
    echo "  got      $got" >&2
    exit 1
  fi
fi

echo "[openssh] extracting $(basename "$TARBALL") -> $ROOT"
rm -rf "$ROOT/usr/lib/openssh"
tar -C "$ROOT" -xJf "$TARBALL"

install -d -m 0755 "$ROOT/etc/ssh" "$ROOT/usr/local/sbin" "$ROOT/usr/bin" \
  "$ROOT/usr/sbin" "$ROOT/usr/share/openssh" "$ROOT/home/hobby/.ssh"

# Configs: HobbyOS owns these files (key-only server, modern algorithms).
install -m 0644 "$SSH_DIR/conf/sshd_config" "$ROOT/etc/ssh/sshd_config"
install -m 0644 "$SSH_DIR/conf/ssh_config"  "$ROOT/etc/ssh/ssh_config"

# Wrappers and launcher.
install -m 0755 "$SSH_DIR/bin/hobbyos-sshd-start" "$ROOT/usr/local/sbin/hobbyos-sshd-start"
install -m 0755 "$SSH_DIR/bin/ssh-copy-id" "$ROOT/usr/bin/ssh-copy-id"

# moduli may be absent from older payloads; keep whatever tar/upstream shipped.
if [ ! -f "$ROOT/etc/ssh/moduli" ]; then
  echo "stage-openssh-rootfs: WARNING: payload did not contain /etc/ssh/moduli" >&2
fi

# ---- /etc/passwd, /etc/group, /etc/shadow (defensive, idempotent) ----------
# HobbyOS has no user password database; "hobby" is the single desktop/SSH
# login (uid 1000, Bash) and "sshd" is OpenSSH's unprivileged privsep user.
mkdir -p "$ROOT/etc"
touch "$ROOT/etc/passwd" "$ROOT/etc/group"
if ! grep -q '^root:' "$ROOT/etc/passwd"; then
  printf 'root:x:0:0:root:/root:/bin/sh\n_apt:x:65534:65534::/nonexistent:/usr/sbin/nologin\n' >> "$ROOT/etc/passwd"
fi
if ! grep -q '^root:' "$ROOT/etc/group"; then
  printf 'root:x:0:\n_apt:x:65534:\n' >> "$ROOT/etc/group"
fi
if ! grep -q '^hobby:' "$ROOT/etc/passwd"; then
  printf 'hobby:x:1000:1000:HobbyOS user:/home/hobby:/bin/bash\n' >> "$ROOT/etc/passwd"
fi
if ! grep -q '^sshd:' "$ROOT/etc/passwd"; then
  printf 'sshd:x:105:105:sshd privilege separation:/run/sshd:/usr/sbin/nologin\n' >> "$ROOT/etc/passwd"
fi
if ! grep -q '^hobby:' "$ROOT/etc/group"; then
  printf 'hobby:x:1000:\n' >> "$ROOT/etc/group"
fi
if ! grep -q '^sshd:' "$ROOT/etc/group"; then
  printf 'sshd:x:105:\n' >> "$ROOT/etc/group"
fi
if [ ! -e "$ROOT/etc/shadow" ]; then
  printf 'root:*:19000:0:99999:7:::\nhobby:*:19000:0:99999:7:::\nsshd:*:19000:0:99999:7:::\n' > "$ROOT/etc/shadow"
  chmod 0640 "$ROOT/etc/shadow"
else
  for u in hobby sshd; do
    if ! grep -q "^${u}:" "$ROOT/etc/shadow" 2>/dev/null; then
      printf '%s:*:19000:0:99999:7:::\n' "$u" >> "$ROOT/etc/shadow"
    fi
  done
fi

# The hobby login shell is /bin/bash.  Staged Debian bash lives at
# /usr/bin/bash on the native rootfs (merged-/usr package path), so provide
# the /bin/bash symlink when the rootfs does not already have one.
if [ ! -e "$ROOT/bin/bash" ] && [ -e "$ROOT/usr/bin/bash" ]; then
  mkdir -p "$ROOT/bin"
  ln -sf ../usr/bin/bash "$ROOT/bin/bash"
fi

# Secret/SSH permissions (StrictModes).
[ -f "$ROOT/etc/shadow" ] && chmod 0640 "$ROOT/etc/shadow"
[ -f "$ROOT/etc/gshadow" ] && chmod 0640 "$ROOT/etc/gshadow"
chmod 0755 "$ROOT/etc/ssh"
chmod 0755 "$ROOT/home/hobby"
chmod 0700 "$ROOT/home/hobby/.ssh"
[ -f "$ROOT/home/hobby/.ssh/authorized_keys" ] && chmod 0600 "$ROOT/home/hobby/.ssh/authorized_keys"
if [ -n "$AUTHORIZED_KEYS" ]; then
  [ -f "$AUTHORIZED_KEYS" ] || { echo "stage-openssh-rootfs: authorized keys file not found: $AUTHORIZED_KEYS" >&2; exit 1; }
  install -m 0600 "$AUTHORIZED_KEYS" "$ROOT/home/hobby/.ssh/authorized_keys"
fi
if [ "$(id -u)" -eq 0 ]; then
  chown 1000:1000 "$ROOT/home/hobby" "$ROOT/home/hobby/.ssh" 2>/dev/null || true
  [ -f "$ROOT/home/hobby/.ssh/authorized_keys" ] && \
    chown 1000:1000 "$ROOT/home/hobby/.ssh/authorized_keys" 2>/dev/null || true
fi

# ---- boot hook for native rootfs images ------------------------------------
# Debian rootfs images carry /usr/local/libexec/hobbyos-session-services.sh
# (the desktop services supervisor starts sshd there); the native HobbyOS
# rootfs uses /XSTART.TXT.  Never rewrite an existing XSTART.TXT.
if [ "$NO_XSTART" -eq 0 ] && [ ! -e "$ROOT/usr/local/libexec/hobbyos-session-services.sh" ]; then
  # Only emit the boot hook when the Linux userspace (Bash + glibc) is
  # actually staged; otherwise the image is a native-only rootfs and an
  # @root /bin/bash line would fail at boot.  Remove any stale OpenSSH line
  # if the userspace is absent.
  if [ ! -e "$ROOT/bin/bash" ] && [ ! -e "$ROOT/usr/bin/bash" ]; then
    echo "[openssh] skipping XSTART hook: no /bin/bash staged (Linux userspace absent)" >&2
    if [ -f "$ROOT/XSTART.TXT" ] && grep -qF "/usr/local/sbin/hobbyos-sshd-start" "$ROOT/XSTART.TXT"; then
      tmp="$ROOT/XSTART.TXT.openssh-tmp"
      awk '!/usr\/local\/sbin\/hobbyos-sshd-start/' "$ROOT/XSTART.TXT" > "$tmp" && \
        cat "$tmp" > "$ROOT/XSTART.TXT" && rm -f "$tmp"
    fi
  else
    # XSESSION's XSTART exec path does not honour #! scripts (a direct script
    # path faults in the kernel); always launch the launcher through Bash.
    line='@root /bin/bash /usr/local/sbin/hobbyos-sshd-start'
    if [ ! -f "$ROOT/XSTART.TXT" ]; then
      printf '%s\n' "$line" > "$ROOT/XSTART.TXT"
      chmod 0644 "$ROOT/XSTART.TXT"
    elif grep -qF "/bin/bash /usr/local/sbin/hobbyos-sshd-start" "$ROOT/XSTART.TXT"; then
      : # already correct
    elif grep -qF "/usr/local/sbin/hobbyos-sshd-start" "$ROOT/XSTART.TXT"; then
      # Upgrade a legacy direct-script line to the Bash-launched form.
      tmp="$ROOT/XSTART.TXT.openssh-tmp"
      awk '{ if ($0 == "@root /usr/local/sbin/hobbyos-sshd-start")
               print "@root /bin/bash /usr/local/sbin/hobbyos-sshd-start";
             else print }' "$ROOT/XSTART.TXT" > "$tmp" && \
        cat "$tmp" > "$ROOT/XSTART.TXT" && rm -f "$tmp"
    else
      printf '%s\n' "$line" >> "$ROOT/XSTART.TXT"
    fi
  fi
fi

# ---- payload completeness check -------------------------------------------
for f in \
  "$ROOT/usr/sbin/sshd" \
  "$ROOT/usr/lib/openssh/sshd-session" \
  "$ROOT/usr/lib/openssh/sshd-auth" \
  "$ROOT/usr/lib/openssh/sftp-server" \
  "$ROOT/usr/bin/ssh" \
  "$ROOT/usr/bin/ssh-keygen" \
  "$ROOT/usr/bin/ssh-copy-id" \
  "$ROOT/usr/share/openssh/ssh-copy-id" \
  "$ROOT/usr/local/sbin/hobbyos-sshd-start" \
  "$ROOT/etc/ssh/sshd_config" \
  "$ROOT/etc/ssh/ssh_config"; do
  if [ ! -f "$f" ]; then
    echo "stage-openssh-rootfs: staged tree is missing $f" >&2
    exit 1
  fi
done

if [ ! -e "$ROOT/bin/bash" ] && [ ! -e "$ROOT/usr/bin/bash" ]; then
  echo "[openssh] WARNING: /bin/bash not staged yet; user hobby's login shell requires Bash" >&2
fi

echo "[openssh] staged $(find "$ROOT/usr/sbin/sshd" "$ROOT/usr/lib/openssh" "$ROOT/usr/bin/ssh"* "$ROOT/usr/share/openssh" -type f 2>/dev/null | wc -l) OpenSSH files for $DEBARCH"
echo "[openssh] installed /usr/sbin/sshd, /usr/lib/openssh/{sshd-session,sshd-auth,sftp-server}, ssh client tools, ssh-copy-id"
echo "[openssh] installed /etc/ssh/{sshd_config,ssh_config,moduli}; user hobby (key-only, Bash); sshd privsep user"
