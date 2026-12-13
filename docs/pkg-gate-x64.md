# Gate P0 (packaging) — `dpkg` + `apt` inside HobbyOS x86_64

**Measured:** 2026-12-13 UTC, linuxci (Ubuntu 26.04, 48 cores, nested KVM), QEMU 10.2.1.
**Tree:** `HobbyOS-pkg-guest` @ `ae45e484` + `605fb300` (branch `pkg/pkg-guest`),
built with `make -j32 ARCH=intel TOOLS_SKIP=1 BROWSER_SKIP=1 MEDIA_SKIP=1 disk.img`
(MODE=desktop, DESKTOP=icewm default), ELF32/Intel-80386 kernel.
**Guest root:** stock Debian 13 (trixie) ext2 image from
`tools/chrome/mk_debian13_rootfs.sh --arch amd64` — 435 packages, glibc
`2.41-12+deb13u6`, 4096 MiB, sha256 `a48c0b923084ccc7…`
(`evidence/pkg-x64/rootfs-manifest.json`).
**Harness:** `tools/pkg/gate_p0_x64.sh` — one boot, one in-guest program
(`/XSTART.TXT` → `/bin/bash /var/tmp/pkg_p0_gate.sh`), one marker line.

---

## 1. Verdict: **PASS**

```
[P0PKG] VERDICT PASS checks=dpkg,count,apt,sources,net,update,install,dpkg-L,hello,verify,remove,gone
```

Run `20261213T032003Z` (log `evidence/pkg-x64/run-final/serial.log`), 46 min of
guest time (update 137 s, install 1550 s, remove 900 s — see B2). The gate exits
0 only on that marker; QEMU's exit status is ignored.

Two caveats, both measured and both in §5:

* **B1** — 4 of the 6 earlier gate boots that reached the guest died with a kernel `#GP` (vector 13,
  `start_scheduler`) during heavy dpkg/apt I/O. The green run is the first one
  after every early-closing reader (`cmd | head -n 1`) was removed from the
  in-guest program; the correlation is recorded, the mechanism is **not** proven.
* **B2** — the same work ranges from 43 s to 1550 s depending on host page-cache
  state and `ext2_lock` contention. Green means correct, not fast.

## 2. Probe table

| # | probe (in-guest) | verdict | exact console line | log |
|---|---|---|---|---|
| 1 | `dpkg --version` | PASS | `dpkg_version=Debian 'dpkg' package management program version 1.22.22 (amd64).` | `run-final/serial.log` |
| 2 | installed package count | PASS | `package_count=435` | same |
| 3 | `apt-get --version` | PASS | `apt_version=apt 3.0.4 (amd64)` | same |
| 4 | apt sources (DEB822) | PASS | `apt_uris=http://deb.debian.org/debian http://security.debian.org/debian-security` · `apt_suites=trixie trixie-updates trixie-security` | same |
| 5 | `apt-get check` | PASS | `apt_check_rc=0 lines=3` | same |
| 6 | network control (guest → mirror) | PASS | `net_http_code=200 curl_err=` | same; host control `network-control.txt` (200/200) |
| 7 | `apt-get -o Acquire::Languages=none update` | PASS | `apt_update_rc=0 secs=137 lines=12 gets=10` · `apt_update_indices=7 inrelease=3` · `Fetched 10.3 MB in 41s (254 kB/s)` | same |
| 8 | `apt-get install -y --no-install-recommends hello` | PASS | `install_rc=0 secs=1550` · `Unpacking hello (2.10-5) … Setting up hello (2.10-5) …` | same |
| 9 | dpkg database status | PASS | `dpkg_status=install ok installed` | same |
| 10 | `dpkg -L hello` (files landed) | PASS | `dpkg_L_count=143` · `dpkg_L_bin=/usr/bin/hello` | same |
| 11 | installed binary runs | PASS | `hello_output=Hello, world!` | same |
| 12 | `dpkg --verify hello` | PASS | `verify_pkg_rc=0 lines=0` (`verify_pkg_out=` empty) | same |
| 13 | `apt-get remove -y hello` | PASS | `remove_rc=0 secs=900` · `Removing hello (2.10-5) …` | same |
| 14 | package gone | PASS | `after_remove_dpkg=gone` · `after_remove_bin=absent` | same |
| 15 | apt consistent after remove | PASS | `apt_check_after_remove_rc=0` · `package_count_after=435` | same |
| 16 | final marker | PASS | `VERDICT PASS checks=dpkg,count,apt,sources,net,update,install,dpkg-L,hello,verify,remove,gone` | same |
| — | `--offline` mode (local dpkg only) | PASS | `VERDICT OFFLINE-PASS checks=dpkg,count,apt,sources,apt-check,dpkg-L,verify` (`dpkg_L_count=463` for coreutils, `verify_pkg_rc=0 lines=0`) | `run-offline/serial.log` |

