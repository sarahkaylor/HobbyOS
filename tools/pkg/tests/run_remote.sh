#!/bin/sh
# Run the tools/pkg test suite on a remote Linux host (default: linuxci).
#
# Syncs ONLY tools/pkg/ (never the whole repository, and never the private
# signing key home) and runs tests/run_all.sh there. This is how the
# signing/gpgv path is exercised against a real dpkg/gpg stack.
#
#   tools/pkg/tests/run_remote.sh linuxci
set -eu
host=${1:-linuxci}
key=${LINUXCI_KEY:-$HOME/.ssh/id_rsa4096_linuxci}
remote=${REMOTE_DIR:-hb-pkg-tools}
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
pkg=$(dirname "$here")

echo "# syncing $pkg -> $host:$remote (tools/pkg only, no private keys)"
rsync -az --delete \
    --exclude 'keys/gnupg/' \
    --exclude '__pycache__/' \
    -e "ssh -i $key" \
    "$pkg/" "$host:$remote/"

echo "# running $remote/tests/run_all.sh on $host"
ssh -i "$key" "$host" "cd '$remote' && ./tests/run_all.sh"
