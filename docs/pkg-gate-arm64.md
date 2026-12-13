# Package-manager gate (P0) — dpkg + apt on HobbyOS aarch64

Verdict: **PASS**. dpkg 1.22.22 and apt 3.0.4 run end-to-end on HobbyOS aarch64
against an unmodified Debian 13 (Trixie) arm64 rootfs: package DB query, live
`apt-get update`, `apt-get install`, `dpkg -L`/`-S`, `dpkg --verify` (whole DB,
zero mismatches), `apt-get remove`, and `dpkg-deb --info` on a `.deb` fetched by
`curl`. One boot, one program, no kernel faults, `e2fsck -fn` clean afterwards.

- Date: 2026-12-13 (UTC) · Host: macOS 27.2.1 Darwin-arm64, QEMU 10.2.2, HVF
- Worktree: `HobbyOS-pkg-arm`, branch `pkg/pkg-arm`, base `origin/main` @ `ae45e4848`
- Gate script: `tools/pkg/gate_p0_arm64.sh` (new, this lane)
- Pre-existing gate re-run live: `tools/gate/t3_arm64_c1_debian13.sh`

## Rootfs provenance

Built by `tools/chrome/mk_debian13_rootfs.sh --arch arm64` (linuxci), 432
packages, libc6 2.41-12+deb13u6, content 1121 MiB in a 4 GiB ext2 image.
Copied to `/tmp/hobbyos-chrome-rootfs/` and verified at both layers:

| layer | sha256 | checked against |
|---|---|---|
| `debian13-arm64-rootfs.ext2.zst` (409,563,019 B) | `1e0220938a2119cb56c27b36716480df1d1aea16de4d7b2b805a2b93f39d1c32` | `debian13-arm64-rootfs.sha256` — match |
| decompressed `debian13-arm64-rootfs.ext2` (4,294,967,296 B) | `6022e63fcc1429a63fac5f95f1007634b9b68ad7b30b9a7a3ff4f8de3fc59fb1` | `manifest.json:ext2_sha256` — match |

The manifest carries no `*.zst` digest field (only `ext2_sha256`), so the zst
digest is checked against the sibling `.sha256` file and the decompressed image
against the manifest. Both pass; the decompressed hash is the stronger check.

## Build and boot

```sh
make -j8 ARCH=arm MODE=test TOOLS_SKIP=1 BROWSER_SKIP=1 hobbyos.elf disk.img
```

3m48s cold. The gate rebuilds `hobbyos.elf`, asserts `file` reports `ARM
aarch64` (guards against a stale x86_64 ELF from a sibling `ARCH=intel` build),
`llvm-objcopy`s it to the ESP as `boot/hobbyos.bin`, decompresses the rootfs,
stages `/P0TEST.SH` + `/WAVE.CFG` on the ESP, assembles a 4 GiB GPT disk with
`tools/chrome/mk_chrome_disk.py`, and only then starts QEMU (staging and boot
never overlap).

Exact QEMU invocation (the `-kernel` ELF is the one just built, so the booted
kernel cannot be a stale copy inside `disk.img`):

```sh
qemu-system-aarch64 -M virt,gic-version=3,highmem=on -cpu host -accel hvf \
  -smp 8 -m 16384M \
  -display none -serial file:<run>/serial.log -action shutdown=poweroff \
  -kernel hobbyos.elf \
  -drive file=<run>/disk.img,if=none,format=raw,id=hd0 \
  -device virtio-blk-device,drive=hd0 \
  -netdev user,id=net0 \
  -device virtio-net-device,netdev=net0,mac=52:54:00:12:34:56 \
  -audiodev none,id=snd0 \
  -device virtio-sound-device,audiodev=snd0
```

Boot-to-halt was 19.67 s wall (HVF); the whole gate including decompress, disk
assembly and fsck is 23 s. `tools/gate/t3_arm64_c1_debian13.sh` boots in 5.94 s.