In-guest program staged in that run: `run-final/pkg_p0_gate.sh`
(sha256 `28b9fdd3b5b43ff67a43664aecc14fde32f29d19acfbad07465aa74ebf738c30`, byte-identical to the heredoc in the committed gate script).

## 3. The QEMU line

The gate takes the Makefile's own `QEMU_CMD` from
`make -n -o disk.img ARCH=intel TOOLS_SKIP=1 BROWSER_SKIP=1 MEDIA_SKIP=1 QEMU_SMP=4 QEMU_ARGS="-enable-kvm -display none" run`
and applies exactly these substitutions (recorded per run in `qemu.cmd`):
`-serial stdio` → `-serial file:<run>/serial.log[.N]`,
`file=disk.img` → `file:<run>/gate-p0.disk.img`,
`-pflash <make default>` → `-pflash <run>/ovmf[.N].fd`, every
`-display <backend>` → a single `-display none` (headless).

The line that booted the green run (paths trimmed; the full text is
`evidence/pkg-x64/run-final/qemu.cmd`):

```bash
qemu-system-x86_64 -M q35,vmport=on -cpu host -smp 4 -m 12288M \
  -pflash <run>/ovmf.fd -serial file:<run>/serial.log \
  -device pcie-root-port,id=pcie.1,bus=pcie.0,slot=1 \
  -drive file=<run>/gate-p0.disk.img,format=raw,id=disk0,if=none \
  -device nvme,drive=disk0,serial=1234,bus=pcie.1 -device edu \
  -netdev user,id=net0 -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56 \
  -device virtio-tablet-pci -action shutdown=poweroff -enable-kvm -display none
```

`-smp 4` is the gate's default (`QEMU_SMP`); the Makefile default is 8. A boot
that never reaches the kernel is retried once with a fresh firmware copy (B6);
the attempt number is in `qemu.cmd` and the log suffix (`serial.log.2`).

## 4. Rootfs

| field | value |
|---|---|
| distro | debian-13-trixie, amd64 |
| built (UTC) | 2026-12-13T00:56:00Z |
| packages | 435 |
| glibc | 2.41-12+deb13u6 |
| content / image | 1113 MiB / 4096 MiB |
| ext2 features | `filetype sparse_super large_file` (HobbyOS RW allowlist) |
| sha256 | `a48c0b923084ccc742996e38cb242a20173702c31f4db8200be1b94123d1aab7` |
| apt sources | `http://deb.debian.org/debian` trixie/trixie-updates, `http://security.debian.org/debian-security` trixie-security |
| apt config | `Acquire::Languages "none"`, no recommends/suggests |

## 5. Blockers and warts

### B1 — guest kernel `#GP` (vector 13) under sustained dpkg/apt I/O

Four gate boots died the same way; the first boot without early-closing pipes passed.

```
[BADVEC] fatal frame=0x00000000745A9210 in_user=1 vector_slot=0x00000000745A9318 cs_slot=0x00000000745A9328
[BADVEC] entry slots unchanged: frame=0x00000000745A9210 v=13 cs=0x0000000000000008 entry_pid=-1 cpu=0
[KERNEL] FATAL: Exception in Kernel Mode! Vector: 13 Error Code: 0x0000000000000000
  RIP: 0x0000000070147B17  RSP: 0x00000000745A9350
  CS:  0x0000000000000008  SS:  0x0000000000000010  RFLAGS: 0x0000000000010046
  RAX: 0x4C46505B00000000  RBX: 0x0000000000000800  RCX: 0xFFFF800020000000  RDX: 0x0
  RDI: 0x000000022058A000  RSI: 0x0000000000000001  RBP: 0x00000000745A9C80
  ERR: 0x0  R8: 0x00000000713E4794  R9: 0x0000000070146D5C  R10: 0x1  CPU: 0  pid: -1
[PANIC-SINK-VIOLATION] panic_puts from a returning path (suppressed=1)
[KERNEL] FATAL kernel-mode fault, halting this CPU: vector=13 rip=0x0000000070147B17 cr2=0x00000010802B655C pid=-1 err=0
```

