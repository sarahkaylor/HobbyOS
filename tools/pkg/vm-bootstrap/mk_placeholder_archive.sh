#!/usr/bin/env bash
# mk_placeholder_archive.sh — build a placeholder HobbyOS APT archive tree and
# sign it with the HobbyOS archive key.
#
# Runs on the BUILD HOST (this Mac, or linuxci), NEVER on the repo VM: the
# private signing key must not exist on a host that will be port-forwarded to
# the internet. The VM only ever receives the finished, signed tree plus the
# PUBLIC keyring.
#
#   ./tools/pkg/vm-bootstrap/mk_placeholder_archive.sh
#   OUT=/tmp/repo ./tools/pkg/vm-bootstrap/mk_placeholder_archive.sh
#
# Produces:
#   build/pkg-repo/
#     hobbyos/dists/stable/{Release,InRelease,Release.gpg,
#                           main/binary-{amd64,arm64}/Packages,
#                           hobbyos/binary-{amd64,arm64,all}/Packages}
#     hobbyos/pool/...
#     hobbyos-archive.gpg           (binary public keyring, 0644)
#     keys/hobbyos-archive.gpg      (same, fetched over HTTP by guests)
#
# The key lives in $GNUPGHOME (default tools/pkg/keys/gnupg, mode 0700,
# gitignored); the exported public keyring tools/pkg/keys/hobbyos-archive.gpg is
# committed on purpose — guests and gates need it.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
KEYS_DIR="${KEYS_DIR:-$ROOT/tools/pkg/keys}"
export GNUPGHOME="${GNUPGHOME:-$KEYS_DIR/gnupg}"
KEYRING="${KEYRING:-$KEYS_DIR/hobbyos-archive.gpg}"
OUT="${OUT:-$ROOT/build/pkg-repo}"
ARCHIVE_PATH="${ARCHIVE_PATH:-hobbyos}"
KEY_NAME="${KEY_NAME:-HobbyOS Archive Signing Key}"
KEY_EMAIL="${KEY_EMAIL:-archive@hobbyos.local}"

RELEASE_DIR="$OUT/$ARCHIVE_PATH/dists/stable"
COMPONENTS="main hobbyos"
ARCHES="amd64 arm64 all"

log()  { printf '\n=== %s\n' "$*"; }
info() { printf '    %s\n' "$*"; }
die()  { printf 'FATAL: %s\n' "$*" >&2; exit 1; }

command -v gpg >/dev/null || die "gpg not found (needed to sign the archive)"

ensure_key() {
  log "archive signing key (GNUPGHOME=$GNUPGHOME)"
  install -d -m 0700 "$GNUPGHOME"
  if gpg --batch --list-secret-keys --with-colons "$KEY_EMAIL" 2>/dev/null | grep -q '^sec:'; then
    info "secret key already present, reusing it"
  else
    info "generating RSA-4096 signing key, no expiry"
    gpg --batch --quiet --generate-key <<EOF
%no-protection
Key-Type: RSA
Key-Length: 4096
Key-Usage: sign
Name-Real: $KEY_NAME
Name-Email: $KEY_EMAIL
Expire-Date: 0
%commit
EOF
  fi
  local fpr
  fpr="$(gpg --batch --with-colons --list-keys "$KEY_EMAIL" | awk -F: '/^fpr:/{print $10; exit}')"
  [ -n "$fpr" ] || die "could not determine the archive key fingerprint"
  info "fingerprint: $fpr"
  printf '%s\n' "$fpr" >"$GNUPGHOME/fingerprint"
}

export_public() {
  log "export public keyring -> $KEYRING"
  install -d -m 0755 "$KEYS_DIR"
  gpg --batch --export --export-options export-minimal "$KEY_EMAIL" >"$KEYRING.tmp"
  [ -s "$KEYRING.tmp" ] || die "exported keyring is empty"
  mv "$KEYRING.tmp" "$KEYRING"
  chmod 0644 "$KEYRING"
  info "$(gpg --batch --show-keys --with-colons "$KEYRING" | awk -F: '/^fpr:/{print "keyring fingerprint: " $10; exit}')"
}

