# HobbyOS Package Management & `.deb` Repository — Plan

Status: **v1.1 — gates P0–P4, P7 green; P5/P6 partial** (2026-12-13). Branch: `pkg/apt-repo`.
Owner: pkg swarm (parent + lanes `pkg/pkg-tools`, `pkg/pkg-inventory`, `pkg/pkg-guest`, `pkg/pkg-arm`, `pkg/pkg-vm`).

## Gate status (measured)

| Gate | Scope | Result | Evidence |
|---|---|---|---|
| P0 | `dpkg`+`apt` in a stock Debian 13 rootfs, **arm64** (HVF) | **PASS** | `docs/pkg-gate-arm64.md` |
| P0 | same, **x86_64** (linuxci, nested KVM) | **PASS** | `docs/pkg-gate-x64.md` |
| P1 | ARM64 C1 live gate re-run | **PASS** | `docs/pkg-gate-arm64-console.txt` |
| P2 | toolchain: build → repo → verify, host-side | **PASS** (41/41 suite; 14/14 verify) | `docs/pkg-toolchain.md` |
| P3 | guest `apt-get update`/`install` **from the HobbyOS archive**, signature enforced | **PASS** (arm64) | `docs/pkg-gate-p3-arm64.md` |
| P4 | dependency chain installs; dpkg-placed **native** `.BIN` executes | **PASS** (arm64) | `docs/pkg-gate-p3-arm64.md` |
| P5 | tampered/unsigned archive refused | **PASS** host-side (`verify.py` red cases) + guest (`rc=100` without keyring) | `docs/pkg-toolchain.md` §evidence, `docs/pkg-gate-p3-arm64.md` |
| P6 | remove + reinstall | **PASS** | `docs/pkg-gate-p3-arm64.md` |
| P6 | **upgrade N→N+1** from a two-version archive | **PASS** (20 checks; proven red with a deliberately broken v2) | `docs/pkg-gate-p6-upgrade-arm64.md` |
| P7 | repo VM hardened, patched, serving | **PASS** (hardening + patching + serving verified; the amd64 half of the pool is pending) | `docs/pkg-repo-vm.md` |

Verified archive: `http://192.168.0.30/hobbyos` — 8 arm64/all packages, signing key
`258086D8 297D CAB1 7C12 06A7 7E7B 1888 6653 7603`, private half only on the build
host. The amd64 half of the pool is the remaining build step.

## Known blockers / follow-ups (not gating the archive)

1. **x86_64 kernel `#GP` (vector 13) under sustained dpkg/apt I/O** — `RIP` symbolises
   to `start_scheduler` (`src/kernel/process.c:8449`), `[BADVEC] … in_user=1`,
   `pid=-1`; seen in 4 of 6 boots that ran `cmd | head -n 1` (SIGPIPE-killed
   children), absent in the one boot without it. Mechanism unproven — needs a
   dedicated lane with the BADVEC/DR instrumentation, not a guess. Full record:
   `docs/pkg-gate-x64.md` §B1.
2. **`ext2_lock` held across NVMe writes with busy-spin waiters** — `[E2W] ext2_lock
   wait 2000 ms`, `[YLOCK-WEDGE]`; the same install took 43 s warm vs 1550 s cold.
   Performance, not correctness. `docs/pkg-gate-x64.md` §B2.
3. **`hobbyos-ldso` is a packaging trap on `ARCH=intel`**: `Makefile:3551-3555`
   overwrites 44 static binaries with `DYN/*.BIN` (`PT_INTERP /LDHOBBY.SO`,
   `DT_NEEDED [LIBC.SO]`). Measured on the arm64 build: `WC.BIN`, `PONG.BIN`,
   `browser.bin`, `doom.bin` are flat/static (no `PT_INTERP`), so the arm64
   manifests are correct as built — the amd64 set must either ship `hobbyos-ldso`
   as a dependency or be built from the non-DYN targets. `docs/pkg-inventory.md` §edges.
4. **Desktop `/APPS` entries are untested on a framebuffer** — the scan
   (`src/user/desktop.c`, `menu_add_scanned`) is in this branch and compiles, and
   the shell resolves `/APPS` (`src/user/sh.c`), but no gate has booted the GUI
   desktop with a package-installed app. Gates so far prove install + exec, not menu
   rendering.