`llvm-addr2line -e hobbyos.elf 0x70147B17` → `start_scheduler` at
`src/kernel/process.c:8449` (idle context, `pid=-1`); `RAX` holds the bytes of a
`[PFL…` console row, and `cr2` in the last occurrence is a **user** address
(`0x10802B655C`) — the fault is in the scheduler/console path, not in apt's code.
Immediately before each one, `dpkg` was spinning in `read`
(`[THRW] pid=239 … run=1.00 blk kern=0.99 … ksys 0:0.99`).

Occurrences: `20261213T020624Z` (during `apt-get update`),
`20261213T022138Z` (during the whole-database `dpkg --verify`),
`20261213T024838Z` and `20261213T030435Z` (right after the package-scoped
verify, as `apt-get remove` started). Logs:
`evidence/pkg-x64/run-20261213T020624/serial.log`,
`evidence/pkg-x64/run-20261213T022138/serial.log`.

**Correlation, not a root cause:** all four panicking boots ran an in-guest
program containing `dpkg --version | head -n 1` / `apt-get --version | head -n 1`
(the kernel logged `[PIPE_WRITE_EPIPE]` and `Process N: … exited (signal 13)` for
the killed child). The green boot is the first with those replaced by
`sed -n '1p'` (drain, no early close). One earlier boot with the pipes
(`20261213T012112Z`) did **not** panic, so the hypothesis is unproven; the next
lane should reproduce it in isolation before trusting it.

### B2 — `ext2_lock` held across NVMe writes, waiters busy-spin (performance)

```
[E2W] ext2_lock wait 2000 ms: holder pid=53 site=0x700261A9 held_ms=2000 waiter site=0x700271D5
[YLOCK-STALL] site=ext2_lock lock=ext2_lock addr=0xFFFF800200D1E988 pc=0x5 extra=0x100000 cpu=3
[YLOCK-WEDGE] site=ext2_lock lock=ext2_lock addr=0xFFFF800200D1E988 pc=0x7 extra=0x2 cpu=0
[YLOCK-OWNER] ext2_lock pid=157 cpu=7 pcb_live=1 ost=3 osys=3
[BLKTOK] at-ylock-wedge … holder pid=157 cpu=7 held_ms=2 site=0x7017BAAA st=3 kern=0 osys=3 on_cpu=7
```

`0x7017BAAA` → `nvme_ns1_write_internal` at `src/kernel/virtio_blk.c:2415`: the
lock is held inside an NVMe write. Emission sites: `src/kernel/ext2_vfs.c:ctx_lock()`
(`[E2W]` wait report, 2000 ms threshold) and `src/kernel/lockscale.c:ylock_acquire()`
(`[YLOCK-STALL]`/`[YLOCK-WEDGE]`, which spins rather than parks, by design — see
the comment above the report).

Same work, same image, wall-clock spread:

| boot | `apt-get update` | `apt-get install` | `apt-get remove` |
|---|---:|---:|---:|
| diagnostic, warm host cache | 113 s | 43 s | 29 s |
| `20261213T022138Z` | 717 s | 183 s | (killed by B1) |
| `20261213T032003Z` (green) | 137 s | **1550 s** | **900 s** |

The download/parse is 40–50 s in every case; the rest is cache build + lock waits.
Correctness is unaffected — every probe that ran passed.

### B3 — from-scratch x11 `glib` stage fails on the pinned clang (fixed here)

`third_party/x11/cross/meson-{intel,arm}.ini` passed
`-Wno-unused-but-set-global` (GCC-only) in `c_args`. meson probes `c_args` with
`-Werror=unknown-warning-option`, so on clang 21.1.8 every probe fails:

```
error: unknown warning option '-Wno-unused-but-set-global'; did you mean '-Wno-unused-but-set-variable'? [-Werror,-Wunknown-warning-option]
third_party/x11/build/intel/src/glib/meson.build:1634:2: ERROR: Problem encountered: Compiler provides no native 16-bit integer type
```

Fixed in commit `605fb300` (both cross files).

### B4 — the x11 `gtk` stage is macOS-only as written (workaround)

`third_party/x11/build-gtk.sh:61-70` replaces the prefix's `glib-compile-resources`
& friends with `/opt/homebrew/bin/*` so the **host** can run them. On Linux that
path does not exist, so GTK's ninja executes the HobbyOS-target binary:

