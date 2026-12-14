# Steam on HobbyOS x86_64 — Gate S0 Measured Evidence Pack & Gap Analysis

**Measured date:** 2026-12-14 UTC  
**Measurement environment:** Dedicated Proxmox VM `350` (`steam-x64-builder`, `192.168.0.23`) on `c2` — Debian GNU/Linux 13 (Trixie, `amd64`), Linux `6.12.121+deb13-cloud-amd64`, `glibc 2.41-12+deb13u6`, 32 vCPUs (`cpu: host`), 64 GiB RAM (1 GiB hugepages), 250 GiB disk.  
**HobbyOS baseline audited:** `/Users/sarah/Documents/GitHub/HobbyOS-steam-x64`, branch `steam-x64`, base `origin/main` commit `f8e3c045751824fb1ec768cffff79f72bed4e13e` (245 wired Linux x86_64 syscalls across `src/kernel/linux_compat*.c`, `src/kernel/ext2_compat.c`, `src/kernel/tmpfs_compat.c`, `src/kernel/vfs_compat.c`, and `src/kernel/arch/x64/trap.c`).

---

## 1. Executive Summary & Definitive 32-bit vs 64-bit Verdict

> **Verdict:** The 2026 official Steam installer (`steam_latest.deb`, `steam-launcher 1:1.0.0.87`) is **NOT pure 64-bit x86_64**. An authentic end-to-end install → bootstrap → self-update → Steam Login screen flow relies on **both** 32-bit IA-32 (`ELFCLASS32` / `EM_386`) and 64-bit (`ELFCLASS64` / `EM_X86_64`) executables depending on phase and client mode:

1. **Install & Bootstrap (`steam_latest.deb` → `bootstraplinux_ubuntu12_32.tar.xz`):**
   - `steam_latest.deb` (`Architecture: amd64`) ships **no 64-bit `steam` binary**. Its bootstrap archive `/usr/lib/steam/bootstraplinux_ubuntu12_32.tar.xz` contains **39 `ELF32 / EM_386`** files and **15 `ELF64 / EM_X86_64`** files.
   - `/usr/bin/steam` → `/usr/lib/steam/bin_steam.sh` unpacks `bootstraplinux_ubuntu12_32.tar.xz` into `~/.local/share/Steam/` and runs `steam.sh`, which executes **`ubuntu12_32/steam`** (`ELF 32-bit LSB pie executable, Intel i386`, interpreter `/lib/ld-linux.so.2`).
   - On pure-`amd64` Debian 13 (before `dpkg --add-architecture i386`), `ubuntu12_32/steam` runs using **`libc6-i386`** (`/lib32/libc.so.6` + `/lib/ld-linux.so.2`, pulled in as a dependency of `steam-libs:amd64`) and downloads a **504,927 KB** self-update.
2. **Post-Update Client Modes (measured after self-update of `Oct 21 2026` build):**
   - **Default client (`ubuntu12_32/steam`):** **Mixed 32-bit + 64-bit.** `ubuntu12_32/steam` + `steamui.so` + `steamclient.so` + `steamservice.so` + `vgui2_s.so` are all `ELF32 / EM_386`; only `ubuntu12_64/steamwebhelper` (CEF 126) is `ELF64 / EM_X86_64`. Without `steam-libs-i386` (`libGL.so.1:i386`, `libdrm.so.2:i386`), `steam.sh` halts with a `zenity` error dialog.
   - **Opt-in 64-bit client (`STEAM_FORCE_CLIENT=steamrt64` / `.steam-enable-steamrt64-client`):** **64-bit client + container, with one optional 32-bit probe.** Updated `steam.sh` (dated `2026-10-02`) launches **`steamrt64/steam`** (`ELF64 / EM_X86_64`, `GLIBC_2.29`), which re-execs inside Steam Runtime 3c (`steamrt64/pv-runtime/steam-runtime-steamrt`) via `srt-client-container` → `pressure-vessel-wrap` → `srt-bwrap` → `pv-adverb` → `steamrt64/steam` → `steamrt64/steamwebhelper` (`ELF64`, CEF `126.0.6478.183`), reaching the authentic `"Sign in to Steam"` window in ~18 seconds under `Xvfb` + `icewm`.
   - **32-bit probe inside `pressure-vessel`:** Even on `steamrt64`, `pressure-vessel-wrap` executes `i386-linux-gnu-capsule-capture-libs` (`ELF32 / EM_386`) twice during container setup. When `i386-linux-gnu-capsule-capture-libs` was made non-executable (`chmod 000`), `pressure-vessel-wrap` tolerated the failure and still entered the container and launched `steamrt64/steam` + `steamwebhelper` (no abort in container setup).
3. **Critical HobbyOS x86_64 Architectural Implications:**
   - **HobbyOS x86_64 currently rejects all 32-bit ELFs:** `src/kernel/elf_image.c:100,110` requires `ELFCLASS64` and `EM_X86_64`; `src/kernel/arch/x64/boot.s:278-283` has no 32-bit user `CS` descriptor; `src/kernel/arch/x64/trap.c:7142-7168` does not configure `MSR_CSTAR`, `SYSENTER`, or ring-3 `int 0x80`; and none of the 17 IA-32 syscalls (`mmap2`, `stat64`, `lstat64`, `fstat64`, `fcntl64`, `set_thread_area`, etc.) exist.
   - **Container / Mount Namespace blocker:** `steamrt64` **mandates** `srt-client-container` → `pressure-vessel-wrap` → `srt-bwrap`, which requires `CLONE_NEWNS`, `mount(165)`, `umount2(166)`, `pivot_root(155)`, `mount_setattr(442)` (or graceful `-ENOSYS` fallback check), `/proc/sys/kernel/overflow{uid,gid}`, and `/proc/self/fd/<n>/<subpath>` traversal — all currently missing in HobbyOS (`CLONE_NEWNS` is explicitly refused in `linux_compat_thr.c:2272-2277` and `linux_compat_ns.c:2386-2389`).