build_tree() {
  log "placeholder tree -> $OUT"
  rm -rf "$OUT"
  install -d -m 0755 "$OUT/keys" "$OUT/$ARCHIVE_PATH/pool/main" "$OUT/$ARCHIVE_PATH/pool/hobbyos"
  local arch comp
  for comp in $COMPONENTS; do
    case "$comp" in
      main)    for arch in amd64 arm64; do install -d -m 0755 "$RELEASE_DIR/$comp/binary-$arch"; : >"$RELEASE_DIR/$comp/binary-$arch/Packages"; done ;;
      hobbyos) for arch in amd64 arm64 all; do install -d -m 0755 "$RELEASE_DIR/$comp/binary-$arch"; : >"$RELEASE_DIR/$comp/binary-$arch/Packages"; done ;;
    esac
  done
  RELEASE_DIR="$RELEASE_DIR" COMPONENTS="$COMPONENTS" ARCHES="$ARCHES" python3 - <<'PY'
import hashlib, os, pathlib, time

rel = pathlib.Path(os.environ["RELEASE_DIR"])
files = []
for comp in os.environ["COMPONENTS"].split():
    for arch in os.environ["ARCHES"].split():
        p = rel / comp / f"binary-{arch}" / "Packages"
        if p.exists():
            files.append(p.relative_to(rel).as_posix())

lines = [
    "Origin: HobbyOS",
    "Label: HobbyOS",
    "Suite: stable",
    "Codename: stable",
    "Date: " + time.strftime("%a, %d %b %Y %H:%M:%S UTC", time.gmtime()),
    "Architectures: " + os.environ["ARCHES"],
    "Components: " + os.environ["COMPONENTS"],
    "Description: HobbyOS package archive (placeholder: signed, no packages yet)",
    "Acquire-By-Hash: no",
]
for algo, header in (("md5", "MD5Sum"), ("sha1", "SHA1"), ("sha256", "SHA256"), ("sha512", "SHA512")):
    lines.append(f"{header}:")
    for f in files:
        data = (rel / f).read_bytes()
        h = hashlib.new(algo, data).hexdigest()
        lines.append(f" {h} {len(data):16d} {f}")
(rel / "Release").write_text("\n".join(lines) + "\n")
print(f"    wrote Release with {len(files)} Packages entries")
PY
  chmod 0644 "$RELEASE_DIR/Release"
}

sign_tree() {
  log "sign Release (clearsigned InRelease + detached Release.gpg)"
  ( cd "$RELEASE_DIR"
    gpg --batch --yes --quiet --local-user "$KEY_EMAIL" --digest-algo SHA256 \
        --clearsign --output InRelease Release
    gpg --batch --yes --quiet --local-user "$KEY_EMAIL" --digest-algo SHA256 \
        --detach-sign --output Release.gpg Release
    chmod 0644 InRelease Release.gpg )
  cp -f "$KEYRING" "$OUT/hobbyos-archive.gpg"
  cp -f "$KEYRING" "$OUT/keys/hobbyos-archive.gpg"
  chmod 0644 "$OUT/hobbyos-archive.gpg" "$OUT/keys/hobbyos-archive.gpg"
}

verify_tree() {
  log "verify the tree locally against the exported public keyring"
  local g
  g="$(mktemp -d "${TMPDIR:-/tmp}/hobbyos-gpg.XXXXXX")"
  cp -f "$KEYRING" "$g/keyring.gpg"
  gpg --homedir "$g" --batch --no-default-keyring --keyring "$g/keyring.gpg" \
      --verify "$RELEASE_DIR/InRelease" 2>&1 | sed 's/^/    /'
  gpg --homedir "$g" --batch --no-default-keyring --keyring "$g/keyring.gpg" \
      --verify "$RELEASE_DIR/Release.gpg" "$RELEASE_DIR/Release" 2>&1 | sed 's/^/    /'
  rm -rf "$g"
  info "OK  InRelease and Release.gpg verify with $KEYRING"
}

summary() {
  log "archive tree"
  ( cd "$OUT" && find . -type f | sort | sed 's/^/    /' )
  log "key material"
  info "public keyring : $KEYRING"
  info "keyring sha256 : $(python3 -c 'import hashlib,sys;print(hashlib.sha256(open(sys.argv[1],"rb").read()).hexdigest())' "$KEYRING")"
  info "fingerprint    : $(cat "$GNUPGHOME/fingerprint")"
  info "release sha256 : $(python3 -c 'import hashlib,sys;print(hashlib.sha256(open(sys.argv[1],"rb").read()).hexdigest())' "$RELEASE_DIR/Release")"
  info "next           : ./tools/pkg/deploy_repo.sh"
}

main() {
  ensure_key
  export_public
  build_tree
  sign_tree
  verify_tree
  summary
}

main "$@"