Scope of this document: how `dpkg` + `apt` run on HobbyOS, how HobbyOS ships its
optional applications and libraries as `.deb` packages with real dependencies, how
a HobbyOS apt archive is generated and signed, and how the archive is served from a
hardened Proxmox guest on `c2`.

---

## 1. What already exists (measured, not assumed)

This work is an **extension of a proven stack**, not a green field. The Chrome
bring-up (`docs/chrome-acceptance-report.md`, merged on `main`) already delivered
the hard part:

| Capability | Evidence | Where |
|---|---|---|
| `dpkg` runs unmodified (Debian 13, 432-package DB) on **both** arches | Gate C3 `test_chrome_install.sh` (x86_64) / `tools/gate/t3_arm64_c1_debian13.sh` (arm64) | `main` |
| `apt-get install ./pkg.deb`, `apt-get update` over HTTPS against a real repo | Gate C3 + C5 | `tools/chrome/test_chrome_install.sh` |
| `gpgv` / `sqv` signature verification, tamper rejection (`rc=100`) | Gate C5 Phase B.2 | `tools/chrome/test_chrome_autoupdate.sh` |
| Signed APT mirror generator (InRelease + Release.gpg + DEB822 `.sources`) | `tools/chrome/mk_signed_apt_mirror.py` | `main` |
| Reproducible Debian 13 rootfs builder, **amd64 + arm64** | `tools/chrome/mk_debian13_rootfs.sh` | `main` |
| Signed N-1 → N package upgrade, `dpkg --verify == 0` | Gate C5 Phase B.3 | `main` |

So `apt` and `dpkg` themselves are **not** the work. What does not exist yet, and is
the subject of this plan:

1. A **HobbyOS-owned archive**: HobbyOS's own optional programs/libraries packaged as
   `.deb` files, with a dependency graph — today only Google's `.deb` was ever installed.
2. A **packaging toolchain in the repo** (`tools/pkg/`) instead of a one-off test helper.
3. **Guest apt configuration** that points at the HobbyOS archive (keyring package,
   DEB822 source, pinning policy) rather than at `deb.debian.org`.
4. A **serving host**: the archive has been served from a Python `http.server` in a
   test; it needs a real, hardened, internet-facing-later VM.

## 2. Architecture

### 2.1 Two userlands, one package manager

HobbyOS executes two kinds of program, and the archive must serve both:

| Kind | Format | Where it runs | Package `Architecture:` |
|---|---|---|---|
| **Native HobbyOS** (`DOOM.BIN`, `CALC.BIN`, `WC.BIN`, browser flat image) | HobbyOS flat `.BIN` / `.ELF`, custom libc | HobbyOS kernel loaders, desktop menu scans `/` and `/GAMES` | `arm64`, `amd64` (per-arch build) or `all` (data) |
| **Linux-ABI** (ported ELF: `chrome`, `steam`, `rimworld`, `jdk`, X11/xcompat DSOs, GNU tools built for glibc) | ELF64 + glibc pin (`/lib/x86_64-linux-gnu`, `/lib/aarch64-linux-gnu`) | Linux-ABI compat layer (`src/kernel/linux_compat*.c`) | `amd64` / `arm64` |

Both are installed by the same `dpkg`. Native payloads install into the HobbyOS
namespace (`/APPS/*.BIN`, `/GAMES/*`); Linux-ABI payloads install into FHS paths
(`/usr/bin`, `/usr/lib/...`) inside the Linux-ABI root. The distinguishing rule for
packaging is therefore **payload kind**, expressed as the component a package lives in.

### 2.2 Archive layout (Debian archive format, not flat)

```
dists/stable/
  InRelease                     (clearsigned, primary)
  Release, Release.gpg          (detached, for older clients)
  main/binary-amd64/Packages{,.gz,.xz}
  main/binary-arm64/Packages{,.gz,.xz}
  hobbyos/binary-all/Packages{,.gz}
  hobbyos/binary-amd64/...
  hobbyos/binary-arm64/...
pool/
  main/h/hobbyos-base/hobbyos-base_1.0.0_all.deb
  main/h/hobbyos-games/hobbyos-games_1.0.0_arm64.deb
  hobbyos/n/nano/nano_5.9-1_amd64.deb
```

