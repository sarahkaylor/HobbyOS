# HobbyOS apt / .deb package management

Status: implemented and verified end-to-end on HobbyOS aarch64 (QEMU/HVF).

An installed HobbyOS system now carries a real Debian 13 `apt` + `dpkg` userland
and a seeded dpkg database.  From the native HobbyOS shell (or bash) a user can
run the same commands as on Ubuntu:

```sh
apt update
apt upgrade          # or: apt dist-upgrade
apt list --upgradable
dpkg -l
dpkg --verify hobbyos-core
```

The archive is the existing signed HobbyOS repository
(`http://192.168.0.30/hobbyos`, suite `stable`, components `main hobbyos`).
Upgrading updates the kernel image on the ESP (`hobbyos-kernel`), the core
applications (`hobbyos-core`) and the X11/IceWM display stack (`hobbyos-x11`).

## What is in the installed rootfs

`make disk.img` (for any non-`fat16` rootfs) now runs, after the normal userland
and X11 staging, three extra steps before packing the ext4 image:

1. **Debian 13 apt/dpkg runtime overlay** — `tools/pkg/stage_apt_stack.py`
   extracts a minimal, dependency-closed subset (42 packages, ~61 MiB, 543
   files + 41 symlinks) from the Debian 13 arm64/amd64 rootfs image using
   `debugfs`:
   - `apt`, `apt-get`, `apt-cache`, `/usr/lib/apt/methods/{http,https,file,...}`
   - `dpkg`, `dpkg-deb`, `dpkg-query`, `dpkg-split`, `dpkg-divert`, ...
   - `sqv` (apt signature verifier), `bash`, `dash`, `coreutils`, `tar`,
     `gzip`, `xz-utils`, `diffutils`, `libc-bin` (`ldconfig`), `sed`, `grep`
     and the shared libraries/loader they need.
   - It creates `/lib -> usr/lib`, `/bin/sh -> ../usr/bin/dash`, the
     `/var/lib/dpkg` + `/var/lib/apt` state directories, `/etc/passwd`,
     `/etc/group`, `/etc/nsswitch.conf`, and the repository configuration.
   - Flags: `--arch arm|arm64|intel|amd64`, `--rootfs-image PATH` (`.ext2` or
     `.ext2.zst`), `--repo-url URL`, `--check-image`, `--if-available`.
   - Make variables: `APT_STACK` = `auto` (default: stage if a Debian 13 rootfs
     image is found, otherwise warn and skip), `1` (require the image), `0`
     (disable); `APT_REPO_URL` (default `http://192.168.0.30/hobbyos`).
2. **Core `.deb` build** — `tools/pkg/build.py` builds `hobbyos-base`,
   `hobbyos-archive-keyring`, `hobbyos-kernel`, `hobbyos-core` and `hobbyos-x11`
   from `tools/pkg/pkgs/*.toml` into `obj/<arch>/pkg-debs/`.
   `build.py` gained two schema features for this:
   - per-file `arch = "arm64"|"amd64"` selection (one kernel manifest ships
     `hobbyos.bin` on arm64 and `hobbyos.boot.elf` on amd64);
   - `tree_src` directory entries with preserved modes/symlinks, used to ship
     `/X11`, `/ICEWM` and `/TERMINFO` inside `hobbyos-x11`.
3. **dpkg database seeding** — `tools/pkg/seed_rootfs_dpkg.py` registers those
   already-deployed packages in `obj/<arch>/rootfs_stage/var/lib/dpkg/status`
   plus `info/<pkg>.list` and `info/<pkg>.md5sums`, so dpkg knows version
   `1.0.0-1` owns the staged files and `apt upgrade` replaces them in place
   (including upgrading to `1.0.0-2` when the archive publishes it).

### Packages

The signed archive holds **27 arm64/all packages** covering every major program
staged in the HobbyOS rootfs (verified by `tools/pkg/gate_repo_complete_arm64.sh`):

