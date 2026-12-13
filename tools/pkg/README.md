# HobbyOS packaging toolchain (`tools/pkg`)

Manifest-driven `.deb` builder, signed Debian archive generator and verification
gate for the HobbyOS package archive. Full usage, schema, evidence and key
management: [`docs/pkg-toolchain.md`](../../docs/pkg-toolchain.md).

```sh
python3 tools/pkg/build.py --arch both --arch all          # obj/pkg/*.deb
python3 tools/pkg/repo.py  --deb-dir obj/pkg --repo-dir obj/repo --gen-key \
        --keyring-out tools/pkg/keys/hobbyos-archive.gpg    # dists/ + pool/, signed
python3 tools/pkg/verify.py --repo obj/repo \
        --keyring tools/pkg/keys/hobbyos-archive.gpg        # gate: exit 0/1

tools/pkg/tests/run_all.sh              # host tests (macOS or Linux)
tools/pkg/tests/run_remote.sh linuxci   # same suite on a real dpkg/gpg host
tools/pkg/tests/debian13_install_check.sh   # Debian 13 container install check
```

* `pkgs/*.toml` — one manifest per package (the plan's schema; `arch` may be a
  list so one manifest builds both native arches).
* `external-deps.txt` — dependency names satisfied outside this archive
  (Linux-ABI libs per plan §5, plus the `hobbyos-gui` OS-image virtual).
* `keys/` — **gitignored** signing key home (`keys/gnupg`); the public keyring
  `keys/hobbyos-archive.gpg` is committed. The private key never leaves this
  directory (and never goes to the repo VM).

Requirements: Python ≥ 3.11 (tomllib), `dpkg-deb` (macOS: `brew install dpkg`),
`gpg`/`gpgv` for signing. No guest, root or network needed for the tests.