## Gate 1 — `tools/gate/t3_arm64_c1_debian13.sh` (pre-existing, live network)

`C1_OFFLINE=0 C1_TIMEOUT=240`. Serial log:
`evidence/pkg-arm64/c1-live-20261213T004322Z/serial.log`.
Line numbers are lines in `docs/pkg-gate-arm64-console.txt`.

| probe | verdict | exact console line | line |
|---|---|---|---|
| `uname -a` | PASS | `[C1] uname: Linux hobbyos 6.1-hobbyos #1 HobbyOS aarch64 GNU/Linux` | :8 |
| `id` | PASS | `[C1] id: uid=0(root) gid=0(root) groups=0(root)` | :9 |
| `pipe (tr)` | PASS | `[C1] pipe: HELLO-ARM64` | :10 |
| `readlink /usr/bin/python3` | PASS | `[C1] readlink-py3: python3.13` | :11 |
| `symlinkat+readlinkat` | PASS | `[C1] symlink+readlink: /etc/os-release` | :12 |
| `linkat+renameat2+unlinkat` | PASS | `[C1] link+mv+cat: hello-vfs` | :13 |
| `dpkg (pkg DB)` | PASS | `[C1] dpkg: Debian 'dpkg' package management program version 1.22.22 (arm64). pkgs=432` | :14 |
| `apt-get` | PASS | `[C1] apt-get: apt 3.0.4 (arm64)` | :15 |
| `gpgv` | PASS | `[C1] gpgv: gpgv (GnuPG) 2.4.7` | :16 |
| `curl` | PASS | `[C1] curl: curl 8.14.1 (aarch64-unknown-linux-gnu) ... OpenSSL/3.5.10 ...` | :17 |
| `python3` | PASS | `[C1] python3: Python 3.13.5` | :18 |
| `python3 threads+ssl+urandom` | PASS | `[C1] py3 ok: 41c40cbffddad13d OpenSSL 3.5.10 1 Dec 2026 urandom= 16 total_mb= 4096 avail_mb= 2973` | :19 |
| `ALSA virtio-snd` | PASS | `card 0: VirtIO [VirtIO SoundCard], device 0: virtio-snd [VirtIO PCM 0]` | :21 |
| live HTTPS | PASS | `HTTP/2 200` | :23 |
| live `apt-get update` | PASS | `Fetched 10.2 MB in 2s (4206 kB/s)` | :25 |
| C1 payload marker | PASS | `[C1] === ALL PASS ===` | :26 |

C1 verdict line: `PASS [arm64-c1/hvf]: Debian 13 (Trixie, glibc 2.41) ARM64 Gate
C1 verified (0 ENOSYS, e2fsck clean).`

## Gate 2 — `tools/pkg/gate_p0_arm64.sh` (new, live network)

`--timeout 240 --pkg hello`. Serial log:
`evidence/pkg-arm64/p0-20261213T005208Z-51752/serial.log`, verdict JSON beside
it. Each row below is a gating regex in the gate's verdict step: the run is PASS
only if every one of these lines appears and no forbidden marker does.