* **`main`** — HobbyOS platform packages (runtime meta, keyring, native apps, games,
  xcompat library set). `Origin: HobbyOS`, `Label: HobbyOS`, `Suite: stable`,
  `Codename: stable`, `Architectures: amd64 arm64 all`, `Components: main hobbyos`.
* **`hobbyos`** — optional/extra applications (bigger ports: browser, JDK, Steam
  helper, LibreOffice-class apps), so a minimal system can live on `main` alone.
* Version scheme: `<upstream>-<hobbyos-revision>` (e.g. `1.0.0-1`), monotonic per
  package; `hobbyos-base` carries the OS generation in `Provides: hobbyos-runtime (= N)`.
* `Priority: optional` everywhere except the keyring (`important`).

### 2.3 Guest configuration

Installed by the `hobbyos-archive-keyring` package (shipped *inside* the rootfs image,
so a fresh guest can bootstrap from the archive without a trust prompt):

```
/usr/share/keyrings/hobbyos-archive.gpg          binary keyring, mode 0644
/etc/apt/sources.list.d/hobbyos.sources          DEB822:
    Types: deb
    URIs: http://repo.c.sarahkaylor.com/hobbyos   (IP until DNS/port-forward lands)
    Suites: stable
    Components: main hobbyos
    Architectures: arm64 amd64          (per-guest)
    Signed-By: /usr/share/keyrings/hobbyos-archive.gpg
/etc/apt/apt.conf.d/99hobbyos                    Acquire::Languages "none"; no recommends
/etc/apt/preferences.d/10hobbyos                 Pin: origin "repo.c.sarahkaylor.com"  Pin-Priority: 900
```

**Trust rules (hard):** `Acquire::AllowInsecureRepositories "false"` and
`AllowDowngradeToInsecureRepositories "false"`; the archive is signed by the HobbyOS
archive key (RSA-4096, offline-capable, exported `gpg` + `sqv`-compatible); the
private key lives only in `tools/pkg/keys/` (gitignored) and on the repo VM with
mode 0600 — never in a package, never in git.

### 2.4 Dependency model

* `hobbyos-base` (`all`) — `Provides: hobbyos-runtime (= <gen>)`, `Conflicts:` with
  nothing; installed by every rootfs image. Everything native depends on it:
  `Depends: hobbyos-base (>= 1.0)`.
* Native GUI apps → `Depends: hobbyos-base, hobbyos-gui (>= 1.0)` where
  `hobbyos-gui` is a virtual provided by the framebuffer/window runtime.
* Games with data → split `game` + `game-data` (e.g. `doom` + `freedoom-wad`),
  so the WAD is optional and the engine package stays small.
* Linux-ABI packages declare the **real** library dependencies
  (`Depends: libc6 (>= 2.31), libx11-6, libgl1`) — this is what will later resolve
  against Ubuntu (see §5).
* Every package gets `Installed-Size`, `Section`, `Maintainer`, `Homepage`-or-`Source`,
  and a multi-line `Description`; `dpkg-deb --build --root-owner-group -Zxz`.

## 3. Toolchain (new, in-tree)

```
tools/pkg/
  README.md
  pkgs/*.toml            one manifest per package (declarative, reviewable)
  build.py               manifest -> staged root -> dpkg-deb  (host: dpkg-deb required)
  repo.py                pool + dists + Packages + Release + InRelease, signing
  verify.py              gate: layout, hashes, signature, arch coverage, dependency closure
  stage-rootfs.sh        inject keyring + DEB822 source into a Debian 13 rootfs image
  tests/                 host-side tests for build.py/repo.py/verify.py (no guest needed)
  keys/                  (gitignored) archive signing key + public keyring
```

Manifest shape (TOML, one file per package):

```toml
name = "hobbyos-games"
version = "1.0.0-1"
arch = "arm64"            # or "amd64", "all"
component = "main"
section = "games"
depends = ["hobbyos-base (>= 1.0)", "hobbyos-gui (>= 1.0)"]
description = """Classic HobbyOS games ..."""
files = [
  { src = "$OBJ_DIR/pong.bin",    dest = "/APPS/PONG.BIN", mode = "0755" },
]
```

