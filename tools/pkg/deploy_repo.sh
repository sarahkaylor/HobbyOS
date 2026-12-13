#!/usr/bin/env bash
# deploy_repo.sh — mirror a signed HobbyOS archive tree to the repo VM and prove
# that what the VM serves is byte-identical and correctly signed.
#
# Runs on the BUILD HOST (this Mac / linuxci). The VM is only a web server: it
# holds no signing key and runs no gpg.
#
#   ./tools/pkg/deploy_repo.sh
#   HOST=192.168.0.30 SRC=build/pkg-repo ./tools/pkg/deploy_repo.sh
#
# Steps: (1) verify InRelease + Release.gpg locally against the committed public
# keyring, (2) rsync -az --delete into the root-owned docroot through the tight
# sudoers rule (`--rsync-path="sudo rsync"`), (3) re-verify the served bytes:
# HTTP 200, Release hash, every Packages hash listed in Release, and the served
# signature.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
SRC="${SRC:-$ROOT/build/pkg-repo}"
HOST="${HOST:-192.168.0.30}"
REMOTE_USER="${REMOTE_USER:-sarah}"
KEY="${KEY:-$HOME/.ssh/id_rsa4096_hobbyrepo}"
KEYRING="${KEYRING:-$ROOT/tools/pkg/keys/hobbyos-archive.gpg}"
DOCROOT="${DOCROOT:-/srv/hobbyos-repo}"
BASE_PATH="${BASE_PATH:-hobbyos}"
SSH_OPTS="${SSH_OPTS:--o BatchMode=yes -o IdentitiesOnly=yes -o ConnectTimeout=10}"
BASE_URL="http://$HOST/$BASE_PATH"

log()  { printf '\n=== %s\n' "$*"; }
info() { printf '    %s\n' "$*"; }
die()  { printf 'FATAL: %s\n' "$*" >&2; exit 1; }
sha256() { python3 -c 'import hashlib,sys;print(hashlib.sha256(open(sys.argv[1],"rb").read()).hexdigest())' "$1"; }

[ -d "$SRC" ] || die "source tree not found: $SRC (run mk_placeholder_archive.sh)"
[ -s "$SRC/$BASE_PATH/dists/stable/InRelease" ] || die "$SRC/$BASE_PATH/dists/stable/InRelease missing"
[ -r "$KEYRING" ] || die "public keyring not found: $KEYRING"
command -v gpg >/dev/null || die "gpg not found locally (needed to verify the signature before shipping)"

WORK="$(mktemp -d "${TMPDIR:-/tmp}/hobbyos-deploy.XXXXXX")"
cleanup() { rm -rf "$WORK"; }
trap cleanup EXIT

verify_local() {
  log "1/3 verify the tree locally (before it leaves this host)"
  cp -f "$KEYRING" "$WORK/keyring.gpg"
  gpg --homedir "$WORK" --batch --no-default-keyring --keyring "$WORK/keyring.gpg" \
      --verify "$SRC/$BASE_PATH/dists/stable/InRelease" 2>&1 | sed 's/^/    /'
  gpg --homedir "$WORK" --batch --no-default-keyring --keyring "$WORK/keyring.gpg" \
      --verify "$SRC/$BASE_PATH/dists/stable/Release.gpg" "$SRC/$BASE_PATH/dists/stable/Release" 2>&1 | sed 's/^/    /'
  info "OK  local signature verified; Release sha256 $(sha256 "$SRC/$BASE_PATH/dists/stable/Release")"
}

deploy() {
  log "2/3 rsync -> $REMOTE_USER@$HOST:$DOCROOT"
  # Publish the public keyring beside the archive so a guest can bootstrap trust
  # from a URL as well as from the hobbyos-archive-keyring package.  It must live
  # INSIDE the synced tree: `--delete` removes anything at the docroot that the
  # source tree does not carry, which silently 404'd the keyring URL once.
  if [ -r "$KEYRING" ] && [ ! -f "$SRC/$BASE_PATH/hobbyos-archive.gpg" ]; then
    cp "$KEYRING" "$SRC/$BASE_PATH/hobbyos-archive.gpg"
    info "published public keyring at /$BASE_PATH/hobbyos-archive.gpg"
  fi
  # NOT -a: -a implies -o/-g, which would leave the served bytes owned by the
  # deploy user. -rlptz keeps the tree read-only and owned by root (rsync runs
  # as root through the sudoers rule), so a compromised 'sarah' cannot rewrite
  # what the web server publishes.
  rsync -rlptz --delete \
        --rsync-path="sudo rsync" \
        -e "ssh -i $KEY $SSH_OPTS" \
        "$SRC/" "$REMOTE_USER@$HOST:$DOCROOT/"
  info "OK  mirrored $SRC/ to $DOCROOT/ (files owned by root on the server)"
}