| probe | verdict | exact console line | line |
|---|---|---|---|
| `dpkg --version` | PASS | `[P0] dpkg-version: Debian 'dpkg' package management program version 1.22.22 (arm64).` | :31 |
| `dpkg --print-architecture` | PASS | `[P0] dpkg-arch: arm64` | :32 |
| `dpkg-query -W \| wc -l` | PASS | `[P0] dpkg-query-count: 432` | :33 |
| `apt-get --version` | PASS | `[P0] apt-version: apt 3.0.4 (arm64)` | :35 |
| `apt-get update` rc | PASS | `[P0] apt-update-rc: 0` | :37 |
| `apt-get update` fetched | PASS | `[P0] apt-update-fetched: Fetched 10.2 MB in 3s (4081 kB/s)` | :38 |
| `curl` pool `.deb` | PASS | `[P0] deb-curl: 52660 bytes` | :44 |
| `dpkg-deb --info` rc | PASS | `[P0] deb-info-rc: 0` | :50 |
| `dpkg-deb` Package | PASS | `[P0] deb-info-package: hello` | :46 |
| `dpkg-deb` Architecture | PASS | `[P0] deb-info-arch: arm64` | :48 |
| `apt-get install -y --no-install-recommends` | PASS | `[P0] install-rc: 0` | :57 |
| installed status | PASS | `[P0] installed-status: ii` | :62 |
| `dpkg -L hello` | PASS | `[P0] dpkg-L: /usr/bin/hello` | :67 |
| `dpkg -S /usr/bin/hello` | PASS | `[P0] dpkg-S: hello: /usr/bin/hello` | :74 |
| installed binary runs | PASS | `[P0] run-installed: Hello, world!` | :75 |
| `dpkg --verify` (whole DB) | PASS | `[P0] verify-rc: 0` | :76 |
| `dpkg --verify hello` rc | PASS | `[P0] verify-pkg-rc: 0` | :78 |
| `dpkg --verify hello` output | PASS | `[P0] verify-pkg-lines: 0` | :79 |
| `apt-get remove -y` | PASS | `[P0] remove-rc: 0` | :81 |
| package gone after remove | PASS | `[P0] removed-query: absent` | :83 |
| payload marker | PASS | `[P0] === ALL PASS ===` | :91 |
| clean kernel halt | PASS | `System halt from CPU 2.` | :94 |

Supporting values from the same run (`verdict.json`):

| field | value |
|---|---|
| dpkg DB entries, all `ii` | `432`, non-`ii` count `0` |
| `apt-get update` | `Fetched 10.2 MB in 3s (4081 kB/s)` from `deb.debian.org` + `security.debian.org` |
| pool path | `pool/main/h/hello/hello_2.10-5_arm64.deb` |
| `.deb` fetched by curl | `52660 bytes`, sha256 `7a917c7f44fbd3373dff0f35a0b6bdf8ef564ff90579d8b130ff52fbf33fce1f` — identical to an independent host-side `curl` of the same pool path |
| installed version | `2.10-5` |
| `dpkg -L` entries | `143` |
| `dpkg --verify` over **all 432 packages** | rc `0`, **`0` difference lines** |
| count after remove | `432` (back to baseline) |
| `dpkg -i` on the curl-fetched `.deb` (informational) | rc `0`, status `ii`, binary runs |
| offline `e2fsck -fn` on ext2 p2 | clean |

`dpkg --verify` scanning the whole 432-package DB and reporting zero mismatches
is the strongest single line here: every `md5sums` entry dpkg recorded matches
the bytes on the ext2 root after a live install/remove cycle.

## Negative controls (proof the green is load-bearing)

**Network is genuinely required, not shadowed by a local cache.**
`tools/pkg/gate_p0_arm64.sh --offline` (skips `apt-get update`/curl) goes red
with `install-rc: 100` and the exact apt text:

```
[P0] apt-update: SKIPPED (offline)
[P0] install-rc: 100
[P0] install-err: E: Unable to locate package hello
[P0] installed-status:
```

Log: `evidence/pkg-arm64/probe-offline/serial.log`. So the live `install-rc: 0`
above came from the network, not from pre-seeded lists or a cached `.deb`.
(`--offline` is therefore only green on an image that carries
`/var/lib/apt/lists` and a cached `.deb`; on this stock image it is a control.)

**The deadline actually kills the guest.**
`--timeout 1` produces
`QEMU stopped by TERM->KILL escalation in 1.11s (marker=no, fatal=no)` and a red
verdict listing the missing probes — no fake pass from an exit code.
Log: `evidence/pkg-arm64/probe-timeout1/gate.log`.

## Harness defect found and fixed in this lane

First P0 run failed with the exact line:

```
/usr/bin/bash: /boot/P0TEST.SH: No such file or directory
```

