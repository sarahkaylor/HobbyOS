# P6 gate — the upgrade path (`1.0.0-1` → `1.0.0-2`), on HobbyOS aarch64

Verdict: **PASS**, and the gate is **proven falsifiable** (a deliberately broken v2
turns it red — see §3).

- Gate: `tools/pkg/gate_p6_upgrade_arm64.sh` (one boot, one program)
- Evidence: `evidence/pkg-arm64/p6-green2/` (pass), `evidence/pkg-arm64/p6-red2/` (fail)
- Archive: two versions of `hobbyos-games` published in one `dists/stable` tree —
  what a real repository looks like after a release, not a mutation between boots.

## 1. What the run proves

| Probe | Console line | Verdict |
|---|---|---|
| Index advertises the newer version | `candidate: 1.0.0-2` | ok |
| Old version installs explicitly | `apt-get install hobbyos-games=1.0.0-1` → `old-version-installed = 1.0.0-1`, `old-status = install ok installed` | ok |
| The v2-only file is genuinely absent first | `changelog-absent-before-upgrade = absent` | ok |
| Upgrade runs | `Preparing to unpack …hobbyos-games_1.0.0-2_arm64.deb`, `Unpacking hobbyos-games (1.0.0-2) over (1.0.0-1)`, `Setting up hobbyos-games (1.0.0-2)`; `upgrade-summary: 1 upgraded, 0 newly installed, 0 to remove` | ok |
| Version after upgrade | `new-version-installed = 1.0.0-2`, `installed-equals-candidate = 1.0.0-2` | ok |
| The new file is present **and is v2's** | `changelog-present-after-upgrade = present`, `changelog-content = hobbyos-games 1.0.0-2` | ok |
| Payload continuity — an upgrade is not a reinstall of everything | `payload-survived-upgrade = b5354810…` (same sha256 before and after) | ok |
| Integrity after upgrade | `verify-rc: 0 lines=0`, `dpkg-L-changelog: 1` | ok |
| A version the archive does not have is refused | `nonexistent-version-rc: 100`, `version-unchanged-after-refusal = 1.0.0-2` | ok |
| Reinstalling the same version is idempotent | `reinstall-rc: 0`, `version-after-reinstall = 1.0.0-2` | ok |

20 checks, `=== ALL PASS ===`.

## 2. How the two-version archive is built

`build.py` builds the shipped manifests (v1) and a derived copy of
`hobbyos-games.toml` with `version = "1.0.0-2"` plus one extra file
(`/usr/share/doc/hobbyos-games/CHANGELOG`) into the same pool; `repo.py` indexes
both stanzas; `verify.py` accepts them (unique `(package, version, arch)`). The
extra *file* matters: a version bump alone would be observable only in
`dpkg-query -W`, which cannot distinguish "upgraded" from "the DB was rewritten".

## 3. Falsifiability (the gate has been seen red)

`P6_BREAK_NO_CHANGELOG=1` publishes v2 **without** its new file, so the upgrade
still succeeds and only the observability check can catch it. Deployed and run:

```
BREAK: v2 published without the CHANGELOG entry
[P6] check-ok:   changelog-absent-before-upgrade = absent
[P6] check-FAIL: changelog-present-after-upgrade = absent (want /^present$/)
[P6] check-FAIL: changelog-content =  (want /^hobbyos-games 1.0.0-2$/)
[P6] === FAIL: 2 check(s) ===
VERDICT: FAIL — see evidence/pkg-arm64/p6-red2/serial.log
```

(Exit 1.) A first attempt at this red run used `--no-deploy` and came out **green**
— it re-ran against the archive already deployed, so the break never reached the
guest. That is recorded here because it is the exact shape of a false-green gate:
the knob has to reach the system under test.

## 4. Limits

- Downgrades are not exercised (`apt-get install pkg=<older>` with
  `--allow-downgrades`); HobbyOS's policy is forward-only, and the archive does
  ship old versions, so a deliberate downgrade would work mechanically.
- Conffile handling (`dpkg` `.dpkg-dist`/`.dpkg-new` on a modified config file) is
  untested — no shipped package owns a conffile yet. When one does, the upgrade
  gate needs a "modify the config, upgrade, expect a prompt/keep" case.
- Multi-package upgrades in one transaction (dependency chain upgraded together)
  are not exercised; the single-package path is what v0.1 has.