verify_served() {
  log "3/3 verify what the VM actually serves ($BASE_URL)"
  local code
  code="$(curl -s -o "$WORK/Release" -w '%{http_code}' "$BASE_URL/dists/stable/Release")"
  info "GET $BASE_URL/dists/stable/Release -> HTTP $code"
  [ "$code" = "200" ] || die "Release is not served with 200 (got $code)"
  local local_sha served_sha
  local_sha="$(sha256 "$SRC/$BASE_PATH/dists/stable/Release")"
  served_sha="$(sha256 "$WORK/Release")"
  info "local  Release sha256: $local_sha"
  info "served Release sha256: $served_sha"
  [ "$local_sha" = "$served_sha" ] || die "served Release differs from the local one"

  # Every Packages file listed in Release must be served with the hash Release
  # declares. Done in Python so the parsing and hashing are unambiguous.
  BASE_URL="$BASE_URL" RELEASE="$WORK/Release" python3 - <<'PY'
import hashlib, os, sys, urllib.request

base = os.environ["BASE_URL"]
text = open(os.environ["RELEASE"], "r", encoding="utf-8").read()
lines = text.splitlines()
if "SHA256:" not in lines:
    sys.exit("Release has no SHA256 section")
rows = []
for ln in lines[lines.index("SHA256:") + 1:]:
    if ln and not ln.startswith(" ") and ln.endswith(":"):
        break  # next checksum section (SHA512:)
    if ln.strip():
        rows.append(ln.strip())
if not rows:
    sys.exit("Release lists no Packages files")
bad = 0
for row in rows:
    want, size, path = row.split(None, 2)
    url = f"{base}/dists/stable/{path}"
    with urllib.request.urlopen(url, timeout=15) as r:
        status = r.status
        data = r.read()
    got = hashlib.sha256(data).hexdigest()
    ok = got == want and len(data) == int(size) and status == 200
    bad += 0 if ok else 1
    print(f"    {'OK ' if ok else 'BAD'} {path:34s} {len(data):7d} bytes  {got[:16]}…  (HTTP {status})")
if bad:
    sys.exit(f"{bad} Packages file(s) do not match Release")
PY

  # The signature must verify against the public keyring guests will use.
  curl -fsS -o "$WORK/InRelease" "$BASE_URL/dists/stable/InRelease"
  curl -fsS -o "$WORK/Release.gpg" "$BASE_URL/dists/stable/Release.gpg"
  gpg --homedir "$WORK" --batch --no-default-keyring --keyring "$WORK/keyring.gpg" \
      --verify "$WORK/InRelease" 2>&1 | sed 's/^/    /'
  gpg --homedir "$WORK" --batch --no-default-keyring --keyring "$WORK/keyring.gpg" \
      --verify "$WORK/Release.gpg" "$WORK/Release" 2>&1 | sed 's/^/    /'
  info "OK  served InRelease + Release.gpg verify with the public keyring"

  # Everything the web server can read must be root-owned: the deploy user must
  # not be able to rewrite the archive it just published.
  local notroot
  notroot="$(ssh -i "$KEY" $SSH_OPTS "$REMOTE_USER@$HOST" \
      "find $DOCROOT \! -user root -o \! -group root" | head -5)"
  [ -z "$notroot" ] || die "docroot has entries not owned by root: $notroot"
  info "OK  $(ssh -i "$KEY" $SSH_OPTS "$REMOTE_USER@$HOST" "stat -c '%U:%G %a $DOCROOT' $DOCROOT")"
}

summary() {
  log "deployed"
  cat <<EOF
    archive root : $BASE_URL/
    Release      : $BASE_URL/dists/stable/Release
    InRelease    : $BASE_URL/dists/stable/InRelease
    public key   : $BASE_URL/hobbyos-archive.gpg
                   (also shipped by the hobbyos-archive-keyring .deb)
    verify       : gpg --no-default-keyring --keyring $KEYRING \\
                       --verify <(curl -fsS $BASE_URL/dists/stable/InRelease)
    apt source   : deb [signed-by=/usr/share/keyrings/hobbyos-archive.gpg] \\
                       $BASE_URL stable main hobbyos
EOF
}

main() {
  verify_local
  deploy
  verify_served
  summary
}

main "$@"