Cause: the kernel mounts the ESP **at `/boot`**, so an ESP file `P0TEST.SH`
appears in the guest as `/boot/P0TEST.SH`; the ESP's own `boot/` subdirectory
appears as `/boot/boot/` (see `src/user/ext2_root_test.c:686`, which stats
`/boot/boot/limine.conf`). The payload had been staged at `esp/boot/P0TEST.SH`,
i.e. `/boot/boot/P0TEST.SH`. Fixed by staging to the ESP root. Anyone adding a
WAVE.CFG payload should keep this mapping in mind.

Note on the console: `[PFE]` lines around `/usr/bin/bash` are the kernel's
normal demand-paging diagnostics (24 of them in the C1 log too), not faults.
The gate's forbidden set is `memory fault | Unhandled Synchronous | KERNEL PANIC
| [KERNEL] FATAL | Segmentation fault | [LCOMPAT] ENOSYS`, and none appeared.

## What this does and does not prove

Proves: dpkg's database and file-list machinery, its `.deb` reader
(`dpkg-deb --info/--contents/-f`), its integrity checker (`dpkg --verify`), and
dpkg's own install/remove path (`dpkg -i`/`-r`) all work on HobbyOS aarch64; apt
can resolve, download, unpack, configure and remove a package over live HTTPS;
the ext2 root stays consistent (`e2fsck -fn` clean) across an install/remove
cycle.

Does not prove: maintainer scripts that fork systemd/`adduser`-style helpers,
multi-package dependency resolution at scale, signature verification in the apt
`_apt` sandbox for an *installed* repo (C1 exercises `gpgv --version` and a live
`apt-get update`, which does verify `InRelease` signatures), or
upgrade/downgrade paths. `hello 2.10-5`'s control archive contains only
`./control` and `./md5sums` (checked on the host with
`bsdtar -xOf hello.deb control.tar.xz`), so scriptlet execution is still
unexercised by this gate.

## Reproduce

```sh
# one-time: rootfs to the default path, verified
rsync sarah@192.168.0.25:/home/sarah/rootfs-arm64/debian13-arm64-rootfs.ext2.zst \
      /tmp/hobbyos-chrome-rootfs/

make -j8 ARCH=arm MODE=test TOOLS_SKIP=1 BROWSER_SKIP=1 hobbyos.elf disk.img
tools/gate/t3_arm64_c1_debian13.sh                    # C1_OFFLINE=0 C1_TIMEOUT=240
tools/pkg/gate_p0_arm64.sh --timeout 240 --pkg hello  # this lane's gate
```

`gate_p0_arm64.sh` flags: `--timeout SEC`, `--offline`, `--accel hvf|tcg`,
`--rootfs PATH`, `--pkg NAME`, `--work-dir DIR`, `--reuse-disk`,
`--keep-disk`, `--no-build`. Every run gets a fresh timestamped work dir
(`evidence/pkg-arm64/p0-<runid>/`) holding `serial.log`, `gate.log`,
`verdict.json`, `e2fsck.log`; ~4 GiB intermediates are pruned unless
`--keep-disk`. Exit 0 = PASS marker present, 1 = FAIL, 2 = setup/build error.

## Evidence index

| artifact | path |
|---|---|
| committed console excerpt (C1 + P0 + halt) | `docs/pkg-gate-arm64-console.txt` |
| C1 serial + gate log | `evidence/pkg-arm64/c1-live-20261213T004322Z/serial.log`, `…/gate.log` |
| P0 canonical serial + gate log + verdict | `evidence/pkg-arm64/p0-20261213T005208Z-51752/{serial.log,gate.log,verdict.json}` |
| P0 offline control | `evidence/pkg-arm64/probe-offline/serial.log` |
| P0 deadline/escalation probe | `evidence/pkg-arm64/probe-timeout1/gate.log` |
| rootfs `.sha256` / `manifest.json` | `/tmp/hobbyos-chrome-rootfs/` |

`evidence/` is gitignored (regenerable), so the committed console excerpt in
`docs/` is the durable record; paths above are the local full logs.
