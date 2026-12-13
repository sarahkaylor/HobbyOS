# HobbyOS package toolchain (`tools/pkg`)

Status: **v1 — implemented** (lane `pkg/pkg-tools`, 2026-12-12).
Spec: [`docs/pkg-repo-plan.md`](pkg-repo-plan.md) sections 2, 3, 7.

This lane owns the packaging tools only: manifest schema, `.deb` builder, signed
Debian archive generator, and the verification gate. No guest boots, no kernel
changes, no repo-VM provisioning (those are the `pkg/pkg-guest` and repo-VM
lanes). Everything here runs on a plain host: macOS with Homebrew `dpkg-deb`, or
Ubuntu/Debian with `dpkg`.

```
tools/pkg/
  README.md
  build.py                 manifest -> staged root -> dpkg-deb (-Zxz, root:root)
  repo.py                  pool/ + dists/ + Packages{,.gz,.xz} + Release + InRelease/Release.gpg
  verify.py                gate: layout, hashes, signature, arch, pool, control, dep closure
  pkgcommon.py             dpkg version compare, control parsing, deterministic gzip/xz
  external-deps.txt        dependency names satisfied outside this archive (allowlist)
  pkgs/*.toml              one manifest per package
  keys/                    gitignored signing key home + committed public keyring
  tests/
    run_all.sh             PASS n/n, exit 0/1
    test_pkg_toolchain.py  41 host-side checks (build/repo/verify/signature)
    pkg_fixtures.py        deterministic synthetic payloads for the tests
    prepare_fixtures.py    fixtures + all .debs into a directory (used by the D13 check)
    run_remote.sh          rsync tools/pkg -> linuxci, run the suite there
    debian13_install_check.sh  Debian 13 (trixie) container install/remove/apt check
```

## 1. Manifest schema

One TOML file per package under `tools/pkg/pkgs/`. The plan's shape is
implemented exactly; unknown keys are a hard error (typo safety).

```toml
name = "hobbyos-games"          # required, [a-z0-9][a-z0-9+.-]+
version = "1.0.0-1"             # required, starts with a digit (dpkg version)
arch = ["arm64", "amd64"]       # required: "arm64" | "amd64" | "all" | list of those
component = "main"              # "main" | "hobbyos"          (default: main)
section = "games"               # Debian section               (default: misc)
priority = "optional"           # required|important|standard|optional|extra (default: optional)
depends = ["hobbyos-base (>= 1.0)"]
maintainer = "HobbyOS Packaging <packaging@hobbyos.local>"      # default
description = """Classic HobbyOS games
 Pong, Millipede, ... multi-line body, blank lines become ' .'
"""
files = [
  { src = "$OBJ_DIR/pong.bin", dest = "/GAMES/PONG.BIN", mode = "0755" },
  { dest = "/etc/hobbyos-release", mode = "0644", text = "NAME=\"HobbyOS\"\n" },
]
```

| key | type | meaning |
|---|---|---|
| `name`, `version`, `arch`, `description`, `files` | required | package identity and payload |
| `component` | `main` \| `hobbyos` | archive component (plan §2.2) |
| `section`, `priority`, `maintainer` | string | control fields |
| `depends`, `pre_depends`, `recommends`, `suggests`, `enhances`, `provides`, `conflicts`, `breaks`, `replaces` | list of strings | rendered as `, `-joined control fields, in that order |
| `homepage`, `source` | string | optional control fields |
| `essential` | bool | `Essential: yes` |
| `files[]` | table | `dest` (absolute, normalized), exactly one of `src`/`text`, `mode` (octal, default `0644`) |

`src` is resolved against `$OBJ_DIR` (`--build-dir`), `$REPO_ROOT`, `$PKG_DIR`
(`tools/pkg`) or `$KEYS_DIR` (`--keys-dir`, default `tools/pkg/keys`), plus any
environment variable. Unknown `$VAR`s and `..` in `dest` are rejected, so a
manifest cannot pull a build-host path into a package.

## 2. `build.py`