```
FAILED: [code=96] gdk/gdkresources.c
…/prefix/bin/glib-compile-resources gdk/gdk.gresource.xml …
ninja: build stopped: subcommand failed.
```

The gate does not need GTK — the icewm desktop's required bins are
`XHOBBY.BIN ICEWM.BIN` (`Makefile:3019`) — so the build ran the X11 stages
`clientlibs extlibs curses server icewm clients` and skipped `gtk`. Consequence
in the guest, one optional row:
`[XSESS] note: cannot spawn /GTK.BIN errno=2 (optional, skipped)`.

### B5 — builder prerequisite: `gettext`

`libXpm`'s `cxpm` needs `xgettext`; linuxci had none:
`/bin/bash: line 1: xgettext: command not found` → `make[3]: *** [Makefile:676: cxpm.po] Error 127`.
Fixed with `apt-get install -y gettext`. Any x64 builder needs it.

### B6 — OVMF sometimes finds no loader on a freshly assembled disk (retried)

3 of 10 boots fell through to PXE on the first attempt
(`BdsDxe: failed to load Boot0002 "UEFI QEMU NVMe Ctrl 1234 1" …: Not Found`,
`PXE-E16: No valid offer received`), then booted with a fresh firmware copy. The
gate treats "no `Mode:`/`[KERNEL]` line + PXE fallback after 120 s" as a
retryable boot failure and tries once more.

### B7 — apt cannot open a pty for its log (cosmetic)

`remove_tail` carries `E: Can not write log (Is /dev/pts mounted?) - posix_openpt (2: No such file or directory)`.
HobbyOS's rootfs has `/dev/pts` but nothing mounts a devpts there, so apt's
log-through-a-pty path fails; apt continues and exits 0. Same class as the
`apt-get update` warning text on a stock Linux chroot, not a packaging failure.

## 6. Reproduce

```bash
# on the x64 Linux builder (linuxci), from the tree root:
make -j32 ARCH=intel TOOLS_SKIP=1 BROWSER_SKIP=1 MEDIA_SKIP=1 disk.img

# rootfs (once; needs root/debootstrap):
sudo bash tools/chrome/mk_debian13_rootfs.sh --arch amd64 --out-dir /var/tmp/pkg-gate-rootfs

# the gate (online):
tools/pkg/gate_p0_x64.sh --rootfs /var/tmp/pkg-gate-rootfs/debian13-amd64-rootfs.ext2 --timeout 3600

# local dpkg probes only, no NIC:
tools/pkg/gate_p0_x64.sh --offline --rootfs /var/tmp/pkg-gate-rootfs/debian13-amd64-rootfs.ext2
```

Exit 0 only when the marker says PASS (or OFFLINE-PASS); the run directory under
`evidence/pkg-x64/<UTC>-<rev>/` keeps `serial.log`, `qemu.cmd`, `build.log`,
`rootfs-*.log`, `gate.log` and (with `KEEP_DISK=1`) the assembled disk.

Knobs: `--timeout` (per boot attempt, default 3600 s), `--log`, `--rootfs`,
`--no-build`, `--offline`; env `JOBS`, `QEMU_SMP` (default 4), `TOOLS_SKIP`,
`BROWSER_SKIP`, `MEDIA_SKIP`, `KEEP_DISK=1`, `VERIFY_ALL=1` (whole-DB
`dpkg --verify`, off by default — B1).

## 7. Evidence index (`evidence/pkg-x64/`, gitignored)

| file | what |
|---|---|
| `rootfs-manifest.json` | Debian 13 amd64 rootfs manifest |
| `rootfs-build.log` | full `mk_debian13_rootfs.sh` log |
| `network-control.txt` | control: the same `Release` URL from linuxci and the Mac (200/200) |
| `run-final/serial.log` | **the green run**: every row + the PASS marker |
| `run-final/qemu.cmd` | exact QEMU line for the green run |
| `run-final/pkg_p0_gate.sh` | exact in-guest program of the green run |
| `run-20261213T022138/serial.log` | B1: #GP during the whole-DB verify (all earlier probes green) |
| `run-20261213T020624/serial.log` | B1: #GP during `apt-get update` |
| `run-offline/serial.log` | `--offline` boot: `VERDICT OFFLINE-PASS` |
| `diag/diag1.log` | diagnostic boot (warm cache): update 113 s, install 43 s, remove 29 s, all rc=0 |