`build.py` resolves `$OBJ_DIR` from `--build-dir`/`obj/<arch>`, so packaging never
builds the OS — it packages what `make` produced (single responsibility, and it keeps
the archive reproducible from a known-good tree).

## 4. Workstreams and gates

| Gate | Claim proven | Method |
|---|---|---|
| **P0** | Baseline: `dpkg`+`apt` work in a stock Debian 13 rootfs on **x64 (c2 KVM)** | reuse `tools/chrome/test_chrome_install.sh` skeleton, minimal variant |
| **P1** | Baseline on **arm64 (local HVF)** | `tools/gate/t3_arm64_c1_debian13.sh` (C1 gate) |
| **P2** | Toolchain: manifests build to valid `.deb`s; repo generation + signature verify host-side | `tools/pkg/tests`, `dpkg-deb -I`, `gpgv --keyring` |
| **P3** | Archive reachable from a guest; `apt-get update` succeeds against it, signature enforced | guest: `apt-get update -o Acquire::AllowInsecureRepositories=false` |
| **P4** | `apt-get install <pkg>` resolves a **dependency chain** (≥2 packages) and files land | guest: install `hobbyos-games` + dep, `dpkg -L`, checksum compare |
| **P5** | Negative tests: tampered `Packages`/`InRelease` rejected; unsigned repo refused | guest + host |
| **P6** | Removal/upgrade: `apt-get remove` clean; N→N+1 upgrade of one package | guest |
| **P7** | Repo VM: hardened, patched, serving both arches, survives reboot | host: `lynis`/manual checklist, `unattended-upgrades --dry-run`, reboot |

## 5. Ubuntu-sourced dependencies (future, planned now)

Goal: libraries and self-contained programs from Ubuntu, never the Linux core.

* **Source of truth**: `jammy`/`noble` **only** for `lib*` and leaf programs.
* **Mechanism**: pinned `apt` sources with `Pin-Priority` **below** the HobbyOS
  archive and a `Package:` allowlist generated by `tools/pkg/ubuntu-allowlist.py`
  (`libc6`, `libstdc++6`, `zlib1g`, `libx11-6`, ... explicitly enumerated).
* **Guardrails** (enforced at install time, not by trust):
  1. `apt` pre-install hook (`/etc/apt/apt.conf.d/99hobbyos-guard` +
     `DPkg::Pre-Install-Pkgs`) that **aborts** on any package matching
     `^(linux-|linux-image|linux-headers|systemd|udev|dbus|grub|shim|initramfs|gdm3|lightdm|sddm|xorg-server|mesa-)`.
  2. `dpkg` `--no-triggers` is *not* used; instead the blocklist covers trigger-heavy
     packages, and `--force-*` is forbidden in the shipped configuration.
  3. A repo-side filter in `repo.py --ubuntu-mirror` that refuses to index a blocked
     package even if the allowlist drifts.
* **Why this cannot break the OS**: HobbyOS's kernel is not a `.deb`; the Linux-ABI
  root is a guest filesystem. The risk is not "replacing the kernel", it is pulling a
  package whose maintainer scripts call unsupported syscalls — hence the shell
  allowlist plus per-package smoke test before it enters the allowlist.

## 6. Repository VM (`c2`, VMID 112)

| Property | Value |
|---|---|
| Guest | Debian 13 (trixie) genericcloud, 2 vCPU, 2 GiB, 20 GiB on `c2flash` |
| Address | static `192.168.0.30/24`, gw `192.168.0.1`, DNS `192.168.0.1` |
| Names | hostname `repo`, FQDN `repo.c.sarahkaylor.com` (DNS record + port-forward pending; nginx `server_name` accepts both) |
| Service | nginx, read-only docroot `/srv/hobbyos-repo`, HTTP/80 now, TLS-ready vhost for later |
| Access | SSH keys only (`sarah@…` ed25519 already authorized via cloud-init), `PermitRootLogin no`, `PasswordAuthentication no`, `AllowUsers sarah`, fail2ban sshd jail |
| Patching | `unattended-upgrades` with security origin only, `APT::Periodic` on, reboot 03:30 if required |
| Hardening | nftables default-deny inbound (22 from LAN, 80 LAN now), `kernel.unprivileged_bpf_disabled=1`, `net.ipv4.conf.all.rp_filter=1`, no compilers, no `sudo` for the web user, docroot root-owned 0755, no directory listing, `server_tokens off` |
| Integrity | archive files owned `root:root`, deploy over `rsync` from the build host over SSH, GPG-signed metadata verified after every deploy |

