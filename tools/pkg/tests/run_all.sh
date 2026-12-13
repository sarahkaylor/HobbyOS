#!/bin/sh
# Host-side test suite for the HobbyOS packaging toolchain (tools/pkg).
#
# Needs python3 + dpkg-deb; the signature tests need gpg + gpgv and self-skip
# when they are absent. No guest, no root, no network.
#
#   tools/pkg/tests/run_all.sh          # PASS n/n, exit 0/1
#   tools/pkg/tests/run_all.sh -v       # echo every command
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
exec python3 "$here/test_pkg_toolchain.py" "$@"