| Package | Architecture | Payload |
|---|---|---|
| `hobbyos-base` | all | `/etc/hobbyos-release`, runtime generation marker, README |
| `hobbyos-archive-keyring` | all | keyring + apt source/policy/pinning config |
| `hobbyos-kernel` | arm64 / amd64 | `/boot/boot/hobbyos.bin` / `/boot/boot/hobbyos.elf` |
| `hobbyos-core` | arm64 / amd64 | `/SH.BIN`, `/DESKTOP.BIN`, `/CONSOLE.BIN`, `/LS.BIN`, `/CAT.BIN`, `/GREP.BIN`, `/SED.BIN`, `/SORT.BIN`, `/UNIQ.BIN`, basic shell utils |
| `hobbyos-x11` | arm64 / amd64 | `/XHOBBY.BIN`, `/ICEWM.BIN`, `/ICESH.BIN`, `/ICEWMBG.BIN`, `/XSESSION.BIN`, `/HBHOST.BIN`, `/XCALCR.BIN`, `/XEYESR.BIN`, trees `/X11`, `/ICEWM`, `/TERMINFO` |
| `hobbyos-desktop-apps` | arm64 / amd64 | `/CALC.BIN`, `/CLOCK.BIN`, `/DIFF.BIN`, `/EDITOR.BIN`, `/FILES.BIN`, `/FIND.BIN`, `/HEX.BIN`, `/NOTES.BIN`, `/SYSMON.BIN`, `/TASKS.BIN`, `/UNIT.BIN` |
| `hobbyos-games` | arm64 / amd64 | `/PONG.BIN`, `/MILLIPED.BIN`, `/STARDUST.BIN`, `/NES.BIN`, `/XNIBBLER.BIN`, `/GAMES/XNIBBLER.BIN` |
| `doom` / `freedoom-wad` | arm64 / all | `/DOOM.BIN`, `/DOOML.BIN`; Freedoom IWAD `/DOOM1.WAD` |
| `hobbyos-gnu-tools` | arm64 / amd64 | `/WC.BIN`, `/HEAD.BIN`, `/TAIL.BIN`, `/HEDGNU.BIN`, `/TAILGN.BIN`, `/CUT.BIN`, `/TR.BIN`, `/PASTE.BIN`, `/FOLD.BIN`, `/NL.BIN`, `/COMM.BIN`, `/TSORT.BIN`, `/EXPAND.BIN`, `/UNEXPAND.BIN`, `/CKSUM.BIN`, `/MD5SUM.BIN`, `/TAC.BIN`, `/CMP.BIN` |
| `hobbyos-build-tools` | arm64 / amd64 | `/MAKE.BIN`, `/MKFSFAT.BIN`, `/TOOLS/{MAKE,MKFSFAT,MCOPY,MDEL,MMD,TAR}.BIN` |
| `hobbyos-toolchain-llvm` | arm64 / amd64 | `/TOOLS/{CLANG,LLD,LLVMAR,OBJCOPY}.BIN`, tree `/TOOLS/RESDIR` |
| `hobbyos-ldso` | arm64 / amd64 | `/LDHOBBY.SO`, `/LIBC.SO`, `/HDYN.BIN`, `/LSDYN.BIN`, `/CATDYN.BIN` |
| `hobbyos-installer` | arm64 / amd64 | `/INSTALL.BIN`, `/sbin/hobbyos-install` |
| `hobbyos-fbcon` / `hobbyos-fsck` | arm64 / amd64 | `/FBCON.BIN`; `/FSCKEXT4.BIN`, `/sbin/fsck.ext4`, `/bin/fsck.ext4` |
| `hobbyos-nano` / `hobbyos-curses` | arm64 / amd64 | `/NANO.BIN`; `/CURSES.BIN` |
| `hobbyos-net-tools` / `hobbyos-proc-tools` | arm64 / amd64 | `/PING.BIN`, `/NC.BIN`, `/IFCONFIG.BIN`; `/PS.BIN`, `/FREE.BIN`, `/UPTIME.BIN`, `/KILL.BIN`, `/MONITOR.BIN` |
| `hobbyos-x11-apps` | arm64 / amd64 | `/XCALC.BIN`, `/XEYES.BIN`, `/ANTFARM.BIN` |
| `hobbyos-gtk` / `hobbyos-parole` | arm64 / amd64 | `/GTK.BIN`; `/PAROLE.BIN` |
| `hobbyos-libreoffice` | arm64 / amd64 | `/SOFFICE.BIN`, `/SWRITER.BIN`, `/SCALC.BIN`, `/SIMPRESS.BIN`, `/SDRAW.BIN`, `/SMATH.BIN`, `/SBASE.BIN` |
| `hobbyos-browser` | arm64 / amd64 | `/BROWSER.BIN`, `/DEJAVU.TTF`, `/CERTS/CA.PEM`, `/HOME.HTM`, `/TALL.HTM` |
| `hobbyos-selfhost` / `hobbyos-selfhost-src` | arm64 / amd64 | `/SELFHOST.BIN`, `/BUILD_KERNEL.SH`; `/SRC.TAR`, tree `/src` |
| `hobbyos-xcompat` | amd64 | Linux-ABI x86_64 X11/GL DSOs under `/usr/lib/x86_64-linux-gnu` |

