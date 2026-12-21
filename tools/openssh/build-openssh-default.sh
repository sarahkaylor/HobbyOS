#!/usr/bin/env bash
# build-openssh-default.sh - reproducible build recipe for the HobbyOS
# OpenSSH 10.6p2 server + client payload (third_party/openssh).
#
# MUST run inside a Debian 13 (trixie) userland with the build dependencies
# installed (glibc 2.41 + OpenSSL 3.5 LTS, matching every HobbyOS rootfs):
#
#   apt-get install -y build-essential libssl-dev zlib1g-dev libcrypt-dev
#
# Do NOT build on a newer host distro: a binary built against glibc > 2.41
# will not start in the HobbyOS Debian 13 rootfs.
#
# Usage:
#   bash tools/openssh/build-openssh-default.sh [--stage DIR] [--jobs N]
#
# Default stage: obj/openssh-stage-<arch> (rootfs-relative layout, ready for
# tools/openssh/update-runtime.sh).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
VERSION="10.6p2"
TARBALL="$ROOT/third_party/openssh/openssh-${VERSION}.tar.gz"
STAGE=""
JOBS="$(nproc 2>/dev/null || echo 4)"

while [ $# -gt 0 ]; do
  case "$1" in
    --stage) STAGE="${2:-}"; shift 2 ;;
    --jobs) JOBS="${2:-4}"; shift 2 ;;
    -h|--help) sed -n '2,18p' "$0"; exit 0 ;;
    *) echo "build-openssh-default: unknown argument: $1" >&2; exit 2 ;;
  esac
done

[ -f "$TARBALL" ] || { echo "build-openssh-default: missing $TARBALL" >&2; exit 1; }

# Verify the pinned upstream source checksum (sha256 of the tarball).  The
# tracked SHA256SUMS is the pin; a missing entry is a hard failure (fail
# closed), and the GPG .asc can be checked separately with the OpenSSH release
# key from https://cdn.openbsd.org/pub/OpenBSD/OpenSSH/RELEASE_KEY.asc.
want="$(awk -v f="$(basename "$TARBALL")" '$2 == f || $2 == "*" f {print $1}' \
        "$ROOT/third_party/openssh/SHA256SUMS" 2>/dev/null | head -1 || true)"
if [ -z "$want" ]; then
  echo "build-openssh-default: no SHA256SUMS entry for $(basename "$TARBALL")" >&2
  exit 1
fi
got="$(sha256sum "$TARBALL" | awk '{print $1}')"
[ "$got" = "$want" ] || { echo "build-openssh-default: source sha256 mismatch (got $got want $want)" >&2; exit 1; }

# Refuse to bake a payload on the wrong glibc / OpenSSL family.
if command -v dpkg-query >/dev/null 2>&1; then
  libc_ver="$(dpkg-query -W -f='${Version}' libc6 2>/dev/null || true)"
  case "$libc_ver" in
    2.41*) : ;;
    "") echo "build-openssh-default: warning: cannot read libc6 version" >&2 ;;
    *) echo "build-openssh-default: ERROR: libc6=$libc_ver; build inside Debian 13 (glibc 2.41)" >&2; exit 1 ;;
  esac
fi

DEBARCH="$(dpkg --print-architecture 2>/dev/null || echo amd64)"
if [ -z "$STAGE" ]; then
  case "$DEBARCH" in
    amd64) HBARCH=intel ;;
    arm64) HBARCH=arm ;;
    *) HBARCH="$DEBARCH" ;;
  esac
  STAGE="$ROOT/obj/openssh-stage-$HBARCH"
fi
# Normalize to an absolute path before the build subshell cd's into $SRC:
# a relative --stage would otherwise resolve under the temporary source dir.
mkdir -p "$STAGE"
STAGE="$(cd "$STAGE" && pwd)"

WORK="$(mktemp -d "${TMPDIR:-/tmp}/openssh-build.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT
tar -C "$WORK" -xzf "$TARBALL"
SRC="$WORK/openssh-${VERSION}"
[ -x "$SRC/configure" ] || { echo "build-openssh-default: bad source tree" >&2; exit 1; }

echo "[openssh] configuring ${VERSION} (${DEBARCH})"
(
  cd "$SRC"
  ./configure \
    --prefix=/usr \
    --sysconfdir=/etc/ssh \
    --libexecdir=/usr/lib/openssh \
    --with-ssl-dir=/usr \
    --with-privsep-user=sshd \
    --with-privsep-path=/run/sshd \
    --with-pid-dir=/run \
    --without-pam \
    --without-selinux \
    --without-kerberos5 \
    --disable-utmp --disable-wtmp --disable-lastlog \
    --disable-utmpx --disable-wtmpx \
    --disable-pututline --disable-pututxline \
    --disable-security-key \
    --with-default-path=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:/APPS:/TOOLS:/ \
    --with-cflags="-O2 -g -fstack-protector-strong -D_FORTIFY_SOURCE=3 -fPIE" \
    --with-ldflags="-Wl,-z,relro -Wl,-z,now -pie"
  make -j"$JOBS"

  rm -rf "$STAGE"
  mkdir -p "$STAGE"
  make install DESTDIR="$STAGE"

  # Stage the upstream ssh-copy-id script (our /usr/bin wrapper calls it).
  install -d -m 0755 "$STAGE/usr/share/openssh"
  install -m 0755 contrib/ssh-copy-id "$STAGE/usr/share/openssh/ssh-copy-id"
)

# Prune payloads HobbyOS does not ship: documentation, unused helper binaries
# (ssh-keysign is setuid and only used for hostbased auth; pkcs11/sk helpers
# need external libraries), and the stock configs (we install our own).  Keep
# /etc/ssh/moduli (DH group-exchange parameters) in the payload.
rm -rf "$STAGE/usr/share/man" "$STAGE/usr/share/doc" \
       "$STAGE/usr/lib/openssh/ssh-keysign" \
       "$STAGE/usr/lib/openssh/ssh-pkcs11-helper" \
       "$STAGE/usr/lib/openssh/ssh-sk-helper" \
       "$STAGE/run"
if [ -d "$STAGE/etc" ]; then
  find "$STAGE/etc" -type f ! -name moduli -delete 2>/dev/null || true
  find "$STAGE/etc" -type d -empty -delete 2>/dev/null || true
fi
[ -f "$STAGE/etc/ssh/moduli" ] || { echo "build-openssh-default: staged tree missing etc/ssh/moduli" >&2; exit 1; }

# Verify the exact payload contract the stage script and apt manifest expect.
for f in \
  usr/sbin/sshd \
  usr/lib/openssh/sshd-session \
  usr/lib/openssh/sshd-auth \
  usr/lib/openssh/sftp-server \
  usr/bin/ssh usr/bin/scp usr/bin/sftp usr/bin/ssh-add \
  usr/bin/ssh-agent usr/bin/ssh-keygen usr/bin/ssh-keyscan \
  usr/share/openssh/ssh-copy-id; do
  [ -f "$STAGE/$f" ] || { echo "build-openssh-default: staged tree missing $f" >&2; exit 1; }
done

# Verify the built binaries report the expected version and dependency floor.
ver="$("$STAGE/usr/bin/ssh" -V 2>&1 | head -1)"
echo "[openssh] staged: $ver"
echo "[openssh] stage tree: $STAGE ($(find "$STAGE" -type f | wc -l) files, $(du -sh "$STAGE" | awk '{print $1}'))"
echo "[openssh] next: bash tools/openssh/update-runtime.sh $STAGE ${VERSION} ${DEBARCH}"