```sh
python3 tools/pkg/build.py --arch both --arch all          # everything buildable
python3 tools/pkg/build.py --arch arm64 --pkg hobbyos-games
python3 tools/pkg/build.py --arch all --out-dir obj/pkg
python3 tools/pkg/build.py --arch both --allow-missing     # skip missing payloads
python3 tools/pkg/build.py --arch both --list              # selection only
```

* Stages each `(package, arch)` into a temporary root (`DEBIAN/control` +
  `DEBIAN/md5sums` + payload), computes `Installed-Size` from the staged bytes
  (`sum(ceil(size/1024))`, dpkg's definition), then runs
  `dpkg-deb --root-owner-group -Zxz -b <root> <name>_<version>_<arch>.deb`.
* `--arch` is repeatable/comma-separated and accepts `arm64`, `amd64`, `all`,
  `both` (= arm64+amd64). A native request also builds the arch-independent
  (`all`) packages, because an archive without `hobbyos-base`/keyring is
  unusable; `--arch all` alone builds only the arch-independent set.
* `--build-dir` default: `obj/<arch>` per the plan. HobbyOS builds x86_64 under
  `obj/intel`, so `obj/intel` is preferred for `amd64` when it exists.
* Missing payload → hard error (exit 2) listing every absent file; with
  `--allow-missing` the package is skipped with a `WARNING` and the rest builds.
* Reproducible: staged files get a fixed mtime (`--source-date-epoch`, default
  2026-01-01T00:00:00Z), and after `dpkg-deb` the ar member header mtimes (which
  dpkg-deb stamps with the build time) are pinned to the same epoch. dpkg/apt
  look members up by name and ignore those fields; two builds are byte-identical
  (tested).
* Debian 13 compatibility: format 2.0 container, `control.tar.xz`/`data.tar.xz`,
  only classic control fields, `Architecture: all` for data-only packages.

Example control as dpkg sees it:

```
$ dpkg-deb -I obj/pkg/hobbyos-games_1.0.0-1_arm64.deb
 Package: hobbyos-games
 Version: 1.0.0-1
 Section: games
 Priority: optional
 Architecture: arm64
 Maintainer: HobbyOS Packaging <packaging@hobbyos.local>
 Installed-Size: 25
 Depends: hobbyos-base (>= 1.0)
 Description: Classic HobbyOS games
   Pong, Millipede, Stardust, XNibbler and the NES emulator front-end as flat
   .BIN images installed under /GAMES, where the desktop game menu scans for
   them. Doom is packaged separately (doom + freedoom-wad) because its IWAD is
   optional and much larger.
```

## 3. `repo.py`

```sh
python3 tools/pkg/repo.py --deb-dir obj/pkg --repo-dir obj/repo           # sign + publish
python3 tools/pkg/repo.py --deb-dir obj/pkg --repo-dir obj/repo --no-sign # host tests only
python3 tools/pkg/repo.py --repo-dir obj/repo --gen-key \
        --keyring-out tools/pkg/keys/hobbyos-archive.gpg                  # one-time key bootstrap
```

* Layout: `pool/<component>/<prefix>/<name>/<pkg>_<ver>_<arch>.deb` with
  Debian's pool prefixes (`hobbyos-base` -> `h/`, `libx11` -> `libx/`), and
  `dists/stable/<component>/binary-<arch>/Packages{,.gz,.xz}` + a per-arch
  `Release` for every component × architecture in `Release: Architectures`.
  `Architecture: all` packages are listed in every `binary-<arch>` index and in
  `binary-all`, as the plan's layout requires.
* `Release`: `Origin: HobbyOS`, `Label: HobbyOS`, `Suite: stable`,
  `Codename: stable`, `Date`, `Architectures: amd64 arm64 all`,
  `Components: main hobbyos`, plus `MD5Sum`/`SHA1`/`SHA256` with sizes for every
  index file.
* Signing: `InRelease` (clearsigned) and detached `Release.gpg`, digest SHA256,
  key from `$HOBBYOS_GPGHOME` (default `tools/pkg/keys/gnupg`) and `--key-id`;
  `--keyring-out` exports the public keyring for apt `Signed-By`.
  `--no-sign` exists for host tests and prints a loud `WARNING`.
* Deterministic given the inputs: stanzas sorted by (name, version), hash lists
  sorted by path, `Packages.gz` written with `mtime=0`, `Packages.xz` with a
  fixed liblzma preset, `Date` fixed by default (`--date now` for deployments).
  Two runs produce identical index bytes (tested). Signatures are the one
  exception: OpenPGP signatures carry a real creation time.
* Validates every input `.deb`: `Architecture` must be in `--architectures`,
  component must be in `--components`, duplicate package/version/arch is
  rejected. `pool/` and `dists/` are rebuilt from scratch unless `--no-clean`.

## 4. `verify.py`

```sh
python3 tools/pkg/verify.py --repo obj/repo --keyring tools/pkg/keys/hobbyos-archive.gpg
python3 tools/pkg/verify.py --repo obj/repo --no-sign          # host tests only
```

The gate collects every failure (it does not stop at the first) and exits
non-zero if any check fails. Checks, by id:

| check | fails when |
|---|---|
| `layout` | `dists/stable/Release` missing |
| `release-fields` | Origin/Label/Suite/Codename/Date/Architectures/Components missing or not HobbyOS/stable |
| `release-hashes` | a `SHA256`/size entry in `Release` does not match the file (index hash mismatch) |
| `release-coverage` | an index file under `dists/stable/` is not hashed by `Release` |
| `index-parse` | `Packages`/`.gz`/`.xz` missing, unparsable, or the compressed variants disagree with `Packages` |
| `index-duplicates` | the same package/version/arch appears twice in one index |
| `pool` | a `Filename` is absent from `pool/`, escapes `pool/`, or its Size/SHA256 disagrees with the index |
| `pool-coverage` | a `.deb` in `pool/` is not referenced by any index |
| `arch-coverage` | a package `Architecture` is not in `Release: Architectures` |
| `control-fields` | a stanza lacks `Description`, `Installed-Size` (non-numeric) or `Architecture` |
| `dep-closure` | a `Depends`/`Pre-Depends` clause has no satisfying package, `Provides`, or external allowlist entry |
| `signature-present` | `InRelease`/`Release.gpg` missing, `InRelease` not clearsigned, or its payload ≠ `Release` |
| `signature-valid` | `gpgv --keyring <keyring>` rejects `InRelease` or `Release.gpg` (also: no keyring given) |

**External allowlist.** Dependency closure is evaluated over the union of the
generated indices plus `tools/pkg/external-deps.txt`. That file exists because
two classes of dependency are legitimately outside the archive: the
`hobbyos-gui` virtual provided by the OS image (plan §2.4) and the Linux-ABI
libraries resolved later against pinned Ubuntu sources (plan §5: `libc6`,
`libstdc++6`, ...). Anything not in the indices and not in that reviewed file
fails the gate; `--no-external` proves the allowlist is load-bearing.

## 5. Package set (v0.1)

Nine manifests, fourteen `.deb`s for both native arches. Sizes below are from the
**synthetic host-test payloads** (`pkg_fixtures.py`); real payloads are the built
`.BIN`/`.so` images and are larger, the control/dependency shape is identical.

| package | arch | .deb bytes | Installed-Size | Depends |
|---|---|---|---|---|
| `doom` | amd64 | 1016 | 5 KiB | `hobbyos-base (>= 1.0), freedoom-wad \| doom-wad` |
| `doom` | arm64 | 1016 | 5 KiB | `hobbyos-base (>= 1.0), freedoom-wad \| doom-wad` |
| `freedoom-wad` | all | 1400 | 6 KiB | — |
| `hobbyos-archive-keyring` | all | 1932 | 5 KiB | — |
| `hobbyos-base` | all | 1540 | 3 KiB | — |
| `hobbyos-browser` | amd64 | 1408 | 6 KiB | `hobbyos-base (>= 1.0), hobbyos-gui (>= 1.0)` |
| `hobbyos-browser` | arm64 | 1408 | 6 KiB | `hobbyos-base (>= 1.0), hobbyos-gui (>= 1.0)` |
| `hobbyos-desktop-apps` | amd64 | 1580 | 50 KiB | `hobbyos-base (>= 1.0), hobbyos-gui (>= 1.0)` |
| `hobbyos-desktop-apps` | arm64 | 1580 | 50 KiB | `hobbyos-base (>= 1.0), hobbyos-gui (>= 1.0)` |
| `hobbyos-games` | amd64 | 1324 | 25 KiB | `hobbyos-base (>= 1.0)` |
| `hobbyos-games` | arm64 | 1324 | 25 KiB | `hobbyos-base (>= 1.0)` |
| `hobbyos-gnu-tools` | amd64 | 1500 | 60 KiB | `hobbyos-base (>= 1.0)` |
| `hobbyos-gnu-tools` | arm64 | 1504 | 60 KiB | `hobbyos-base (>= 1.0)` |
| `hobbyos-xcompat` | amd64 | 1572 | 54 KiB | `libc6 (>= 2.31)` |

Payload sources: `$OBJ_DIR/{pong,millipede,stardust,xnibbler,nes,calc,...,wc,...}.bin`
for native packages, `$OBJ_DIR/xcompat/libX*.so*` + `libGL/libGLX` for xcompat
(staged by the X11/xcompat lanes), `$OBJ_DIR/browser.bin` for the browser
(WebKit lane), `$REPO_ROOT/freedoom1.wad` for the IWAD, and the exported
`$KEYS_DIR/hobbyos-archive.gpg` for the keyring package. `hobbyos-browser` lives
in the `hobbyos` component, the rest in `main`.

## 6. Tests

```sh
tools/pkg/tests/run_all.sh                  # PASS n/n, exit 0/1
tools/pkg/tests/run_all.sh -v               # echo every command
tools/pkg/tests/run_remote.sh linuxci       # rsync tools/pkg only, run there
tools/pkg/tests/debian13_install_check.sh   # Debian 13 container, needs docker
```

The suite synthesizes a payload set from the real manifests (so the real
manifests are under test, not a parallel fixture set), builds all 14 debs, and
then runs the gate green and one deliberate corruption per failure mode. It
needs no root, guest or network; signature checks need `gpg`/`gpgv` and
self-skip when absent. A `git archive HEAD tools/pkg` copy of the committed tree
also passes 41/41, i.e. the suite depends on nothing untracked (in particular
not on the private signing key).

### 6.1 Green run (macOS host, Homebrew dpkg-deb 1.23.11)

```
$ python3 tools/pkg/verify.py --repo <archive> --no-sign
[ok] layout: dists/stable/Release
[ok] release-fields: Origin=HobbyOS Suite=stable Architectures=amd64 arm64 all Components=main hobbyos
[ok] release-hashes: 24 index file(s) match Release
[ok] release-coverage: all index files are hashed by Release
[ok] index-parse: 14 package stanza(s) in 6 index file(s)
[ok] index-compression: Packages.gz / Packages.xz decompress to Packages
[ok] index-duplicates: 14 unique package/version/arch pair(s)
[ok] pool: 14 package file(s) present and hash-matching
[ok] pool-coverage: every pool .deb is indexed
[ok] arch-coverage: every package arch is in amd64 arm64 all
[ok] control-fields: every stanza has Description/Installed-Size/Architecture
[ok] dep-closure: 14 package(s) resolve against the indices + 11 external name(s)
[skip] signature: --no-sign given (host tests only)
VERIFY: PASS (12 check(s); 9 package(s), 14 stanza(s))
```

Signed with the real archive key, verified with the committed public keyring:

```
$ python3 tools/pkg/repo.py --deb-dir obj/pkg --repo-dir obj/repo \
      --keyring-out tools/pkg/keys/hobbyos-archive.gpg
repo: 2 package(s), components [main], architectures [amd64 arm64 all], 12 index file(s), signed key 7E7B188866537603 -> obj/repo

$ python3 tools/pkg/verify.py --repo obj/repo --keyring tools/pkg/keys/hobbyos-archive.gpg
...
[ok] signature-present: InRelease clearsigns the current Release
[ok] signature-valid: gpgv accepts InRelease + Release.gpg (hobbyos-archive.gpg)
VERIFY: PASS (14 check(s); 2 package(s), 2 stanza(s))
```

The same signed tree verified on `linuxci` (Ubuntu 26.04, gpg 2.4.8) with only
the public keyring copied over:

```
[ok] signature-valid: gpgv accepts InRelease + Release.gpg (archive-keyring.gpg)
VERIFY: PASS (14 check(s); 2 package(s), 2 stanza(s))
```

### 6.2 Red cases (each corruption applied to the green tree)

| # | corruption | gate result |
|---|---|---|
| 1 | one character changed in `main/binary-arm64/Packages` | `release-hashes` |
| 2 | package with `Depends: hobbyos-does-not-exist (>= 2.0)` | `dep-closure` |
| 3 | a stanza's `Architecture: arm64` -> `riscv64`, Release refreshed | `arch-coverage` |
| 4 | `hobbyos-games_1.0.0-1_arm64.deb` deleted from `pool/` | `pool` |
| 5 | `Installed-Size` stripped from the `hobbyos-base` control, repo rebuilt | `control-fields` |
| 6 | unsigned tree, verification run without `--no-sign` | `signature-present` |
| 7 | hand-written `InRelease` whose payload is not `Release` | `signature-present` + `signature-valid` |
| 8 | one character edited inside the signed `InRelease` payload | `signature-present` + `signature-valid` (`BAD signature`) |

Exact transcripts (stdout, `exit` is the process status):

```
### RED 1: index hash mismatch (tampered Packages)
[FAIL] release-hashes: main/binary-arm64/Packages: sha256 9616940e0f3410ca... != Release 26ffc902fe1efb33...
[FAIL] index-parse: main/binary-arm64/Packages.gz does not match Packages
[FAIL] index-parse: main/binary-arm64/Packages.xz does not match Packages
VERIFY: FAIL (3 error(s) in 13 check(s); 9 package(s), 14 stanza(s))
exit=1

### RED 2: dependency closure (Depends on an absent package)
[FAIL] dep-closure: hobbyos-bad-dep 1.0.0-1: Depends hobbyos-does-not-exist (>= 2.0)
VERIFY: FAIL (1 error(s) in 12 check(s); 10 package(s), 15 stanza(s))
exit=1

### RED 3: package arch not in Release Architectures
[FAIL] index-parse: main/binary-arm64/Packages.gz does not match Packages
[FAIL] index-parse: main/binary-arm64/Packages.xz does not match Packages
[FAIL] arch-coverage: architecture not in Release Architectures (amd64 arm64 all): doom 1.0.0-1: Architecture 'riscv64'
VERIFY: FAIL (3 error(s) in 13 check(s); 9 package(s), 14 stanza(s))
exit=1

### RED 4: package file absent from the pool
[FAIL] pool: hobbyos-games 1.0.0-1: pool/main/h/hobbyos-games/hobbyos-games_1.0.0-1_arm64.deb is absent from the pool
VERIFY: FAIL (1 error(s) in 12 check(s); 9 package(s), 14 stanza(s))
exit=1

### RED 5: control lacks Installed-Size
[FAIL] control-fields: hobbyos-base 1.0.0-1: missing Installed-Size
VERIFY: FAIL (1 error(s) in 12 check(s); 9 package(s), 14 stanza(s))
exit=1

### RED 6: signature absent (unsigned archive, verification required)
[FAIL] signature-present: InRelease is missing; Release.gpg is missing
VERIFY: FAIL (1 error(s) in 13 check(s); 9 package(s), 14 stanza(s))
exit=1

### RED 7: InRelease payload does not match Release
[FAIL] signature-present: InRelease payload does not match Release (stale or tampered metadata)
[FAIL] signature-valid: no --keyring given, refusing to trust an unverified archive (use --no-sign only for host tests)
VERIFY: FAIL (2 error(s) in 14 check(s); 9 package(s), 14 stanza(s))
exit=1

### RED 8: corrupted InRelease signature (gpgv rejects)
[FAIL] signature-present: InRelease payload does not match Release (stale or tampered metadata)
[FAIL] signature-valid: InRelease: gpgv rejected the signature (BAD signature from "HobbyOS Archive Signing Key <archive@hobbyos.local>")
VERIFY: FAIL (2 error(s) in 14 check(s); 9 package(s), 14 stanza(s))
exit=1
```

RED 1 and RED 3 also report `index-parse` because the corruption edits
`Packages` without regenerating its `.gz`/`.xz` variants — a second, real gate
hit, kept in the transcript rather than hidden.

### 6.3 Full suite

macOS (python 3.15.2, dpkg-deb 1.23.11, gpg 2.5.24):

```
$ tools/pkg/tests/run_all.sh
# workdir: /Users/.../obj/pkg-tests
# dpkg-deb: /opt/homebrew/bin/dpkg-deb
# gpg: /opt/homebrew/bin/gpg; gpgv: /opt/homebrew/bin/gpgv
ok    1 - build-all: build.py --arch both --arch all
...
ok   41 - signing: archive signed by an untrusted key is rejected
------------------------------------------------------------------------
PASS 41/41
```

`linuxci` (Ubuntu 26.04.1, dpkg-deb 1.23.7, gpg 2.4.8), syncing only
`tools/pkg/`:

```
$ tools/pkg/tests/run_remote.sh linuxci
# syncing .../tools/pkg -> linuxci:hb-pkg-tools (tools/pkg only, no private keys)
# workdir: /tmp/hobbyos-pkg-tests-bahizwxf/work
# dpkg-deb: /usr/bin/dpkg-deb
# gpg: /usr/bin/gpg; gpgv: /usr/bin/gpgv
ok    1 - build-all: build.py --arch both --arch all
...
ok   41 - signing: archive signed by an untrusted key is rejected
------------------------------------------------------------------------
PASS 41/41
```

### 6.4 Debian 13 (trixie) install check

`debian13_install_check.sh` builds the full deb set, signs an archive with a
throwaway key, and runs a `debian:trixie-slim` container:

```
debian_version: 13.8
Debian 'dpkg' package management program version 1.22.22 (amd64).
apt 3.0.4 (amd64)
+ dpkg -i /hb/debs/hobbyos-base_1.0.0-1_all.deb
Setting up hobbyos-base (1.0.0-1) ...
+ dpkg -i /hb/debs/hobbyos-games_1.0.0-1_amd64.deb
Setting up hobbyos-games (1.0.0-1) ...
+ test -f /GAMES/PONG.BIN
+ dpkg -r hobbyos-games
Removing hobbyos-games (1.0.0-1) ...
+ apt-get update
Get:1 file:/hb/repo stable InRelease [7843 B]
+ apt-get install -y --no-install-recommends hobbyos-gnu-tools
Get:1 file:/hb/repo stable/main amd64 hobbyos-gnu-tools amd64 1.0.0-1 [1504 B]
Setting up hobbyos-gnu-tools (1.0.0-1) ...
+ test -x /WC.BIN
hobbyos-base	1.0.0-1
hobbyos-gnu-tools	1.0.0-1
+ apt-get remove -y hobbyos-gnu-tools
Removing hobbyos-gnu-tools (1.0.0-1) ...
+ echo 'DEBIAN13-CHECK: PASS'
DEBIAN13-CHECK: PASS
```

So the same artifacts install, remove, and resolve dependencies under Debian 13's
`dpkg` 1.22.22 / `apt` 3.0.4 with signature enforcement on.

## 7. Compatibility rules (enforced, not assumed)

* Container is Debian format **2.0** with `control.tar.xz` + `data.tar.xz`
  (`-Zxz`), verified by a test that parses the ar members of every `.deb`.
* Only classic control fields (Package, Source, Version, Section, Priority,
  Architecture, Essential, Maintainer, Installed-Size, Pre-Depends, Depends,
  Recommends, Suggests, Enhances, Provides, Conflicts, Breaks, Replaces,
  Homepage, Description). No `Build-Ids`, no `Auto-Built-Package`, no newer
  dpkg extensions.
* `--root-owner-group` + `-Zxz` are supported by dpkg 1.22.x; no other
  `dpkg-deb` flags are used.
* Data-only packages are `Architecture: all`; native payloads are per-arch.
* No build-host paths, no clock-dependent content: fixed staged mtimes, fixed
  ar header mtimes, fixed `Release: Date` by default, no `$HOME`/tempdir strings
  in any control or payload.
* No private key material in any package, in git, or on the repo VM.

## 8. Key management

The archive signing key is owned by this lane.

* **Private key**: `tools/pkg/keys/gnupg` (a GNUPGHOME, mode `0700`). It is
  listed in `tools/pkg/.gitignore` (`keys/`), so it can never be committed. Back
  it up out-of-band; it is the only copy on this machine.
* **Public keyring**: `tools/pkg/keys/hobbyos-archive.gpg` — committed on
  purpose (public key material). Guests and gates verify with it; the keyring
  package installs it at `/usr/share/keyrings/hobbyos-archive.gpg`.
* **Identity**: `HobbyOS Archive Signing Key <archive@hobbyos.local>`,
  RSA-4096, sign+certify, **no expiry**.
* **Fingerprint**: `2580 86D8 297D CAB1 7C12 06A7 7E7B 1888 6653 7603`
  (key id `7E7B188866537603`).
* **Public keyring**: 1205 bytes,
  `sha256 475f4325569697620a5a0fa264aabf1f23a0c33326da2fbe003bcee1ff206915`.

```sh
# create once (idempotent: keeps the existing key if present)
python3 tools/pkg/repo.py --repo-dir obj/repo --gen-key \
    --keyring-out tools/pkg/keys/hobbyos-archive.gpg

# re-export the public half at any time
GNUPGHOME=tools/pkg/keys/gnupg gpg --export 7E7B188866537603 \
    > tools/pkg/keys/hobbyos-archive.gpg

# inspect what is in the keyring
gpg --show-keys --with-fingerprint tools/pkg/keys/hobbyos-archive.gpg
```

**Rule: the repo VM never holds the private key.** Only
`tools/pkg/keys/hobbyos-archive.gpg` (public) is ever copied to the serving
host, and `repo.py` is run on a build host with `$HOBBYOS_GPGHOME` pointing at
the private home. Throwaway signing homes used for tests/CI are deleted when the
run ends (the test suite kills their agents and removes them in a `finally`
block; the linuxci run leaves no `private-keys-v1.d` behind).

On macOS keep the signing home **short** (`/tmp/hb-gpg`, not a deep
`/var/folders/...` path): gpg-agent's socket is `<GNUPGHOME>/S.gpg-agent` and the
platform unix-socket limit is ~104 bytes. `repo.py` warns when the home is too
long for a socket.

**A signing home inside the tree breaks `make disk.img`.** `tools/pkg/keys/gnupg`
is gitignored, but gitignored is not build-invisible: the in-OS selfhost source
tarball (`tools/selfhost-src-tar.sh`, run by the `disk.img` rule) counts tree
entries and tar silently skips unix sockets, so a live GNUPGHOME in the tree
fails the build with

```
tar: tools/pkg/keys/gnupg/S.scdaemon: socket ignored
selfhost-src-tar: ERROR: entry count mismatch: tar=2467 tree=2472
make: *** [Makefile:3424: disk.img] Error 1
```

Two consequences: (a) on a build host, either `rm -rf tools/pkg/keys/gnupg`
before building or keep `$HOBBYOS_GPGHOME` outside the tree; (b) any rsync of
this tree to a builder must exclude `tools/pkg/keys`. Symptom-to-cause is not
obvious from the error, which is why it is written down here.

Rotation: generate a new key (`--gen-key` in a fresh GNUPGHOME), publish it as an
extra key in the keyring package, sign one release with both keys, then drop the
old key after guests have the new keyring.

## 9. Deviations from the plan (and why)

1. **`arch` accepts a list** (`["arm64", "amd64"]`) in addition to a single
   string. One manifest then builds both native arches; single-string manifests
   behave exactly as in the plan. Without this, every native package would need
   two nearly identical manifests.
2. **`--arch arm64` implies the arch-independent packages.** An archive without
   `hobbyos-base`/`hobbyos-archive-keyring` is unusable, so a native request also
   builds `Architecture: all`. `--arch all` alone still selects only those.
3. **Extra optional manifest keys** (priority, maintainer, recommends/provides/
   conflicts/..., homepage, source, essential). All plan keys are unchanged;
   unknown keys are still an error.
4. **`external-deps.txt` allowlist.** Dependency closure needs to know which
   dependencies are intentionally outside the archive: the `hobbyos-gui`
   OS-image virtual (plan §2.4) and the Linux-ABI libraries that resolve against
   pinned Ubuntu sources (plan §5). It is short, reviewed, and `--no-external`
   proves it is load-bearing.
5. **`Release: Date` is fixed by default** (2026-01-01T00:00:00Z, or
   `SOURCE_DATE_EPOCH`) so index bytes are reproducible; use `--date now` when
   deploying. OpenPGP signatures still carry a real creation time, so signed
   trees are not byte-identical.
6. **ar member mtimes are pinned** after `dpkg-deb` (which stamps the build
   time). dpkg/apt ignore ar header mtimes; this makes `.deb` builds
   byte-reproducible, which the test suite asserts.
7. **`repo.py --gen-key` bootstrap without `.deb` inputs** — first-time key
   creation would otherwise be a chicken-and-egg problem.
8. **`hobbyos-browser` payload** is `$OBJ_DIR/browser.bin`, produced by the
   WebKit/browser lane rather than the default OS makefile: package it with
   `--allow-missing` until that payload lands. `freedoom-wad` likewise needs
   `freedoom1.wad` placed at the repo root (Freedoom Phase 1 is redistributable;
   the shareware `doom1.wad` is deliberately not used).
9. **`xcompat` payloads** are read from `$OBJ_DIR/xcompat/`; the X11/xcompat
   lane keeps its stage outside `obj/` today (`$HOME/cp/x11-build/...`), so it
   must copy/stage into `obj/<arch>/xcompat/` before packaging.
10. **`stage-rootfs.sh`** (listed in plan §3) is not part of this lane — guest
    rootfs injection belongs to the `pkg/pkg-guest` lane.
11. **`Installed-Size`** is `sum(ceil(size/1024))` over regular files (dpkg's
    documented KiB definition), not `du` block allocation, so it is stable
    across filesystems.
12. **`tools/pkg/README.md`** is a short pointer; this document is the detailed
    one (the plan listed both).

## 10. Reproduce

```sh
# host tests (macOS or Linux)
tools/pkg/tests/run_all.sh

# build the real arch-independent packages with the real key
python3 tools/pkg/build.py --arch all --out-dir obj/pkg
python3 tools/pkg/repo.py --deb-dir obj/pkg --repo-dir obj/repo \
    --keyring-out tools/pkg/keys/hobbyos-archive.gpg
python3 tools/pkg/verify.py --repo obj/repo \
    --keyring tools/pkg/keys/hobbyos-archive.gpg

# full native set (needs a built OS tree; --allow-missing skips absent payloads)
python3 tools/pkg/build.py --arch both --allow-missing --out-dir obj/pkg

# Debian 13 installability
tools/pkg/tests/debian13_install_check.sh
```