`make disk.img` builds and seeds **19 installed packages** (`PKG_INSTALLED`:
base, keyring, kernel, core, x11, desktop-apps, games, gnu-tools, build-tools,
ldso, installer, fbcon, fsck, nano, net-tools, proc-tools, x11-apps, curses,
selfhost).  Seeding materializes missing package metadata/docs into the rootfs
and records md5sums from the installed files so `dpkg --verify` is clean for the
whole database; the large optional packages remain in the archive for
`apt install`/`apt upgrade`.

Kernel path note: HobbyOS mounts the FAT ESP at `/boot`, so the file Limine
loads as `ESP:/boot/hobbyos.bin` is guest path `/boot/boot/hobbyos.bin`
(amd64 `/boot/boot/hobbyos.elf`).  `hobbyos-kernel` ships that exact path so an
apt kernel upgrade replaces the image Limine boots.

## Installer configuration

`src/user/installer` (USB/disk installer) now writes the apt repository setup
into every installed rootfs (`write_target_configs()`):

- `/usr/share/keyrings/hobbyos-archive.gpg` — binary keyring embedded from
  `tools/pkg/keys/hobbyos-archive.gpg` via generated header
  `src/user/installer/hobbyos_archive_key.h` (fingerprint
  `258086D8297DCAB17C1206A77E7B188866537603`).
- `/etc/apt/sources.list.d/hobbyos.sources` — DEB822:
  `Types: deb`, `URIs: <apt_url>`, `Suites: stable`,
  `Components: main hobbyos`, `Architectures: arm64|amd64`,
  `Signed-By: /usr/share/keyrings/hobbyos-archive.gpg`.
- `/etc/apt/apt.conf.d/99hobbyos` — `Acquire::Languages "none"`,
  recommends/suggests off, insecure/unauthenticated repositories refused,
  `APT::Sandbox::User "root"`.
- `/etc/apt/preferences.d/10hobbyos` — `Pin: release o=HobbyOS`,
  `Pin-Priority: 900`.

`install_config_t.apt_url` defaults to `http://192.168.0.30/hobbyos` and can be
overridden with `--apt-url <url>` (also `apt_url=` in config parsing).
Host tests cover the generated files (`make installer_host_test`).

## Shell + Linux-ABI prerequisites fixed

- `src/user/sh.c`: a bare command name that is not found as a HobbyOS `.BIN`
  now falls back to `/usr/bin/<cmd>`, `/bin/<cmd>`, `/usr/sbin/<cmd>`,
  `/sbin/<cmd>` exactly as typed, so the native HobbyOS shell resolves
  `apt`, `apt-get`, `dpkg` to the Linux-ABI binaries.
- `src/include/linux_syscall.h`: added AArch64 SysV semaphore numbers
  (`semget 190`, `semctl 191`, `semtimedop 192`, `semop 193`).  Without them
  the shared compat table fell back to x86_64 numbers where `semget=64`
  shadowed arm64 `write(64)` (and `semop=65`/`semctl=66` shadowed `readv`/
  `writev`), which broke every dynamic glibc binary on arm64.
- `src/kernel/linux_compat_misc.c`: `link()`/`linkat()` falls back to a
  byte-copy when the filesystem has no hard links (FAT ESP) and the source is a
  regular file.  dpkg needs `link()` to make its backup link before unpacking a
  kernel upgrade onto `/boot`.
- `src/kernel/linux_uname.c` + `Makefile` `KERNEL_RELEASE`: kernel release string
  is build-time overridable (default `6.1-hobbyos`) with a stamp dependency so a
  rebuilt kernel package reports e.g. `6.1-hobbyos-2` in `uname -r`.

## Building and publishing a new version

```sh
# repo host (packaging machine): bump `version = "..."` in the manifest(s)
python3 tools/pkg/build.py --arch arm64 --out-dir debs
python3 tools/pkg/repo.py --deb-dir debs --repo-dir repo --architectures "arm64 all" \
    --gpg-home tools/pkg/keys/gnupg
python3 tools/pkg/verify.py --repo repo --keyring tools/pkg/keys/hobbyos-archive.gpg
SRC=repo bash tools/pkg/deploy_repo.sh
```