---

## 2. Official `steam_latest.deb` & Bootstrap Archive Audit

### 2.1 Download & Package Metadata (`dpkg-deb -I`)
- **URL:** `https://cdn.fastly.steamstatic.com/client/installer/steam.deb`
- **SHA-256:** `765aba9a0ed339a50226ceb614fcc9879a991ba184098bc8de920efb12c714a4` (`20,379,390` bytes)
- **Package:** `steam-launcher` (`Source: steam`), **Version:** `1:1.0.0.87`, **Architecture:** `amd64`, **Multi-Arch:** `foreign`, **Installed-Size:** `20091` KiB
- **Pre-Depends:** `dpkg (>= 1.17.0)`
- **Depends:** `apt (>= 1.1), apt (>= 1.6) | apt-transport-https, ca-certificates, coreutils (>= 8.23-1~), curl, default-dbus-session-bus | dbus-session-bus | dbus-x11, file, libc6 (>= 2.15), libnss3 (>= 2:3.26), lsof, pkexec | policykit-1, python3 (>= 3.4), python3-apt, xdg-user-dirs, xterm | gnome-terminal | konsole, xz-utils, zenity`
- **Recommends:** `steam-libs-amd64, steam-libs-i386, sudo, xdg-desktop-portal, xdg-desktop-portal-gtk | xdg-desktop-portal-backend, xdg-utils | steamos-base-files`
- **Debian 13 `apt-get install` resolution:** Installed cleanly alongside `53` dependencies from Debian Trixie (`steam-libs:amd64 1:1.0.0.83~ds-3`, which pulls in `libc6-i386`, `bubblewrap`, `xdg-desktop-portal`, `zenity`, `lsof`, `xterm`, etc.).

### 2.2 Payload & Maintainer Scripts (`dpkg-deb -c`, `preinst`/`postinst`/`prerm`/`postrm`)
- **`preinst` / `prerm` / `postrm`:** Standard `dpkg-maintscript-helper rm_conffile` cleanup for legacy `/etc/apt/sources.list.d/steam.list` and `/etc/apt/trusted.gpg.d/steam.gpg`, plus removing `/var/lib/update-notifier/user.d/steam-install-notify`.
- **`postinst`:** Calls `udevadm control --reload-rules || true` and `udevadm trigger ... || true` for `uinput`, USB vendor `28de` (Valve), and `hidraw`; writes `/var/lib/update-notifier/user.d/steam-install-notify` if directory exists (`DisplayIf: test ! -x ~/.steam/steam/ubuntu12_32/steam`). All `udevadm` errors are masked with `|| true`.
- **Installed payload highlights (`dpkg-deb -c`):**
  - `/usr/bin/steam` → symlink to `../lib/steam/bin_steam.sh` (`#!/usr/bin/env bash`)
  - `/usr/bin/steamdeps` → symlink to `../lib/steam/bin_steamdeps.py` (`#!/usr/bin/env python3`)
  - `/usr/lib/steam/steam_launcher/{__init__.py,launcherutils.py}`
  - `/usr/lib/steam/bootstraplinux_ubuntu12_32.tar.xz` (`20,285,684` bytes, timestamp `2026-06-26 15:24`)
  - `/etc/apt/sources.list.d/{steam-stable.list,steam-beta.list}` + `/usr/share/keyrings/steam.gpg`
  - `/lib/udev/rules.d/{60-steam-input.rules,60-steam-vr.rules}`

### 2.3 Launcher Script Flow (`bin_steam.sh`, `bin_steamdeps.py`, `steam.sh`)
1. `bin_steam.sh` sets `STEAMCONFIG=$HOME/.steam`, `STEAMDATA=$HOME/.local/share/Steam` (or `$XDG_DATA_HOME/Steam`), unpacks `/usr/lib/steam/bootstraplinux_ubuntu12_32.tar.xz` with `tar xJf` into `$STEAMDATA`, creates `$HOME/.steam/steam` symlink, opens logging via `srt-logger`, runs `/usr/bin/steamdeps`, and `exec`s `$STEAMDATA/steam.sh`.
2. `bin_steamdeps.py` inspects `dpkg --print-architecture` (`amd64`) and `dpkg --print-foreign-architectures`. When `i386` is absent or apt cache is stale, it launches `xterm` (`steamdeps --interactive --update-apt`) to prompt the user to run `dpkg --add-architecture i386 && apt-get update` and install `steam-libs-i386`.
3. `bootstrap_unpack/steam.sh` checks `has_beta_optin` AND `.steam-enable-steamrt64-client` — **neither is set on initial install**, so it sets `PLATFORM=ubuntu12_32`, configures `LD_LIBRARY_PATH` + `steam-runtime` (Scout), runs `steam-runtime-check-requirements`, and invokes **`ubuntu12_32/steam`** (`ELF32`).
4. **Updated `steam.sh` (downloaded during initial self-update, timestamp `2026-10-02`):** Replaces `has_beta_optin` gating with direct opt-in via `STEAM_FORCE_CLIENT=steamrt64` (which touches `$STEAMROOT/.steam-enable-steamrt64-client`) or `STEAM_FORCE_CLIENT=ubuntu12_32` to switch back. When `.steam-enable-steamrt64-client` exists, `steam.sh` runs `create_legacy_entry_points` and launches **`"$STEAMROOT/steamrt64/steam" "$@"`.**

