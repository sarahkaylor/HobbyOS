#!/bin/sh
# Debian 13 (trixie) install check: prove the generated .debs and the signed
# archive work with the dpkg/apt that HobbyOS's Linux-ABI rootfs ships.
#
# Host-side only (a container, not a guest boot). Needs docker; uses sudo when
# the current user is not in the docker group. Not part of tests/run_all.sh.
#
#   tools/pkg/tests/debian13_install_check.sh [/tmp/hobbyos-debian13-check]
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
pkg=$(dirname "$here")
work=${1:-/tmp/hobbyos-debian13-check}

if docker info >/dev/null 2>&1; then
    DOCKER="docker"
elif sudo -n docker info >/dev/null 2>&1; then
    DOCKER="sudo docker"
else
    echo "SKIP: docker is not usable by $(id -un) (add the user to the docker group or run as root)" >&2
    exit 3
fi

echo "# workdir: $work"
rm -rf "$work"
mkdir -p "$work"

echo "# building synthetic payloads + all .debs"
python3 "$here/prepare_fixtures.py" "$work" >/dev/null

echo "# generating the signed archive (throwaway key in $work/gnupg)"
python3 "$pkg/repo.py" \
    --deb-dir "$work/debs" \
    --repo-dir "$work/repo" \
    --gpg-home "$work/gnupg" \
    --gen-key \
    --keyring-out "$work/archive-keyring.gpg" \
    --manifests "$pkg/pkgs"

echo "# running Debian 13 (trixie) container checks"
$DOCKER run --rm -v "$work:/hb:ro" debian:trixie-slim bash -eux -c '
printf "debian_version: "; cat /etc/debian_version
dpkg --version | head -1
apt-get --version | head -1

# 1. plain dpkg install of an arch:all and an arch:amd64 package
dpkg -i /hb/debs/hobbyos-base_1.0.0-1_all.deb
dpkg -i /hb/debs/hobbyos-games_1.0.0-1_amd64.deb
test -f /GAMES/PONG.BIN
test -f /etc/hobbyos-release
grep -q "NAME=\"HobbyOS\"" /etc/hobbyos-release

# 2. clean removal
dpkg -r hobbyos-games
test ! -e /GAMES/PONG.BIN

# 3. apt against the signed archive: signature enforced, dependency resolved
cp /hb/archive-keyring.gpg /usr/share/keyrings/hobbyos-archive.gpg
printf "deb [signed-by=/usr/share/keyrings/hobbyos-archive.gpg] file:/hb/repo stable main hobbyos\n" \
    > /etc/apt/sources.list.d/hobbyos.list
apt-get update
apt-get install -y --no-install-recommends hobbyos-gnu-tools
test -x /WC.BIN
dpkg-query -W hobbyos-base hobbyos-gnu-tools
apt-get remove -y hobbyos-gnu-tools
test ! -e /WC.BIN
echo "DEBIAN13-CHECK: PASS"
'