Inside HobbyOS: `apt update && apt dist-upgrade` (or `apt upgrade`).

## Verification gate

`tools/pkg/gate_apt_upgrade_arm64.sh` builds an installed disk with the apt
stack + seeded v1 packages, publishes a signed two-version archive
(`v1 = 1.0.0-1`, `v2 = 1.0.0-2`) on a local HTTP mirror (`10.0.2.2` from the
guest), then:

1. Boot 1 (MODE=test kernel): `apt-get update`, `apt-get -y dist-upgrade` (or
   `--verb upgrade`) upgrades `hobbyos-core`, `hobbyos-x11`, `hobbyos-kernel`
   from `1.0.0-1` to `1.0.0-2`; verifies changelogs, payload hashes,
   `dpkg --verify` clean, and no packages left upgradable; switches
   `/boot/WAVE.CFG` to the host-staged `/boot/VERIFY.SH`.
2. Boot 2 (UEFI + Limine, no `-kernel`): the upgraded ESP kernel boots and
   `/boot/VERIFY.SH` asserts `uname -r == 6.1-hobbyos-2`, all three package
   versions are `1.0.0-2`, the ESP kernel SHA-256 matches v2 and the core
   changelog is present.

Final run (fresh full build, `--verb dist-upgrade`, 2026-12-15):

| Check | Result |
|---|---|
| `make ... APT_STACK=1 disk.img` with staged apt stack + seeded 19 packages | PASS |
| `apt-get update` from signed archive (`InRelease`, `main/all`, `main/arm64`) | rc 0, 3 Get lines |
| `apt-get -y dist-upgrade` (`hobbyos-core`, `hobbyos-x11`, `hobbyos-kernel` 1.0.0-1 → 1.0.0-2) | rc 0 |
| `dpkg --verify` for core / x11 / kernel | rc 0, 0 lines each |
| `dpkg --verify` (whole 19-package seeded database) | rc 0, 0 lines |
| `tools/pkg/gate_repo_complete_arm64.sh` full archive gate | **PASS** — 27 strict arm64/all debs, signed archive verify PASS, 0 dependency failures, 0 duplicate ownership, 5/5 core packages, 8/8 core payloads, 83/83 major programs |
| ESP kernel payload SHA-256 changed to v2 | PASS |
| Boot 2 UEFI/Limine boots upgraded kernel, `uname -r` = `6.1-hobbyos-2` | PASS |
| Same gate with `--verb upgrade` | PASS |
| Native `/SH.BIN` running `apt --version`, `apt update`, `apt -y dist-upgrade` | PASS (all 3 upgraded) |
| `tools/pkg/tests/run_all.sh` (packaging toolchain host suite) | PASS 45/45 |
| `tools/pkg/tests/prepare_fixtures.py` | PASS (52 .debs across both arches) |
| `make installer_host_test` | PASS (174 install checks + TUI tests) |

### Live repository server publication