---

## 3. Complete ELF Binary Architecture Census (`file` & `readelf -h`)

### 3.1 Inside `bootstraplinux_ubuntu12_32.tar.xz` (54 ELFs total)
| Directory | `ELF32 / EM_386` | `ELF64 / EM_X86_64` | Key Executables & Linker |
|---|---:|---:|---|
| `linux32/` | 1 | 0 | `steamerrorreporter` (`/lib/ld-linux.so.2`) |
| `ubuntu12_32/` | 2 | 0 | `steam` (`/lib/ld-linux.so.2`), `crashhandler.so` |
| `ubuntu12_32/steam-runtime/` | 36 | 15 | 36 i386 DSOs; 6 x86_64 DSOs + 5 x86_64 tools (`srt-bwrap`, `srt-logger`, `steam-runtime-check-requirements`, `steam-runtime-identify-library-abi`, `steam-runtime-launch-client`, plus 4 other x86_64 ELFs) |
| **Total** | **39** | **15** | **Bootstrapper `ubuntu12_32/steam` is 100% 32-bit `EM_386`** |

### 3.2 Inside Self-Updated `~/.local/share/Steam/` (1,688 ELFs total after 505 MB update)
| Directory | `ELF32 / EM_386` | `ELF64 / EM_X86_64` | Key Executables & Notes |
|---|---:|---:|---|
| `bin/` | 0 | 1 | `ELF64` tool |
| `linux32/` | 3 | 0 | `steamerrorreporter`, `steamclient.so`, `crashhandler.so` |
| `linux64/` | 0 | 2 | `steamclient.so`, `crashhandler.so` |
| `steamrt32/` | 26 | 0 | 32-bit compatibility runtime DSOs/tools |
| `steamrt64/` | 605 | 1,103 | Top-level `steamrt64/steam` (`ELF64` PIE, `GLIBC_2.29`), `steamrt64/steamui.so`, `steamrt64/steamwebhelper` (`ELF64`, `GLIBC_2.29`), `steamrt64/steamsysinfo`, `steamrt64/steam_monitor`, `steamrt64/gamelauncher`, `steamrt64/steam-launch-wrapper` (`ELF64`); `steamrt64/reaper` is `ELF32 / EM_386`; `pv-runtime/` embeds full `steamrt3c` `x86_64` + `i386` sysroots and `pressure-vessel` tools (`srt-bwrap`, `srt-client-container`, `pressure-vessel-wrap`, `pv-adverb`, `x86_64-linux-gnu-capsule-capture-libs`, `i386-linux-gnu-capsule-capture-libs`) |
| `ubuntu12_32/` | 528 | 452 | Default `ubuntu12_32/steam` (`ELF32`), `steamui.so`, `steamclient.so`, `gldriverquery`, `vulkandriverquery`, `gameoverlayui`, plus `steam-runtime/` |
| `ubuntu12_64/` | 0 | 38 | `steamwebhelper` (`ELF64`), `libcef.so` (219 MB), `libEGL.so`, `libGLESv2.so`, `libSDL3.so.0`, `libvk_swiftshader.so`, `vulkandriverquery`, `gldriverquery`, `streaming_client` |

### 3.3 Runtime `execve` Verification (`strace -f`)
- **Bootstrap + Self-Update (`steam_full.strace`):**
  - `ELF32 / EM_386`: `ubuntu12_32/steam` (1x, interpreter `/lib/ld-linux.so.2`, 11x `/lib/ld-linux.so.2` execs).
  - `ELF64 / EM_X86_64`: `bash`, `sh`, `srt-logger`, `steam-runtime-check-requirements`, `zenity`, `tar`, `xz`, coreutils.
- **`steamrt64` Client Launch to Login Screen (`steamrt64_3.strace`):**
  - `ELF64 / EM_X86_64`: `steamrt64/steam` (2x), `srt-client-container`, `pressure-vessel-wrap`, `x86_64-linux-gnu-capsule-capture-libs`, `x86_64-linux-gnu-detect-lib`, `x86_64-linux-gnu-exec`, `steamsysinfo`, `steamrt64/steamwebhelper` (16x across browser/zygote/gpu/network/storage/renderer), `lspci` (2x), coreutils. (Plus `srt-bwrap` and `pv-adverb` via `execve` / `/usr/lib/pressure-vessel/from-host/...`.)
  - `ELF32 / EM_386`: `i386-linux-gnu-capsule-capture-libs` (2x: `--dest /tmp/vdpau-drivers-*` and `--print-ld.so`). Verified empirically via `chmod 000`: when `i386-linux-gnu-capsule-capture-libs` cannot execute, `pressure-vessel-wrap` still enters the container and launches `steamrt64/steam` + `steamwebhelper`.

