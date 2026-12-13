# P3/P4 gate — install from the HobbyOS archive, then run what it installed

Verdict: **PASS** (2026-12-13, arm64, QEMU HVF on macOS). Two boots, one program
each. Boot 1 installs from `http://192.168.0.30/hobbyos` with the Debian sources
disabled; boot 2 executes a **native `.BIN` that dpkg installed**, on the HobbyOS
loader.

- Gate script: `tools/pkg/gate_p3_arm64.sh` (two-boot, regex-marker verdicts)
- Evidence: `evidence/pkg-arm64/p3-run4/` (`serial-boot1.log`, `serial-boot2.log`, `gate.log`)
- Archive: `hobbyos` component set built by `tools/pkg/build.py --arch arm64 --build-dir obj/arm`,
  assembled and signed by `tools/pkg/repo.py` (key `7E7B188866537603`, fingerprint
  `258086D8297DCAB17C1206A77E7B188866537603`), verified by `tools/pkg/verify.py`
  (14/14 checks), deployed with `tools/pkg/deploy_repo.sh`.
- Rootfs: Debian 13 arm64 (glibc 2.41), `sha256 6022e63f…`, 432 packages.

## What boot 1 proved (Debian userland, bash, `/boot/P3TEST.SH`)

| Probe | Observed console line | Verdict |
|---|---|---|
| Debian sources disabled for the run | `[P3] debian-sources-disabled: debian.sources` | ok |
| `guest-setup.sh` configures the archive | `[P3] setup: [guest-setup] configured. Next: …` / `setup-rc: 0` | ok |
| Keyring is a real public key **in the guest** | `[P3] check-ok: keyring-pubkeys = 1` | ok |
| Install gate + its blocklist present | `check-ok: gate-installed = yes`, `check-ok: blocklist-installed = 96` | ok |
| `apt-get update` **against the HobbyOS archive only** | `Get:1 http://192.168.0.30/hobbyos stable InRelease [5616 B]` … `Fetched 9364 B` | ok |
| `apt-get install` resolves the dependency | `Unpacking hobbyos-base (1.0.0-1)` then `Unpacking hobbyos-games`, `Unpacking hobbyos-gnu-tools`; `install-rc: 0` | ok |
| Dependency really installed | `check-ok: base-status (dependency) = install ok installed` | ok |
| Payloads landed where the runtime looks | `games-files: MILLIPED.BIN NES.BIN PONG.BIN STARDUST.BIN XNIBBLER.BIN`, `native-payload = present` (`/WC.BIN`) | ok |
| Ownership recorded in the DB | `dpkg-S-pong: hobbyos-games: /GAMES/PONG.BIN` | ok |
| `dpkg --verify` clean | `verify-games-rc: 0 lines=0`, `verify-gnu-rc: 0 lines=0` | ok |
| `apt-get remove` leaves the dependency | `after-remove-pong = absent`, `dep-survives-remove = install ok installed` | ok |
| Reinstall is idempotent | `reinstall-rc: 0`, `after-reinstall-pong = present` | ok |
| **Signature is load-bearing** | keyring removed + lists wiped → `no-keyring-update-rc: 100`; restored → `archive-usable-after-restore = 0` | ok |

## What boot 2 proved (HobbyOS native loader)

```
[WAVE-MANIFEST] /WC.BIN /etc/hostname
[WAVE-TRY] /WC.BIN
Loading program for scheduler (v2 AS): /WC.BIN
      1       1       8 /etc/hostname
[KERNEL] Process 4: /WC.BIN exited unexpectedly or gracefully.
```

`/WC.BIN` did not exist before boot 1 installed `hobbyos-gnu-tools` from the
archive (the same boot 2 on the earlier failed run printed
`Failed to open file: /WC.BIN`), so this line is attributable to the package:
dpkg placed a **native** flat `.BIN` and the HobbyOS program loader executed it,
reading a Debian-userland file. Two ABIs, one package manager.

## Bugs this gate found (both were green-looking before)

1. **The install gate failed closed on the guest.** `guard_check.py` looked for
   `blocklist.txt` next to itself; the guest only had the policy directory, so
   every install aborted with `E: Sub-process …guard_check.py … returned an error
   code (2)`. Fixed by shipping the blocklist (`guest-setup.sh --blocklist`,
   installed to `/etc/hobbyos/pkg-policy/blocklist.txt`) and making the hook pass
   that path explicitly. The exit-2 was correct behaviour — the *deployment* was
   incomplete.
2. **The signature negative probe passed for the wrong reason.** Deleting the
   keyring and running `apt-get update` printed `Hit:1 … InRelease` and exited 0,
   because apt answered from cached lists it had already verified. The probe now
   wipes `/var/lib/apt/lists/*` first and requires a non-zero exit; the control
   (restore keyring → rc 0) is in the same run.
3. **The first version of this gate reported `ALL PASS` with the install failed**
   — the payload printed the marker unconditionally and boot 2's marker matched
   the `[WAVE-MANIFEST]` echo rather than the program's output. Now every check
   goes through `req <name> <value> <regex>`, the final marker depends on
   `FAILS == 0`, and boot 2's marker is a regex on wc's own output
   (`^\s*\d+\s+\d+\s+\d+\s+/etc/hostname`).

## Reproduce

```bash
# rebuild the arm64 archive after a `make ARCH=arm` (payloads come from obj/arm)
python3 tools/pkg/build.py --arch arm64 --build-dir obj/arm --out-dir build/pkg/arm64
python3 tools/pkg/repo.py --deb-dir build/pkg/arm64 --repo-dir build/pkg-repo/hobbyos \
        --architectures "arm64 all" --gpg-home tools/pkg/keys/gnupg
python3 tools/pkg/verify.py --repo build/pkg-repo/hobbyos --keyring tools/pkg/keys/hobbyos-archive.gpg
SRC=build/pkg-repo tools/pkg/deploy_repo.sh

# and the gate
tools/pkg/gate_p3_arm64.sh --no-build
```

## Limits

- The archive is arm64-only so far; the amd64 half of the pool needs an
  `ARCH=intel` build (the x64 lane runs on `c2`, where the same gate applies with
  an amd64 rootfs).
- Boot 2 proves *execution*, not GUI rendering: `/WC.BIN` is a CLI program. A
  desktop-menu check for `/APPS` and `/GAMES` entries (the `desktop.c` change in
  this branch) is a separate, framebuffer-bound gate.
- `hobbyos-xcompat` is amd64-only by design and is not in this arm64 index.