Rationale for Debian over Ubuntu here: the archive is built with `dpkg-deb` on
`linuxci` (Ubuntu 26.04) but *validated against* Debian 13 `dpkg`/`apt` (1.22.x), which
is what ships in the HobbyOS Linux-ABI rootfs. Serving from the same distro keeps one
`apt`/`dpkg` behaviour to reason about, and Debian security support for trixie is
current.

## 7. Package set for the first archive (v0.1)

Representative, dependency-bearing, and each one exercises a different packaging rule:

| Package | Kind | Payload | Depends |
|---|---|---|---|
| `hobbyos-base` | meta, `all` | `/etc/hobbyos-release`, runtime marker | — |
| `hobbyos-archive-keyring` | data, `all` | keyring + DEB822 source | — |
| `hobbyos-desktop-apps` | native GUI, per-arch | `CALC/NOTES/CLOCK/SYSMON/HEX/TASKS/FIND/DIFF/UNIT/EDITOR.BIN` → `/APPS` | `hobbyos-base`, `hobbyos-gui` |
| `hobbyos-games` | native, per-arch | `PONG/MILLIPED/STARDUST/XNIBBLER/NES.BIN` → `/GAMES` | `hobbyos-base` |
| `doom` / `freedoom-wad` | split app+data | `DOOM.BIN` / `DOOM1.WAD` | `doom: freedoom-wad \| doom-wad` |
| `hobbyos-gnu-tools` | native CLI bundle | `WC/HEAD/TAIL/CUT/TR/PASTE/FOLD/NL/COMM/TSORT.BIN` → `/` | `hobbyos-base` |
| `hobbyos-xcompat` | Linux-ABI libs, `amd64` | `libX11.so.6`, `libGL.so.1`, six X-ext stubs | `libc6 (>= 2.31)` |
| `hobbyos-browser` | native, large | `BROWSER.BIN` (+ optional WebKit payload pkg) | `hobbyos-base`, `hobbyos-gui` |

Inventory lane expands this to *every* optional program/library in the tree
(`docs/pkg-inventory.md` + `tools/pkg/pkgs/*.toml`), with the rule: a package exists
iff the binary is not required to boot to a shell/desktop.

## 8. Risks and mitigations

| Risk | Why it bites | Mitigation |
|---|---|---|
| FAT16 8.3 naming vs. Debian paths | native payloads are uppercase 8.3 at the root; `/APPS` install breaks the menu if not scanned | extend the desktop scan to `/APPS` (kernel/userland change) before shipping native packages; keep `/` install as fallback |
| `dpkg` DB on the guest root is ext2/ext4 | FAT has no ownership/modes; native package installs onto FAT lose modes | native packages install payload only (`0755` implied by HobbyOS loader); modes are advisory on FAT |
| glibc pin drift | a package built for a newer glibc fails at `ld.so` | every Linux-ABI manifest declares `libc6 (>= N)`; `verify.py` refuses a package whose DT_NEEDED resolves outside the pin |
| TCG x64 boots are slow / flaky | verdicts on `ARCH=intel` locally cost minutes | x64 guest gates run on `c2` KVM (VM 220/112), ARM gates locally on HVF |
| Archive served from a home broadband IP | public port-forward exposes the VM | hardening §6, no shell/DB on it, read-only docroot, no user content, `fail2ban`, and the archive is public data (no secrets) |

## 9. Order of work

1. (parallel) repo VM provisioning · packaging toolchain · inventory · x64 baseline P0 · arm64 baseline P1
2. P2 host-side toolchain green → deploy archive to VM
3. P3/P4 guest `apt update`/`install` on x64 (c2) and arm64 (HVF)
4. P5/P6 negatives + upgrade
5. P7 hardening audit + docs (`docs/pkg-repo.md`) and merge of lanes into `pkg/apt-repo`