### 3.4 `GLIBC` Symbol Floor & `DT_NEEDED` of `steamrt64` Core Binaries
- **Max `GLIBC` version across `steamrt64/{steam,steamui.so,steamwebhelper}`:** **`GLIBC_2.29`** (well below Debian 13's `glibc 2.41`).
- **`pressure-vessel-wrap` / `srt-bwrap` max `GLIBC`:** **`GLIBC_2.15`** / **`GLIBC_2.14`**.
- **External `DT_NEEDED` of `steamrt64/steamui.so` & `steamrt64/steamwebhelper`:** `libc.so.6`, `libdl.so.2`, `libm.so.6`, `libpthread.so.0`, `librt.so.1`, `libGL.so.1`, `libX11.so.6`, `libXcomposite.so.1`, `libXdamage.so.1`, `libXext.so.6`, `libXfixes.so.3`, `libXi.so.6`, `libXrandr.so.2`, `libXrender.so.1`, `libXtst.so.6`, `libgio-2.0.so.0`, `libglib-2.0.so.0`, `libgobject-2.0.so.0`, `libibus-1.0.so.5` (plus bundled `libcef.so`, `libSDL3.so.0`, `libtier0_s.so`, `libvstdlib_s.so`, `libav*`).
- **External `DT_NEEDED` of `pressure-vessel-wrap` / `srt-bwrap`:** `libgio-2.0.so.0`, `libgobject-2.0.so.0`, `libglib-2.0.so.0`, `libXau.so.6`, `libjson-glib-1.0.so.0`, `libelf.so.1`, `libcap.so.2`.

---

## 4. Measured Process Tree & Login Screen Verification (`Xvfb` + `icewm`)

Running `STEAM_FORCE_CLIENT=steamrt64` under `Xvfb :99` (`1280x800x24`, `+extension GLX +extension RENDER +extension RANDR +extension MIT-SHM +extension XFIXES +extension DAMAGE +extension Composite`) + `icewm 3.7.4` + `dbus-run-session` mapped `"Sign in to Steam"` (`700x440`) at `t=18s`:

```text
dbus-run-session
 └─ bash .../steam.sh -noreactlogin
     └─ steamrt64/steam -noreactlogin                         [ELF64, outer launcher]
         └─ srt-client-container --pv-option=--terminate-...  [ELF64]
             ├─ x86_64-linux-gnu-srt-launcher-service         [ELF64, D-Bus launcher]
             └─ srt-bwrap                                     [ELF64, CLONE_NEWNS|CLONE_NEWUSER + pivot_root]
                 └─ pv-adverb --prefix=/usr/lib/pressure-vessel/from-host...
                     └─ steamrt64/steam -noreactlogin         [ELF64, inside steamrt3c container]
                         └─ steamrt64/steamwebhelper          [ELF64, CEF 126.0.6478.183]
                             ├─ steamwebhelper --type=zygote --no-zygote-sandbox
                             │   ├─ steamwebhelper --type=gpu-process
                             │   └─ /proc/self/exe --type=utility --utility-sub-type=network.mojom.NetworkService
                             └─ steamwebhelper --type=zygote
                                 └─ steamwebhelper --type=renderer  [renders "Sign in to Steam" (700x440)]
```

**X11 Root Window (`xwininfo -root -tree` at login):**
- `0x1e00015 "Sign in to Steam": ("steamwebhelper" "steam") 700x440+0+0 +290+167`
- `0x1000001 "steam": ("steam" "Steam") 10x10+10+10`
- `0x1600003 "steamwebhelper": ("steamwebhelper" "Steamwebhelper") 200x200+0+0`
- `0x1400001 "Chromium clipboard": () 10x10+-100+-100`

---

## 5. Complete `strace -f -e trace=all` Syscall, Flag & Resource Census

Three full `strace -f -e trace=all` captures were recorded on VM 350:
1. **`steam_full.strace` (`265 MB`):** Bootstrap + 505 MB self-update + `ubuntu12_32/steam` + `zenity` — **145 unique syscalls**, **1,960,131** syscall events.
2. **`steamrt64_3.strace` (`323 MB`):** `steam.sh` + `steamrt64/steam` + `srt-client-container` + `pressure-vessel-wrap` + `srt-bwrap` + `pv-adverb` + `steamwebhelper` + CEF child startup — **171 unique syscalls**, **2,748,760** syscall events.
3. **`steamrt64_login_live.strace` (`8.0 MB`):** `sudo strace -f` attached to live `steamrt64/steam` + `steamwebhelper` processes at `"Sign in to Steam"` — **67 unique syscalls**, **76,201** syscall events.

**Union across all 3 traces:** **178 unique syscall names** (`149` wired in HobbyOS x86_64, `17` IA32-only syscalls absent from x86_64 `unistd_64.h`, and `12` x86_64 syscalls unwired in HobbyOS).

### 5.1 Missing x86_64 Syscalls (`-ENOSYS` in HobbyOS `f8e3c0457`)
| x86_64 NR | Syscall | `boot` | `rt64` | `live` | Blocking? | Notes / Observed Flags |
|---:|---|---:|---:|---:|---|---|
| `155` | `pivot_root` | 4 | 10 | 0 | **YES (`srt-bwrap`)** | `pivot_root("/tmp", "oldroot")` + `pivot_root(".", ".")` |
| `165` | `mount` | 18 | 127 | 0 | **YES (`srt-bwrap`)** | `MS_SLAVE\|MS_REC`, `tmpfs`, `MS_BIND\|MS_REC`, `MS_REMOUNT`, `MS_PRIVATE`, source/target via `/proc/self/fd/N` |
| `166` | `umount2` | 4 | 10 | 0 | **YES (`srt-bwrap`)** | `umount2("oldroot", MNT_DETACH)`, `umount2(".", MNT_DETACH)` |
| `442` | `mount_setattr` | 0 | 100 | 0 | **YES / Verify fallback** | `mount_setattr(fd, "", AT_EMPTY_PATH\|AT_RECURSIVE, MOUNT_ATTR_RDONLY\|NOSUID\|NODEV)` (`bwrap 0.12` / `srt-bwrap`) |
| `205` | `set_thread_area` | 12 | 13 | 0 | **YES if ELF32** | IA-32 `/lib/ld-linux.so.2` GDT TLS setup (`ubuntu12_32/steam` & `i386-capsule`) |
| `219` | `restart_syscall` | 0 | 5 | 43 | Internal | Kernel-synthesized restart after signal (HobbyOS uses `elr -= 2` rewind) |
| `314` | `sched_setattr` | 0 | 4 | 0 | Optional | CEF / SDL thread scheduling probe; verify `-ENOSYS` fallback |
| `315` | `sched_getattr` | 0 | 3 | 0 | Optional | Companion to `sched_setattr` |
| `329` | `pkey_mprotect` | 0 | 68 | 0 | No (safe fallback) | V8 PKU; only called if `pkey_alloc` succeeds |
| `330` | `pkey_alloc` | 0 | 34 | 0 | No (safe fallback) | V8 probes PKU; `-ENOSYS` cleanly disables |
| `444` | `landlock_create_ruleset` | 12 | 17 | 0 | No (safe fallback) | Chromium / `bwrap` probe; `-ENOSYS` cleanly skips |
| `446` | `landlock_restrict_self` | 6 | 0 | 0 | No (safe fallback) | Only called if ruleset created |

### 5.2 IA-32 Only Syscalls Observed (From `ubuntu12_32/steam` & `i386-linux-gnu-capsule-capture-libs`)
All 17 are absent from `asm/unistd_64.h` and emitted solely by 32-bit `EM_386` binaries:
`_llseek` (`boot=5`), `clock_getres_time64` (`rt64=1`), `fcntl64` (`boot=13395`, `rt64=153`), `fstat64` (`boot=36`, `rt64=476`), `getegid32` (`boot=3`, `rt64=1`), `geteuid32` (`boot=5`, `rt64=4`), `getgid32` (`boot=1`, `rt64=2`), `getresgid32` (`rt64=1`), `getresuid32` (`rt64=1`), `getuid32` (`boot=1`, `rt64=3`), `lstat64` (`boot=46970`), `mmap2` (`boot=728`, `rt64=855`), `recv` (`boot=8578`, `rt64=15`), `send` (`boot=20`, `rt64=8`), `stat64` (`boot=17737`, `rt64=115`), `statfs64` (`boot=2`), `ugetrlimit` (`boot=10`, `rt64=12`).

### 5.3 Observed `clone` / `clone3` / `unshare` / `prctl` / `seccomp` / `socket` / `ioctl` Census (`steamrt64`)
- **`clone` / `clone3` flags:**
  - `clone3(CLONE_VM|CLONE_FS|CLONE_FILES|CLONE_SIGHAND|CLONE_THREAD|CLONE_SYSVSEM|CLONE_SETTLS|CLONE_PARENT_SETTID|CLONE_CHILD_CLEARTID)` (2,351x) — supported in `linux_compat_thr.c`.
  - `clone3(CLONE_VM|CLONE_VFORK|CLONE_CLEAR_SIGHAND)` (4x) & `clone(CLONE_VM|CLONE_FS|CLONE_VFORK|CLONE_SETTLS|SIGCHLD)` (17x) — supported in `linux_compat_thr.c`.
  - `clone(CLONE_NEWUSER|CLONE_NEWPID|CLONE_NEWNET|SIGCHLD)` (17x), `clone(CLONE_NEWPID|SIGCHLD)` (17x), `clone(CLONE_NEWUSER|SIGCHLD)` (17x), `unshare(CLONE_NEWUSER)` (34x) — supported in `linux_compat_ns.c` + `linux_compat_thr.c`.
  - **`clone(CLONE_NEWNS|CLONE_NEWUSER|SIGCHLD)` (5x in `rt64`, 2x in `boot`)** — **REFUSED (`-EINVAL`)** today in `linux_compat_thr.c:2272-2277`!
- **`seccomp(2)`:** `SECCOMP_SET_MODE_FILTER` with `TSYNC` (`NULL` probe), `SPEC_ALLOW` (`NULL` probe + 607-insn cBPF filter) (68x total) — already supported in `linux_compat_seccomp.c`.
- **`prctl(2)`:** `PR_SET_NAME` (1,714x), `PR_GET_NAME` (847x), `PR_CAPBSET_READ` (450x), `PR_CAPBSET_DROP` (180x), `PR_SET_NO_NEW_PRIVS` (73x), `PR_SET_SECCOMP` (51x), `PR_GET/SET_SPECULATION_CTRL` (34x), `PR_SET_DUMPABLE` (10x), `PR_SET_PDEATHSIG` (7x), **`PR_SET_CHILD_SUBREAPER` (1x, MISSING in `linux_compat_proc.c`!)**.
- **`chroot(2)`:** `chroot("/proc/self/fdinfo/")` (17x) — already supported in `linux_compat_ns.c`.
- **`socket` & `setsockopt`/`getsockopt`:**
  - Domains: `AF_UNIX`, `AF_INET`, `AF_INET6`, `AF_NETLINK` — all supported in `linux_compat_fd.c`.
  - Sockopts: `SO_PASSCRED` (88x, supported), `SO_RCVBUF`/`SO_SNDBUF` (supported), `TCP_NODELAY`/`TCP_USER_TIMEOUT`/`SO_KEEPALIVE`/`SO_REUSEADDR`/`SO_ERROR`/`IPV6_V6ONLY` (supported). **Missing/verify:** `SO_RCVBUFFORCE` (20x), `SO_ATTACH_FILTER` (20x, netlink/udev), `SO_PRIORITY` (6x), `IP_RECVERR` (7x).
- **`ioctl(2)`:** `F2FS_IOC_GET_FEATURES` (102x, `-ENOTTY` ok), `SIOCETHTOOL`/`SIOCGIFNAME`/`SIOCGIWNAME` (154x, net dev query), `FIONBIO`/`FIONREAD` (supported), `TCGETS`/`TIOCGPGRP`/`TIOCGWINSZ` (`-ENOTTY` ok), `UDMABUF_CREATE`/`DMA_BUF_IOCTL_EXPORT_SYNC_FILE` (42x, CEF software/GPU probe).

### 5.4 `/proc`, `/sys`, `/dev`, X11, D-Bus, Audio, and TLS Paths Observed
- **`/proc` paths:**
  - **Already present in HobbyOS (`linux_compat_procfs.c`, `linux_compat_ns.c`, `fs.c`):** `/proc/self/{exe,fd,fd/<n>,fdinfo/,maps,status,stat,statm,cmdline,uid_map,gid_map,setgroups,ns/user,ns/pid,ns/net,auxv}`, `/proc/<pid>/{status,stat,statm,fd,oom_score_adj}`, `/proc/{stat,meminfo,cpuinfo,filesystems}`, `/proc/sys/fs/inotify/max_user_watches`, `/proc/sys/kernel/yama/ptrace_scope`.
  - **Missing in HobbyOS:**
    1. **`/proc/self/fd/<n>/<subpath>` traversal** (e.g. `/proc/self/fd/17/lib/x86_64-linux-gnu`, `/proc/self/fd/17/etc/ld.so.cache` — **205+ calls** by `pressure-vessel` / `capsule-capture-libs`!). `linux_compat_fd.c:1479` only matches exact `/proc/self/fd/<N>` without trailing subpath components.
    2. **`/proc/sys/kernel/overflowuid` & `/proc/sys/kernel/overflowgid`** (read by `srt-bwrap` during userns setup).
    3. **`/proc/<pid>/clear_refs`** (17x), **`/proc/<pid>/cgroup`**, **`/proc/version`**.
- **`/sys` paths:**
  - **Present in HobbyOS (`linux_compat_sysfs_drm.c`, `fs.c`):** `/sys/class/drm/card0/device/boot_vga` (38x), `/sys/dev/char/226:*`, `/sys/devices/pci0000:00/...`, `/sys/devices/system/cpu/{online,possible,present}` (319x).
  - **Missing (probe-only / verify):** `/sys/bus/pci/devices/<bdf>/{vendor,device,class,config}` (for non-GPU PCI devices enumerated by `lspci`/CEF), `/sys/class/power_supply` (90x), `/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq` (71x), `/sys/devices/system/cpu/cpu0/cpu_capacity` (40x), `/sys/fs/cgroup/...` (524x CEF probe).
- **`/dev` paths:** `/dev/null`, `/dev/urandom`, `/dev/tty`, `/dev/shm` (`u1000-ValveIPCSharedObj-Steam`, `u1000-Shm_*` — 200+ accesses!), `/dev/dri` + `/dev/dri/renderD128` (17x), `/dev/input`, `/dev/udmabuf` (42x).
- **X11 Extensions queried (`steamrt64_3.strace`):** `BIG-REQUESTS`, `Composite`, `DAMAGE`, `DRI3`, `GLX`, `Generic Event Extension`, `MIT-SHM`, `Present`, `RANDR`, `RENDER`, `SHAPE`, `SYNC`, `XFIXES`, `XINERAMA`, `XInputExtension`, `XKEYBOARD` (all supported in `third_party/x11/ddx/hobbyos/{hbscreen.c,hbdri3.c,hbglx.c}` and `build-server.sh`!), plus optional `XWAYLAND` probe. Also uses **abstract AF_UNIX X11 socket** `@/tmp/.X11-unix/X99` (check `XHOBBY.BIN` abstract vs filesystem `/tmp/.X11-unix/X0` listener).
- **D-Bus / Audio / TLS:**
  - Connects to `$DBUS_SESSION_BUS_ADDRESS` (`/tmp/dbus-*`) and `/run/dbus/system_bus_socket`; invokes `xdg-desktop-portal` (falls back gracefully when FUSE/PipeWire/RealtimeKit absent).
  - Opens `/etc/ssl/certs/ca-certificates.crt` (critical for Steam CDN & login HTTPS!) and `/etc/nsswitch.conf` (`libnss_myhostname.so.2`, `libnss_resolve.so.2`, `/etc/resolv.conf`).
  - PulseAudio failure is non-fatal (`PulseAudio connect failed ...` logged in `console_log.txt`, Steam continues to login UI).

---

## 6. Exact Gap Matrix: Linux (`steamrt64` & `ubuntu12_32`) vs HobbyOS `steam-x64` (`f8e3c0457`)

| Subsystem | Linux Steam Requirement (Measured) | HobbyOS `steam-x64` (`f8e3c0457`) Status | Gap / Action Required |
|---|---|---|---|
| **ELF64 / PT_INTERP / x86_64 Syscall ABI** | `steamrt64/steam`, `steamwebhelper`, `srt-bwrap`, `pressure-vessel-wrap` (`ELF64`, `GLIBC_2.29`) | `elf_image.c` + `linux_exec.c` + `trap.c` (`LSTAR`/`syscall_entry`) | **Ready** (verify `libcef.so` 219 MiB demand-paged ELF/DT_NEEDED + `vDSO`). |
| **ELF32 / IA-32e Compat Mode** | `bootstraplinux_ubuntu12_32` (`ubuntu12_32/steam`), default client, `i386-capsule`, `steamrt64/reaper` | **MISSING** (`ELFCLASS64` only, no 32-bit GDT CS, no `CSTAR`/`int 0x80`/`set_thread_area`, no 17 IA32 syscalls) | **CRITICAL DECISION:** Either implement IA-32e 32-bit compat in x86_64 kernel **OR** seed/bootstrap `steamrt64` cleanly (still need decision on `ubuntu12_32` installer authenticity). |
| **User / PID / Net Namespaces + `chroot` + `seccomp`** | `CLONE_NEWUSER`, `CLONE_NEWPID`, `CLONE_NEWNET`, `chroot("/proc/self/fdinfo/")`, `seccomp(TSYNC\|SPEC_ALLOW)` | **Ready** (`linux_compat_ns.c`, `linux_compat_seccomp.c`, `linux_compat_cred.c`) | Verify `RLIMIT` / `MAX_PROCESSES` / `g_user_ns` slot limits under CEF multi-process load. |
| **Mount Namespace & Container Rootfs Ops (`srt-bwrap`)** | `CLONE_NEWNS`, `mount(165)` (bind, rec, remount, slave, private, tmpfs), `umount2(166)` (`MNT_DETACH`), `pivot_root(155)`, `mount_setattr(442)` | **MISSING** (`CLONE_NEWNS` refused `-EINVAL`; `mount`/`umount2`/`pivot_root`/`mount_setattr` all `-ENOSYS`; `vfs.c` + `vfs_bind.c` are global, not per-mnt_ns) | **CRITICAL BLOCKER (Wave 2):** Per-mount-namespace VFS mount/bind table + `CLONE_NEWNS` + `mount`/`umount2`/`pivot_root`/`mount_setattr` (or `-ENOSYS` fallback verify for `mount_setattr`). |
| **`/proc` & `/sys` Paths** | `/proc/self/fd/<n>/<subpath>` (205x!), `/proc/sys/kernel/overflow{uid,gid}`, `/proc/<pid>/clear_refs`, `/sys/bus/pci/devices/*` | Partial (`linux_compat_procfs.c`, `linux_compat_sysfs_drm.c`, `fs.c`) | Add dirfd subpath traversal `/proc/self/fd/<n>/...`, `overflowuid`/`overflowgid` (`65534`), `clear_refs`, `version`, and general PCI bus enumeration in sysfs. |
| **Process / `prctl` / IPC / Mem / Timers** | `clone3`, `waitid`, `pidfd_open`, `epoll` (`ET/ONESHOT/RDHUP`), `inotify`, `semget/semop/semtimedop/semctl`, `shm*`, `mknodat(S_IFIFO)`, `PR_SET_CHILD_SUBREAPER` | Almost complete (`245` syscalls wired!) | Add `prctl(PR_SET_CHILD_SUBREAPER)` (`36`) & `PR_GET_CHILD_SUBREAPER` (`37`); verify `sched_setattr`/`sched_getattr` fallback and `RLIMIT_NOFILE`/slot exhaustion. |
| **Networking & Sockets** | `AF_UNIX` (`@/tmp/.X11-unix/*`, `SO_PASSCRED`, `SCM_RIGHTS`), `AF_INET`/`AF_INET6`, `AF_NETLINK`, `SO_RCVBUFFORCE`, `SO_ATTACH_FILTER`, `IP_RECVERR` | `AF_UNIX`/`AF_INET`/`AF_INET6`/`AF_NETLINK` wired | Add `SO_RCVBUFFORCE`/`SO_PRIORITY`/`IP_RECVERR` (or verify non-fatal `-ENOPROTOOPT`), verify `XHOBBY.BIN` abstract vs Unix `/tmp/.X11-unix/X0` socket with `srt-bwrap` bind-mount. |
| **X11 / GLX / DRI3 / Present** | `Composite`, `DAMAGE`, `DRI3`, `GLX`, `MIT-SHM`, `Present`, `RANDR`, `RENDER`, `XFIXES`, `XINERAMA`, `XKEYBOARD` | **Ready** in `XHOBBY.BIN` (`hbscreen.c`, `hbdri3.c`, `hbglx.c`, `-Ddri3=true`, `-Dxinerama=true`) | Verify `libGL.so.1` + Mesa software/NVK inside `steamrt64` container against `hbglx.c` + `hbdri3.c`. |
| **Rootfs & System Services** | Debian 13 `amd64`, `ca-certificates`, `dbus-daemon`, `zenity`, `tar`/`xz`/`bash`/`python3-apt` | Baseline Debian 13 `amd64` ext2 rootfs built (`/var/tmp/steam-x64-rootfs`, 8192 MiB) | Add `ca-certificates`, `dbus-x11`, `curl`, `xz-utils`, `python3-apt`, `zenity`, `steam-libs`, `mesa-libgallium`/`libgl1`, and (if Option A) `libc6-i386` + `steam-libs-i386`. |

---

## 7. Reference Artifacts & Screenshots

- **Screenshots (copied to conversation artifact dir):**
  - `01_updater.png` — Steam initial setup / runtime reconfiguration dialog on Debian 13 under `Xvfb` + `icewm`
  - `99_timeout.png` — Default `ubuntu12_32` client missing 32-bit `libGL.so.1` / `libdrm.so.2` error dialog without `steam-libs-i386`
  - `steamrt64_fast_login.png` — Authentic `"Sign in to Steam"` login window (`700x440`) rendered by `steamrt64/steam` + `pressure-vessel`/`srt-bwrap` + `steamrt64/steamwebhelper` (CEF 126) under `Xvfb` + `icewm`
- **VM 350 Raw Evidence (`/var/tmp/steam-x64-s0/` on `192.168.0.23`):**
  - `steam_latest.deb`, `deb_info.txt`, `deb_contents.txt`, `ctrl/*`, `bootstrap_unpack/*`
  - `traces/amd64_only.strace` (`11 MB`), `traces/steam_full.strace` (`265 MB`), `traces/steamrt64_3.strace` (`323 MB`), `traces/steamrt64_login_live.strace` (`8.0 MB`)
  - `ps_fast64.txt`, `pstree_fast64.txt`, `xwininfo_fast64.txt`, `shots/*`

---

## 8. Recommended Wave 2 Worker Split

Before spawning Wave 2 coding workers, `@coordinator` should confirm the architectural choice between **Option A** (full IA-32e 32-bit compatibility in HobbyOS x86_64 so unmodified `bootstraplinux_ubuntu12_32` runs out-of-the-box) vs **Option B** (64-bit `steamrt64` path with `STEAM_FORCE_CLIENT=steamrt64` + 64-bit bootstrap seeding or minimal `ELF32` `set_thread_area` shim for the `.deb` bootstrapper):

1. **`@kernel-mnt-ns` (Mount Namespaces, `mount`/`umount2`/`pivot_root`, `/proc/self/fd/<n>/...`):**
   - Implement `CLONE_NEWNS` per-namespace mount/bind table in `linux_compat_ns.c` / `vfs.c` / `vfs_bind.c` (preserving global mounts for root namespace), `mount(165)` (`MS_BIND`, `MS_REC`, `MS_SLAVE`, `MS_PRIVATE`, `MS_REMOUNT`, `tmpfs`), `umount2(166)` (`MNT_DETACH`), `pivot_root(155)`, `mount_setattr(442)` (or verify `srt-bwrap` fallback), `/proc/sys/kernel/overflow{uid,gid}`, and `/proc/self/fd/<n>/<subpath>` resolution in `linux_compat_fd.c`/`fs.c`.
2. **`@kernel-proc-net` (Remaining x86_64 Syscalls, `prctl`, `/proc` & `/sys`):**
   - Implement `prctl(PR_SET_CHILD_SUBREAPER)` / `PR_GET_CHILD_SUBREAPER` in `linux_compat_proc.c`, `/proc/<pid>/clear_refs`, `/proc/<pid>/cgroup`, `/proc/version`, general `/sys/bus/pci/devices/*` + `/sys/devices/system/cpu/cpu0/cpufreq/*` probes, and `SO_RCVBUFFORCE` / `SO_PRIORITY` / `IP_RECVERR` in `fs.c` / `net.c`.
3. **`@kernel-ia32` *(if Option A or authentic `bootstraplinux_ubuntu12_32` chosen)*:**
   - Add 32-bit user `CS` descriptor in `boot.s`, `CSTAR`/`int 0x80` trap entry in `arch/x64/trap.c`, `ELFCLASS32` (`EM_386`) loading in `elf_image.c` + `linux_exec.c`, `set_thread_area(205)` / `GDT` TLS, and the 17 IA-32 syscalls (`mmap2`, `stat64`, `lstat64`, `fstat64`, `fcntl64`, `recv`, `send`, etc.).
4. **`@rootfs-steam` (Rootfs Packaging, D-Bus, Certs, X11/GLX Integration Test):**
   - Extend `tools/chrome/mk_debian13_rootfs.sh` (or add a Steam rootfs layer) with `ca-certificates`, `dbus-x11`, `curl`, `xz-utils`, `zenity`, `steam-libs`, `libgl1`, `mesa`, `steam_latest.deb`, and `libc6-i386` (if Option A); validate `steamrt64` + `pressure-vessel` + `steamwebhelper` against `XHOBBY.BIN` (`GLX` + `DRI3`) inside QEMU x86_64 KVM on VM 350.