The complete 27-package archive (all arm64/all `main` + `hobbyos` components) was
published to the current repository server (`192.168.0.30`, docroot
`/srv/hobbyos-repo`, via the repo VM's deploy-only rsync path). Served bytes were
checked against the locally verified tree:

- served `Release` SHA-256 matches local `5de5185b6755e1075aff90240f99be6d5f63a77b03eec7b9bae51468eb109d21`
- served `InRelease` / `Release.gpg` verify with the HobbyOS public keyring
- 27 unique packages across `dists/stable/{main,hobbyos}/binary-{arm64,all}/Packages`;
  every pool file SHA-256 matches its Packages stanza
- HTTP 200 for `InRelease`, `Packages`, `hobbyos-archive.gpg` and pool `.deb`s;
  docroot files are root:root 0644/0755
- deployed public keyring byte-identical to `tools/pkg/keys/hobbyos-archive.gpg`

Live guest check through a tunnel to `192.168.0.30` (HobbyOS rootfs sources URL
rewritten to the tunnel port):

| Check | Result |
|---|---|
| `apt-get update` from live archive | rc 0; fetched `InRelease [5616 B]`, `main/arm64`, `main/all`, `hobbyos/arm64` |
| `apt-cache policy hobbyos-core` / `hobbyos-gtk` | Candidate `1.0.0-1` |
| `apt-get --reinstall install hobbyos-core` | rc 0, reinstalled 240 kB package |
| `apt-get install hobbyos-gtk` (previously unseeded optional app) | rc 0, installed 5.1 MB package, `/GTK.BIN` present |
| `dpkg --verify` whole database after installs | rc 0, 0 lines |
| `apt-get -s dist-upgrade` | 0 packages to install |

Evidence logs from the final runs: `/tmp/aptgate-final4/gate.log`,
`/tmp/aptgate-final4/serial-boot1.log`, `/tmp/aptgate-final4/serial-boot2.log`,
`/tmp/aptgate-final4-upgrade.out`; repo completeness: `/tmp/repo-complete-final/`
(`gate-summary.txt`, `major-programs.txt`, `dependency-failures.txt`); live server
guest check: `/tmp/aptreal-serial2.log`.

## Installer VM end-to-end validation

The installer was exercised through a real unattended QEMU/HVF installation
(`tools/test_usb_installer_e2e.py --arch arm --usb-img hobbyos-usb.img
--target-mb 512 --keep-tmp`), not only host unit tests:

| Stage | Result |
|---|---|
| USB image build (`mkusb.py --arch arm ... --root-dir obj/arm/rootfs_stage --slim`) | 243 MiB GPT ESP + ext4 live rootfs, `e2fsck -fn OK` |
| Phase 1 — two-disk QEMU install (USB + blank target.img, unattended `INSTALL.MODE`) | clean poweroff in 9.94s |
| Phase 2 — host verification of target.img | GPT valid, `fsck.fat -n` PASS, `e2fsck -fn` PASS, `/etc/hostname=hobby-e2e`, `DESKTOP=icewm`, IceWM binaries present |
| Phase 3 — USB detached, boot target.img alone | installed HobbyOS (IceWM) boots cleanly in 6.80s; installer mode not entered |
| Installed rootfs apt config via debugfs | `/etc/apt/sources.list.d/hobbyos.sources` has `URIs: http://192.168.0.30/hobbyos`, `Architectures: arm64`, `Signed-By: /usr/share/keyrings/hobbyos-archive.gpg`; `99hobbyos` and `10hobbyos` match the apt-stack templates; keyring SHA-256 matches the repo keyring |
| Installed rootfs package database | 19 packages in `/var/lib/dpkg/status`; all **292 md5sum entries** across installed packages match the installed files (0 missing, 0 mismatch) on the untouched target image |
| In-guest apt on installed rootfs (test kernel boot; sources URL tunneled to live server because the Mac subnet is firewalled from `192.168.0.30`) | `apt-get update` rc 0 (fetched `InRelease [5616 B]`, `main/arm64`, `main/all`, `hobbyos/arm64`); `apt-get -s dist-upgrade` = 0; `apt-get --reinstall install hobbyos-core` rc 0; `apt-get install hobbyos-gtk` rc 0 (`/GTK.BIN` present); `dpkg --verify` clean (only the intentionally rewritten sources line differs during the tunnel test) |

Fixes made from this VM run:
- `tools/mkusb.py` `--slim` now preserves files owned by seeded dpkg
  packages (`NES.BIN`, `TEST.BIN`, `CATDYN/HDYN/LSDYN`, `SELFHOST.BIN`,
  `BUILD_KERNEL.SH`, `/TOOLS/{MAKE,MCOPY,MDEL,MMD,MKFSFAT,TAR}.BIN`,
  `/GAMES/XNIBBLER.BIN`) so a slim installer media still yields a clean
  installed dpkg database.
- `src/user/installer/install_engine.c` writes `99hobbyos` and `10hobbyos`
  byte-identical to the apt-stack templates, keeping `dpkg --verify` clean in
  the post-install state.
- The archive was rebuilt from the same desktop-kernel/installer build used to
  make the USB image and redeployed to `192.168.0.30` (Release SHA-256
  `5de5185b6755e1075aff90240f99be6d5f63a77b03eec7b9bae51468eb109d21`,
  gpg signature verified, 27 packages across `main`/`hobbyos` components).

Evidence: `/tmp/inst-e2e3.log` (installer phases), `/tmp/instapt5-serial.log`
(in-guest post-install apt), `/tmp/inst3-root.ext4` (installed target root
partition used for md5 checks).

