# Google Chrome on HobbyOS — Tractability, Sizing & Execution Plan

Status: **COMPLETE (x86_64 GPU + ARM64 HVF validated — 2026-12-02, baseline `main` `d5c7adf9d`, integration branch `hobbyos-chrome-effort`, code-complete SHA `ebb3ed99976f9f707e1a627865a6b059f6b745ec`).**
Target: Run **unmodified official Linux Google Chrome (`.deb`)** on HobbyOS on **BOTH x86_64 (with hardware GPU acceleration on Proxmox `c2`) and ARM64 (software rendering OK, validated on local macOS QEMU)**, including Google's **official `.deb` installation process**, **full daily-driver feature set + real multi-layer sandbox**, and **automatic updates** (`apt`/`cron` + built-in Omaha Component Updater).

**Explicitly Out of Scope:** Webcam / V4L2, USB / xHCI / FIDO2 / WebUSB / WebHID / WebSerial, Bluetooth / BlueZ, VA-API / hardware video decode, and Windows binaries (`ChromeSetup.exe` / Wine).

Every baseline statement about HobbyOS carries a verified `path:line` citation against `d5c7adf9d`. All Gate C0–C8 + C-ARM verification results, exact commit SHAs, test counts, architecture isolation stats, and live screenshot/artifact paths are recorded in **`docs/chrome-acceptance-report.md`**.

Companion docs: `docs/chrome-acceptance-report.md` (final dual-arch acceptance report, Gates C0–C8), `docs/chrome-evidence-x64.md` (Gate C0 x86_64 measured evidence & `c2` inventory), `docs/chrome-arm64-abi.md` (ARM64 Linux-ABI design & parity spec), `docs/cyberpunk.md` (Wine 11 + Vulkan/NVK/Venus + ext2 + ALSA precedent), `docs/linux-abi.md` (Linux x86_64 compat contract), `docs/gpu-abi.md` (`/dev/gpu` & 3D transport), `docs/java.md` (OpenJDK 27 + TCP wire verification), `browser.md` (native WebKit track).

---

## 0. TL;DR, Confirmed Scope & Executive Verdict

### Is it tractable?

**Yes.** Because HobbyOS already runs **Cyberpunk 2077** (Wine 11 + vkd3d-proton + Mesa NVK/Venus on RTX 4090 / virtio-gpu), **RimWorld** (Unity + Mono + glibc + OpenGL), and **OpenJDK 27** (HotSpot JIT + TCP) on an **x86_64 Linux-ABI compatibility layer**, with a **bootable read-write ext2 root `/`**, **dual-stack IPv4/IPv6 TCP/UDP**, **X.Org 21.1.25 + IceWM**, and **kernel ALSA**, **most of the hard OS plumbing that would make Chrome impossible on a typical hobby OS already exists here.**

What remains is NOT "build an OS from scratch." It is **five concrete systems workstreams** (with Tier-3 hardware peripherals explicitly excluded):

1. **Debian 13 Trixie (`glibc 2.41`) userspace rootfs + `dpkg`/`apt` pipeline (AD-2 LOCKED)** — HobbyOS's compat userland is currently pinned at Ubuntu 20.04 / `glibc 2.31` (`tools/mesa/nvk/build.sh:99`). Moving to a minimal Debian 13 (Trixie, `glibc 2.41`) ext2 rootfs solves glibc (modern Chrome `158.0.8127.107-1` measured at `GLIBC_2.25` max), the 39 external DSO / GTK3 / NSS / D-Bus / Fontconfig closure, modern Mesa / OpenSSL 3.5 / CA certs, AND Google's official `.deb` install + `apt` auto-update pipeline through 2028+.
2. **Kernel scale, eventing, and IPC hardening** — Fixing real edge-triggered `EPOLLET`/`EPOLLONESHOT` (`src/kernel/linux_compat_timers.c:572`), lifting `MAX_PROCESSES = 512` (`src/include/process.h:28`) and `MAX_SOCKETS = 256` (`src/include/net.h:23`), implementing real `inotify` (`src/kernel/linux_compat_fd.c:1900`), real `SO_PEERCRED`/`SCM_CREDENTIALS` for D-Bus (`src/kernel/unix_test.c:739`), `AF_UNIX` `MSG_PEEK`, `MADV_WIPEONFORK`, `/dev/shm`, and the exact C0-measured missing syscalls (`clone3`, `faccessat2`, `recvmmsg`, `sync_file_range`, `copy_file_range`, `sendfile`, `waitid`, `pidfd_open`, etc.).
3. **Real Linux multi-layer sandboxing (THE hardest single kernel workstream)** — Chrome refuses to run sandboxed as root (`src/kernel/linux_compat.c:163` hardcodes `uid=0`), and its real sandbox requires: real per-process `uid`/`gid` credentials + capabilities + setuid `execve`, **User + PID + Network namespaces + `chroot("/proc/self/fdinfo/")`** (`src/kernel/linux_compat_thr.c:2080` currently refuses all `CLONE_NEW*`), and an in-kernel **Seccomp-BPF verifier + interpreter** with `SECCOMP_FILTER_FLAG_SPEC_ALLOW` and `SECCOMP_RET_TRAP` (`SIGSYS` + `si_syscall`) for Chrome's syscall broker.
4. **Windowed GPU presentation (x86_64, AD-3 LOCKED) + Desktop Services (x86_64 & ARM64)** — Adding **X11 DRI3 + Present** to `XHOBBY.BIN` (`third_party/x11/build-server.sh:96-107` disables DRI3 today) wired to **Mesa NVK** on Proxmox `c2`'s RTX 6000 Ada (`10de:26b1`, `0000:21:00`), keeping IceWM + HBRDP intact, plus running **D-Bus**, **Secret Service keyring** (`os_crypt`), **PulseAudio/PipeWire** (multi-tab audio mixing over existing ALSA), notifications, fonts/CJK/emoji, and CUPS on both architectures.
5. **ARM64 Linux-ABI Parity (without GPU — software rendering OK)** — Extending HobbyOS's Linux-ABI compatibility layer, ELF loader, signal frames, sandbox/Seccomp-BPF (`AUDIT_ARCH_AARCH64`), and process/FD ceilings to AArch64 so unmodified official Linux Chrome (`.deb`) runs in daily-driver mode (software/SwiftShader rendering OK) on local macOS QEMU (`GEMINI.md` §9 parity).

### Confirmed Engineering Decisions (v1 Lock)

- **Track:** Official Linux `.deb` track ONLY (no Windows `ChromeSetup.exe` / Wine, no custom Chromium fork).
- **Architectures:** **x86_64 WITH hardware GPU** (validated on Proxmox `c2` GPUs) **AND ARM64 WITHOUT GPU** (software rendering / SwiftShader OK, validated on local macOS QEMU).
- **Excluded Scope:** Tier-3 hardware peripherals (**webcam/V4L2, USB/xHCI/FIDO2, Bluetooth, VA-API**) and **Windows binaries** are explicitly out of scope.
- **Linux-Compat Isolation:** All Linux-specific ABI structures, syscall dispatch/handlers, credential/namespace/seccomp compat logic, and procfs/sysfs/inotify shims MUST live in `src/kernel/linux_compat*.c` files rather than polluting OS-neutral core kernel files.
- **Test-First Expansion:** Every kernel feature MUST ship alongside expanded automated tests (`make host_tests`, kernel unit tests, and/or differential guest probes). Every merge to `hobbyos-chrome-effort` must keep `make host_tests`, `make hobbyos.elf ARCH=intel`, and `make hobbyos.elf ARCH=arm` GREEN.
- **Final Acceptance Bar:** Full official `.deb` install + both auto-update pipelines (`apt`/`cron` + Omaha Component Updater) + daily-driver real-sandbox browsing of **10 well-known real websites** (Google Search, YouTube, Wikipedia, GitHub, Reddit, BBC/CNN, Hacker News, MDN, OpenStreetMap, StackOverflow) verified on **BOTH x86_64 (with GPU on `c2`) and ARM64 (software rendering on local macOS QEMU)**.

### Sizing at a Glance

Calibrated empirically against HobbyOS's own landed benchmarks (`RimWorld`, `OpenJDK 27`, `Cyberpunk 2077` — ~11 parallel-agent waves / 27 integration merges — and the `feat/kernel-core-modernization` wave):

| Tier / Track | What You Get | Kernel LOC (est.) | Traditional Human Effort (1 senior sys-eng) | HobbyOS Parallel-Agent Waves (Cyberpunk-scale swarm) | Risk |
|---|---|---|---|---|---|
| **Tier 1: Bootable Official Chrome (Unsandboxed, SW/SwiftShader)** | Official `google-chrome-stable` `.deb` installed via `dpkg`/`apt`; Chrome launches in IceWM (`--no-sandbox`), browses real web (Gmail, Docs, YouTube 1080p SW, WebGL via SwiftShader), extensions, Google Sync, Widevine L3 CDM + Omaha Component Updater, `apt`/`cron` auto-update | ~3,500–5,500 LOC | **2–4 months** | **4–6 waves** (~0.4–0.6× Cyberpunk) | **Low–Medium** |
| **Tier 2 (x86_64, IN SCOPE): Full Daily-Driver Chrome (Sandboxed + GPU + Desktop Services)** | Everything in Tier 1 **plus**: full Layer-1 (User/PID/Net NS + chroot + multi-user creds) & Layer-2 (Seccomp-BPF + `SIGSYS` broker) sandbox with **zero `--no-sandbox`**, hardware GPU compositing + WebGL 2 + **WebGPU** (X11 DRI3+Present on `XHOBBY.BIN` → Mesa NVK on Proxmox `c2` RTX 6000 Ada `10de:26b1`), D-Bus + Secret Service password/token encryption, PulseAudio/PipeWire multi-tab audio, GTK3 file picker, notifications, CUPS printing, HTTP/3 QUIC, full CJK/Emoji fonts | ~11,000–17,000 LOC (cumulative) | **7–12 months** (cumulative) | **12–18 waves** (~1.2–1.6× Cyberpunk) | **Medium–High** (Sandbox + DRI3/Present) |
| **Tier 2 (ARM64, IN SCOPE): Full Daily-Driver Chrome (Sandboxed + SW Rendering on macOS QEMU)** | Ports HobbyOS Linux-ABI compat (`src/kernel/linux_compat*`), AArch64 `rt_sigframe`, process/FD ceilings, and Layer-1/Layer-2 sandbox (`AUDIT_ARCH_AARCH64`) to ARM64; runs unmodified official Linux ARM64 `.deb` with software/SwiftShader rendering + full Desktop Services on local macOS QEMU (no hardware GPU required) | +8,000–12,000 LOC (shared `linux_compat*` + AArch64 arch hooks) | **+4–7 months** | **+6–10 waves** (executes in parallel with x86_64 GPU/sandbox lanes) | **Medium–High** (AArch64 Linux-ABI bring-up; TCG perf) |
| **Tier 3: Hardware Peripherals (EXCLUDED / OUT OF SCOPE)** | Webcam/V4L2, xHCI USB/FIDO2/WebUSB/WebHID/WebSerial, Bluetooth/BlueZ, VA-API HW video decode | — | — | — | **Out of Scope** |

> **Execution Outcome (2026-12-02):** **COMPLETE on BOTH x86_64 (physical RTX 6000 Ada hardware GPU on Proxmox `c2` VM 221) and ARM64 (software rendering on local Apple Silicon macOS QEMU HVF)** across Gates C0–C8 + C-ARM. All Tier-3 peripherals and Windows binaries remain excluded. See `docs/chrome-acceptance-report.md` for full evidence and verified artifact/screenshot paths.

---

## 1. Architecture Track Selection (Why Unmodified Linux `.deb` Is the Only Viable Track)

| Track | Official Google Installer? | Full Google Chrome Features (Sync, Widevine, H.264/AAC, Safe Browsing)? | Official Auto-Update? | Tractability on HobbyOS | Verdict |
|---|---|---|---|---|---|
| **Track A: Native HobbyOS source port of Chromium** | No | No (Chromium only; no Google API keys, no Widevine CDM, no Google branding) | No | Multi-year permanent maintenance treadmill across 35M+ LOC | **REJECTED (Out of Scope)** — fails all 3 user requirements |
| **Track B: Official Linux `google-chrome-stable` (`.deb`) on HobbyOS Linux-ABI (x86_64 + ARM64)** | **Yes** (`google-chrome-stable` `.deb` via `dpkg`/`apt` + `postinst`) | **Yes** (unmodified official binary: Sync, Widevine L3, H.264/AAC/AV1, WebGPU on x64, Extensions, Safe Browsing, AI/Component Updater) | **Yes** (`apt` repo + GPG + `cron`/`unattended-upgrades` for binary; built-in Omaha Component/Extension Updater for CDM/extensions/lists) | **Tractable** — directly extends HobbyOS's Linux-ABI + Mesa NVK/Venus + X11 + ext2 + ALSA substrate, and cleanly shares arch-neutral `linux_compat*` code with ARM64 | **CONFIRMED & SELECTED** |
| **Track C: Official Windows `ChromeSetup.exe` + Omaha 4 via HobbyOS Wine 11** | Yes (GUI stub installer) | Partial at best | Fragile | **Poor** — Windows Chrome is notoriously broken even on upstream Linux Wine (AppContainer sandbox, Job Objects, DirectComposition/DXGI, DPAPI, BITS, Task Scheduler, Authenticode, COM) | **REJECTED (Out of Scope)** |

### Important Clarification on Official Linux Install & Auto-Update

Unlike Windows and macOS — which use a standalone GUI stub installer (`ChromeSetup.exe`) and standalone background Omaha 4 daemon (`GoogleUpdater`) — **Google's official Linux installation and auto-update pipeline has two halves**:

1. **Chrome Binary Install & Auto-Update (`dpkg` + `apt` + `gpgv` + `cron`/unattended timer):**
   - Official downloads (verified at C0, version `158.0.8127.107-1`): `https://dl.google.com/linux/direct/google-chrome-stable_current_amd64.deb` and `https://dl.google.com/linux/direct/google-chrome-stable_current_arm64.deb` (native official packages exist for BOTH architectures!).
   - `dpkg`/`apt` unpacks `/opt/google/chrome/` (including `chrome-sandbox` mode `4755` and bundled `libwidevinecdm.so`), registers `/usr/bin/google-chrome-stable` and `.desktop` entries, and executes Google's `postinst` maintainer script.
   - `postinst` writes DEB822 `/etc/apt/sources.list.d/google-chrome.sources` (`https://dl.google.com/linux/chrome-stable/deb/`), installs Google's PGP keyring at `/usr/share/keyrings/google-chrome.gpg`, and wires `/etc/cron.daily/google-chrome` → `/opt/google/chrome/cron/google-chrome`.
   - **Auto-update:** Linux Chrome intentionally does *not* self-overwrite `/opt/google/chrome/chrome` from `chrome://settings/help`. Instead, a periodic system updater (`unattended-upgrades` or a lightweight HobbyOS `apt` timer daemon) runs `apt-get update && apt-get install --only-upgrade -y google-chrome-stable` against Google's signed APT repo (`dl.google.com/linux/chrome-stable/deb/`). Chrome's built-in `UpgradeDetectorImpl` watches the binary/version on disk and automatically prompts **"Relaunch to update"** in the toolbar.
2. **In-Browser Component & Extension Auto-Update (True Omaha Protocol inside Chrome):**
   - Chrome's built-in **Component Updater** (`chrome://components`) and **Extension Updater** speak Omaha directly to `update.googleapis.com` / `clients2.google.com` over HTTPS, verify CRX3 signatures, apply binary diffs, and live-update Widevine CDM, Safe Browsing databases, CRLSets, Spellcheck, and Optimization Guide / on-device models without `apt`.

Both halves work unmodified once HobbyOS supports a **Debian 13 (Trixie, `glibc 2.41`)** ext2 userspace with `dpkg`, `apt`, `gpgv`, `cron`/timer daemon, and HTTPS networking.

### Dual-Architecture Strategy: x86_64 (GPU) + ARM64 (Software Rendering)

`GEMINI.md` §9 mandates ARM64 support with SMP ≥ 4, multiprocessing, memory protection, and user mode. At baseline `d5c7adf9d`, HobbyOS's Linux-ABI compatibility layer, DRM/GPU driver, and ALSA driver are `#ifdef __x86_64__`-only:
- Linux syscall tables & exec: `src/kernel/linux_exec.c:60,824`, `src/kernel/linux_compat_thr.c:58,4739`, `src/kernel/linux_compat_fd.c:133`, `src/kernel/linux_compat_misc.c:31`, `src/kernel/elf_loader.c:480`.
- 3D GPU & DRM: `src/kernel/nv/nv_drm.c:7`, `src/kernel/gpu_abi.c:103` (ARM returns `-ENODEV`).
- ALSA sound: `src/kernel/linux_snd.c:148` (ARM has no `virtio-snd`).
- Limits: `src/include/process.h:28-31` (`MAX_PROCESSES` is 192 on ARM due to 8-bit ASIDs; 512 on x64), `src/include/process.h:212-215` (`MAX_OPEN_FDS` is 256 on ARM vs 4096 on x64).

**Confirmed v1 dual-arch plan (AD-1):**
1. **x86_64 (Proxmox `c2` with GPU):** Extends the existing x86_64 Linux-ABI + Mesa NVK/Venus + X11 + ALSA stack to full daily-driver Chrome with **hardware GPU acceleration**, real multi-layer sandbox, and official `.deb` install + auto-update.
2. **ARM64 (local macOS QEMU, NO GPU required):** Ports the Linux-ABI compatibility layer (`src/kernel/linux_compat*`), ELF `PT_INTERP` loader, AArch64 `svc #0` Linux ABI dispatch (generic `asm-generic/unistd.h` syscall table), AArch64 `rt_sigframe` + `TLS` (`TPIDR_EL0`), ASID reuse / dynamic PCB scaling, and Layer-1/Layer-2 sandbox (`AUDIT_ARCH_AARCH64`) to ARM64 so official Linux ARM64 Chrome (`google-chrome-stable_current_arm64.deb`, verified available natively at Gate C0, v`158.0.8127.107-1`) runs with **software/SwiftShader rendering** in IceWM (`XHOBBY.BIN`), validated end-to-end on local macOS QEMU (including official `.deb` install, auto-update, sandbox, and all 10 validation websites).

---

## 2. Verified HobbyOS Baseline (What Already Exists at `d5c7adf9d`)

Everything below is already landed and proven on HobbyOS x86_64 — **do not rebuild these**:

| Subsystem | Current Verified Capability | Evidence / Source |
|---|---|---|
| **ELF & Dynamic Loader** | Linux `PT_INTERP`, `execve`/`execveat`, `#!` shebangs (depth 4), `AT_*` auxv, `dlopen` (`st_dev`/`st_ino` keyed), AVX/XSAVE, user FS/GS base (`swapgs`) | `src/kernel/linux_exec.c:1-60`, `src/kernel/elf_loader.c`, `docs/cyberpunk.md:166-168` |
| **Virtual Memory** | Low VA floor (`0x10000`), direct map, 141+ GiB sparse `PROT_NONE` reservations (essential for V8 4 GiB pointer-compression cage + Wasm 10 GiB guard regions + PartitionAlloc GigaCage), `MAP_FIXED_NOREPLACE`, `mremap`, `mprotect`, real `MADV_DONTNEED`/`MADV_FREE` page zapping, `VM_OBJ_MAX_BYTES = 4 GiB`, unified page cache | `src/kernel/linux_compat_mem.c:680-726`, `src/include/vm.h:225`, `docs/cyberpunk.md:158-160`, commit `b715cdf81` |
| **Shared Memory & IPC** | `memfd_create` with `MFD_CLOEXEC` & `MFD_ALLOW_SEALING` + `fcntl(F_ADD_SEALS/F_GET_SEALS)`, SysV SHM (`shmget`/`shmat`/`shmctl`/`shmdt`), `AF_UNIX` (`SOCK_STREAM`, `SOCK_DGRAM`, `SOCK_SEQPACKET`), `SCM_RIGHTS` fd-passing with `MSG_CMSG_CLOEXEC`, `pipe2`, `eventfd`/`eventfd2`, `signalfd`/`signalfd4`, `timerfd_*`, `close_range` | `src/kernel/fs.c:1790,4071,4452,4788`, `src/kernel/linux_compat_fd.c:1954-2013`, `src/kernel/linux_compat_shm.c:521-524` |
| **Threads, Signals & Sync** | SMP=8 (up to 16 CPUs on x64), per-CPU runqueues, `fork`/`vfork`/`clone` (threads), `wait4`, `futex` (wait/wake/bitset/PI/realtime), `set_robust_list`, `membarrier`, `rseq`, `process_vm_readv`/`writev`, real x86_64 `rt_sigframe` (`ucontext_t` + `siginfo_t` + 512B FXSAVE — critical for V8 Wasm `SIGSEGV` traps & Seccomp `SIGSYS`) | `src/kernel/linux_compat_thr.c:2964-3002,4712-4721`, `src/kernel/linux_compat_misc.c:360`, commit `fd3794448` |
| **Filesystem & Storage** | Primary bootable read-write `ext2` root `/` (+ MBR/GPT + RO ext4 extents), unified kernel VFS + mount table + dcache, `tmpfs`, symlinks, hard links, `chmod`/`utimensat`, `fallocate`, `fcntl` & `flock` record locks (SQLite/LevelDB!), `VFS_PATH_MAX = 1024` | `src/kernel/ext2.c`, `src/kernel/ext2_vfs.c`, `src/kernel/vfs.c`, `src/kernel/vfs_compat.c:458-469`, `src/include/vfs.h:30`, commit `a1f38fd5b` |
| **Networking** | Dual-stack IPv4 + IPv6 TCP (Reno/CUBIC + OOO) + UDP + DHCP + DNS option 6, dynamic socket slabs, `bind`/`listen`, `AF_NETLINK` (`NETLINK_ROUTE` for `getifaddrs`/`if_nameindex`), `sendmmsg`, `TCP_NODELAY` | `src/kernel/net.c` (5,001 LOC), `src/kernel/linux_compat_netlink.c:1-24`, `src/kernel/dhcp.c:161-191`, commit `0f99f49ab` |
| **Display & X11** | X.Org 21.1.25 (`XHOBBY.BIN`) + IceWM 4.1.0: Render, Composite, Damage, XFixes, RandR, XKB, MIT-SHM, Xinerama, DPMS, ScreenSaver, XRes, XACE; HBRDP remote desktop with bidirectional clipboard, RandR resize, audio streaming, RTX capture | `third_party/x11/build-server.sh:87-109`, commits `abb3ee063`, `a9effdaa1` |
| **3D GPU** | Native NVIDIA RTX 4090 (AD102) GSP + Nouveau VM_BIND DRM (`/dev/dri/renderD128` & `/dev/dri/card0`) running **Mesa 26.2.6 NVK (Vulkan) + Zink (GL)**; VirtIO-GPU 3D (`/dev/gpu`) running **Mesa Venus (Vulkan) + virgl (GL)** | `src/kernel/nv/nv_drm.c:1-160`, `src/kernel/gpu_abi.c:1-71`, `tools/mesa/nvk/`, `tools/mesa/venus/` |
| **Audio** | Kernel ALSA playback (`linux_snd.c`) over `virtio-snd` + HBRDP audio tap, proven with unmodified `alsa-lib` | `src/kernel/linux_snd.c:1-34` |

---

## 3. Comprehensive Gap Analysis (HobbyOS Today vs. Full Google Chrome)

### Gap 1 — Userspace Rootfs & Debian 13 Trixie (`glibc 2.41`) Upgrade (Tier 1 Blocker — AD-2 LOCKED)
- **Today:** Compat userspace is Ubuntu 20.04 / `glibc 2.31` (`tools/mesa/nvk/build.sh:99`), hand-staged DSOs.
- **Measured at C0 (`docs/chrome-evidence-x64.md`):** Official `google-chrome-stable` (`158.0.8127.107-1`, both `amd64` and `arm64`) has a max `GLIBC_2.25` symbol floor and statically links `libc++` (`GLIBCXX_3.4` only in optional Qt shims), with **39 external `DT_NEEDED` DSOs** plus full GTK3/NSS/D-Bus/Fontconfig/CA-cert runtime dependencies. Debian 13.8 (Trixie, `glibc 2.41`) is current Stable through 2028+, installed the `.deb` cleanly (`dpkg --verify` = 0), and matches `c2` builder VM 220 (`hobbyos-chrome-x64`) 1:1 for differential testing.
- **Fix (AD-2 LOCKED):** Build a reproducible minimal **`debootstrap` Debian 13 (Trixie, `glibc 2.41`)** `amd64` (and `arm64` for C-ARM) rootfs installed onto HobbyOS's `ext2` root `/` (`/usr`, `/lib64`, `/etc`, `/var/lib/dpkg`, `/var/cache/apt`, `/opt`). Re-link HobbyOS's custom Mesa NVK ICD against the Debian 13 `glibc 2.41` sysroot so Chrome's GPU process loads it cleanly.

### Gap 2 — Kernel Scale, `epoll`, `inotify`, IPC & glibc 2.36+ Syscalls (Tier 1 Blocker)
Concrete defects verified directly in `src/kernel/`:
1. **Thread/Process ceiling (`src/include/process.h:28`):** `MAX_PROCESSES = 512` and every thread consumes a slot (`src/kernel/linux_compat.c:142`). Chrome with 15–30 tabs + Browser/GPU/Network/Storage/Audio/Utility/Extension/Zygote processes + IceWM + D-Bus + PulseAudio reaches **40–70 processes and 350–700+ threads**. Must move PCB/fd/signal tables off static BSS into dynamic frame-backed pools and raise cap to **≥ 4096** slots.
2. **Socket ceiling (`src/include/net.h:23`):** `MAX_SOCKETS = 256` system-wide (Chrome allows 256 sockets per `NetworkContext` alone). Raise to **≥ 2048** (dynamic slabs already landed in `0f99f49ab`; audit all fixed `MAX_SOCKETS` bounds).
3. **Edge-triggered `epoll` broken (`src/kernel/linux_compat_timers.c:572`):** Comment explicitly admits `EPOLLET/EPOLLONESHOT are accepted and ignored`. Chrome's `MessagePumpEpoll` / Mojo IPC / libevent will **busy-spin at 100% CPU** on perpetually-writable sockets (`EPOLLOUT`) and lose one-shot wakeups. Must implement true edge-triggered state transitions, `EPOLLONESHOT` disarming/rearming, `EPOLLRDHUP`, and full `epoll` wait-queue integration across sockets, pipes, `eventfd`, `timerfd`, `signalfd`, and `inotify`.
4. **`inotify` unimplemented (`src/kernel/linux_compat_fd.c:1900`):** `inotify_init`/`init1` return `-ENOSYS`. Chrome uses `inotify` to watch `/etc/resolv.conf`, NSS cert DB, fonts/themes, unpacked extensions, and `FileSystemObserver`. Implement real VFS/ext2/tmpfs watch hooks (~500–800 LOC).
5. **D-Bus & Mojo IPC socket details:**
   - `SO_PEERCRED` currently returns a zeroed `ucred` (`src/kernel/unix_test.c:739`); `SCM_CREDENTIALS` is absent (`src/kernel/ipc_proto.c:64` rejects anything except `K_SCM_RIGHTS`). **D-Bus `EXTERNAL` SASL auth fails without real `SO_PEERCRED` + `SCM_CREDENTIALS`.**
   - `MSG_PEEK` on `AF_UNIX` has a known HobbyOS incompatibility (commit `9bc6ced27`); fix it cleanly because Mojo/libX11/D-Bus clients use it.
   - Mount a real `/dev/shm` `tmpfs` (POSIX `shm_open` fallback + shared memory buffers).
6. **Memory semantics:** `MADV_WIPEONFORK` is accepted as a no-op (`src/kernel/linux_compat_mem.c:703`); implement real page-zap on `fork()` so BoringSSL's CSPRNG never duplicates entropy across Zygote forks. Audit `mprotect` splitting across 10+ GiB sparse regions (V8 Wasm + PartitionAlloc).
7. **Missing Linux syscalls for glibc 2.36+ / `dpkg` / `apt` / Chrome:**
   - `clone3` (435) — glibc 2.34+ `pthread_create` / `posix_spawn` + Chrome launcher
   - `faccessat2` (439), `openat2` (437), `renameat2` (316 — `RENAME_NOREPLACE`/`RENAME_EXCHANGE` for atomic SQLite/LevelDB/dpkg writes)
   - `pidfd_open` (434), `pidfd_send_signal` (424), `waitid` (247)
   - `fstatfs` (138), `ftruncate` (77), `truncate` (76), `symlink` (88), `symlinkat` (266), `linkat` (265), `chown`/`lchown`/`fchownat` (92/94/260), `sync_file_range` (277) — **verify** each against `ext2_compat.c` + `vfs_compat.c`
   - `copy_file_range` (326), `sendfile` (40), `splice` (275), `preadv`/`pwritev` (295/296), `recvmmsg` (299)
   - `getdents64` (217) — verify full support on ext2 + tmpfs + `/proc` + `/sys`
   - `prctl` additions: `PR_SET_TIMERSLACK`/`GET`, `PR_SET_THP_DISABLE`, `PR_SET_PTRACER`, `PR_SET_VMA` (optional), `PR_CAPBSET_READ`
   - Expanded `/proc` & `/sys`: `/proc/meminfo` (Chrome sizes V8 heap & renderer count from this!), `/proc/stat`, `/proc/uptime`, `/proc/self/stat`, `/proc/self/statm`, `/proc/self/status`, `/proc/self/cmdline`, `/proc/self/comm`, `/proc/self/task/`, `/proc/self/limits`, `/proc/self/oom_score_adj`, `/proc/<pid>/*`, `/proc/sys/vm/overcommit_memory`, `/sys/bus/pci/devices/*` (GPU vendor/device ID discovery by Chrome's GPU process!).

### Gap 3 — Multi-Layer Linux Security Sandbox (Tier 2 Blocker — Hardest Kernel Workstream)
Chrome's Linux sandbox is non-negotiable for "full feature set" (and aligns with `GEMINI.md` §9). All Linux-specific credential, namespace, and seccomp ABI logic MUST live in `src/kernel/linux_compat*.c` files (`linux_compat_cred.c`, `linux_compat_ns.c`, `linux_compat_seccomp.c`), keeping core kernel files OS-neutral. Today HobbyOS has **zero** pieces of it:

1. **Multi-user credentials & capabilities:**
   - Currently `getuid`/`geteuid`/`getgid`/`getegid` all return `0` (`src/kernel/linux_compat.c:163`). Chrome explicitly refuses to run sandboxed as uid 0.
   - Add per-process `struct cred` (`uid`, `euid`, `suid`, `fsuid`, `gid`, `egid`, `sgid`, `fsgid`, supplementary `groups[]`, `cap_effective`, `cap_permitted`, `cap_inheritable`, `cap_bounding`, `no_new_privs`).
   - Implement `setuid`/`setgid`/`setresuid`/`setresgid`/`getresuid`/`getresgid`/`setfsuid`/`setfsgid`/`getgroups`/`setgroups`, `capget`/`capset`, `prctl(PR_SET_NO_NEW_PRIVS / PR_GET_NO_NEW_PRIVS)`, VFS permission enforcement (at least mode/owner checks + `S_ISUID` honor in `linux_exec.c`), and a real non-root desktop user (`uid=1000`, e.g., `hobby`) with `/etc/passwd`, `/etc/group`, `sudo`/`su`.
2. **Layer-1 Sandbox (Namespaces + `chroot`):**
   - `src/kernel/linux_compat_thr.c:2080` currently rejects all `CLONE_NEW*` flags.
   - Implement **User namespaces (`CLONE_NEWUSER`)** with `/proc/self/uid_map`, `/proc/self/gid_map`, `/proc/self/setgroups` (and `/proc/sys/kernel/unprivileged_userns_clone = 1`, `/proc/sys/user/max_user_namespaces = 15000`).
   - Implement **PID namespaces (`CLONE_NEWPID`)** — virtual PID translation (init=1 inside namespace, `getpid`/`getppid`/`wait4`/`kill`/`/proc` scoping, tear down namespace when PID 1 exits).
   - Implement **Network namespaces (`CLONE_NEWNET`)** — empty loopback-only `net_ns` for sandboxed renderers (blocks all outbound NIC sockets from compromised renderers).
   - Implement **`unshare(2)`** (272) and **`chroot(2)`** (161) — per-process VFS `root_dentry` / `root_path` so Chrome's Zygote can lock renderers into an empty read-only directory.
   - *(Bonus)*: Supporting real `setuid` `execve` on `/opt/google/chrome/chrome-sandbox` (`04755`) provides fallback compatibility automatically once `CLONE_NEWPID`/`CLONE_NEWNET`/`chroot`/`capset`/`setresuid` exist.
3. **Layer-2 Sandbox (Seccomp-BPF):**
   - Implement `seccomp(2)` (317) + `prctl(PR_SET_SECCOMP / PR_GET_SECCOMP)` (22/21), including `SECCOMP_SET_MODE_STRICT`, `SECCOMP_SET_MODE_FILTER`, `SECCOMP_GET_ACTION_AVAIL`, and **`SECCOMP_FILTER_FLAG_TSYNC`** (sync filter across all threads in a thread group!).
   - Implement an in-kernel **classic BPF (cBPF) verifier + interpreter** in `src/kernel/linux_compat_seccomp.c` (~700–1,000 LOC: validate jumps forward-only, bounds-check `seccomp_data` offsets `0..63`, ALU/JMP/LD/RET opcodes, max 4096 instructions, filter chain stacking across `fork`/`clone`).
   - Run filter chain on every Linux-ABI syscall entry (before dispatch!) returning:
     - `SECCOMP_RET_ALLOW`, `SECCOMP_RET_KILL_THREAD`, `SECCOMP_RET_KILL_PROCESS`, `SECCOMP_RET_ERRNO`, `SECCOMP_RET_LOG`, and critically **`SECCOMP_RET_TRAP`** → delivers **`SIGSYS`** via HobbyOS's Linux `rt_sigframe` (`linux_compat_thr.c:2964` on x86_64; AArch64 `rt_sigframe` on ARM64) with `siginfo_t` populated (`si_signo = SIGSYS`, `si_code = SYS_SECCOMP`, `si_call_addr`, `si_syscall`, `si_arch = AUDIT_ARCH_X86_64` or `AUDIT_ARCH_AARCH64`). Chrome's `SandboxBPF` / `BrokerProcess` relies on `SIGSYS` traps to rewrite intercepted syscalls in-process!

### Gap 4 — Official Google Installer & Auto-Update Infrastructure (Tier 1)
- **What runs during `apt install ./google-chrome-stable_current_<arch>.deb`:**
  - `dpkg` (`ar` + `xz`/`zstd` decompression, atomic unpack + `fsync`, `/var/lib/dpkg/status` updates, `fcntl` locking `/var/lib/dpkg/lock-frontend`).
  - `postinst` maintainer script (`/bin/sh` = `dash`, `sed`, `grep`, `awk`, `gpg`/`gpgv`, `update-alternatives`, `xdg-desktop-menu`, `xdg-icon-resource`).
  - `apt` HTTPS acquire method (`libapt-pkg`, `gnutls`/`openssl`, DNS, HTTP/1.1 keep-alive, `gpgv` signature verification of `dl.google.com/linux/chrome/deb/dists/stable/InRelease`).
  - Auto-update daemon: `cron` (running `/etc/cron.daily/google-chrome`) + `unattended-upgrades` (or a small HobbyOS background updater daemon) periodically running `apt-get update && apt-get install --only-upgrade -y google-chrome-stable` with desktop notification / Chrome's native `UpgradeDetectorImpl` "Relaunch" indicator.
- **In-browser Omaha Component Updater & Chrome Web Store:**
  - Verified live against `update.googleapis.com` and `clients2.google.com`: requires accurate RTC wall clock (`src/kernel/arch/x64/rtc.c:17` and ARM64 PL031 RTC), working CA trust, writable ext2 `~/.config/google-chrome`, and `dlopen` of downloaded CDM binaries (`libwidevinecdm.so`).

### Gap 5 — Windowed GPU Acceleration (x86_64 Required; ARM64 Software Rendering OK)
- **Today:** `XHOBBY.BIN` builds with `-Dglx=false -Ddri1=false -Ddri2=false -Ddri3=false -Ddrm=false -Dglamor=false` (`third_party/x11/build-server.sh:96-107`). HobbyOS's fast present for Cyberpunk (`DRM_IOCTL_HOBBYOS_PRESENT` in `src/kernel/nv/nv_drm.c:4`) is a **fullscreen-only** scanout grant, not windowed X11 compositing.
- **Tier 1 (x86_64) & Daily-Driver ARM64 (Local macOS QEMU):** Chrome runs with software compositing / bundled **`libvk_swiftshader.so`** presenting to `XHOBBY.BIN` over **MIT-SHM** (`XShmPutImage`), which already works. WebGL 1/2 works on CPU via SwiftShader; video decodes in software via bundled FFmpeg/dav1d. **On ARM64, software rendering / SwiftShader is explicitly accepted as the final target** (no hardware GPU required on local macOS QEMU).
- **Tier 2 (x86_64 Hardware GPU Acceleration on Proxmox `c2` — AD-3 LOCKED — 60fps Compositing, WebGL 2, WebGPU):**
  - **Target hardware (`c2`):** NVIDIA AD102GL **RTX 6000 Ada Generation** (`10de:26b1`, PCIe `0000:21:00`, isolated IOMMU group 44, free & healthy on `c2`) running **Mesa NVK (Vulkan) + ANGLE (GL over Vulkan) + Skia + Dawn (WebGPU)** on `/dev/dri/renderD128` (and `/sys/dev/char/226:0` → `drm/card0/device/{vendor,device,subsystem_*,uevent}` for Chrome GPU PCI ID discovery, measured 150× at C0).
  - **Windowed presentation path (AD-3 LOCKED — X11 DRI3 + Present on `XHOBBY.BIN`):** Enable **X11 DRI3 + Present** in `XHOBBY.BIN` (`-Ddri3=true`), keeping IceWM + HBRDP intact, accepting PRIME/DMA-BUF fds over `AF_UNIX` `SCM_RIGHTS` from Mesa WSI (`VK_KHR_xcb_surface` / `EGL_KHR_platform_x11`) and blitting/compositing them in `hw/hobbyos` DDX (reusing `nv_drm.c`'s existing `NV_DRM_PRIME_MAX` GEM/DMA-BUF export + `memfd` backing). C0 socket-proxy audit confirmed `DRI3` + `Present` are the ONLY missing non-optional X11 extensions queried by Chrome!
- **VA-API / Hardware Video Decode:** Explicitly **out of scope** (software video decode via FFmpeg/dav1d is sufficient).

### Gap 6 — Desktop Services & OS Integration (Tier 2 — Both Architectures)
- **D-Bus (`dbus-daemon`):** Start both system bus (`/run/dbus/system_bus_socket`) and session bus (`DBUS_SESSION_BUS_ADDRESS`) in `XSESSION.BIN` after `SO_PEERCRED`/`SCM_CREDENTIALS` land.
- **Secret Service (`os_crypt`):** Run `gnome-keyring-daemon` (or `keepassxc`/minimal `org.freedesktop.secrets` provider) unlocked on session login so Chrome encrypts saved passwords, Google OAuth tokens, and cookies securely instead of falling back to `"peanuts"` (`--password-store=basic`).
- **Audio Mixing:** Run **PulseAudio** (or **PipeWire** + `wireplumber` + `pipewire-pulse`) over HobbyOS's ALSA playback device (`linux_snd.c:4` only supports 1 hardware playback subdevice; null/dummy sink fallback allowed if ARM64 QEMU runs headless/no-virtio-snd). Enables simultaneous multi-tab audio, WebAudio, per-tab mute, and clean audio process sandboxing.
- **GTK3, Clipboard, Drag-and-Drop, IME, Fonts, Notifications, Printing:**
  - `gtk3` + `adwaita-icon-theme` + `shared-mime-info` → native file upload/save dialogs, context menus, cursors.
  - `dunst` (or `xfce4-notifyd`) → `org.freedesktop.Notifications` for Web Notifications API.
  - Full font stack (`fonts-liberation`, `fonts-dejavu`, `fonts-noto-core`, `fonts-noto-cjk`, `fonts-noto-color-emoji`) + `fontconfig` cache.
  - `cupsd` → real network/IPP printing (`Save as PDF` already works in-process via Skia PDF).
  - X11 `CLIPBOARD` / `PRIMARY` selections (already bridged to remote host via HBRDP `a9effdaa1`).

### Gap 7 — Modern Web Networking Polish (Tier 1 → Tier 2)
- Populate `/etc/resolv.conf` dynamically from DHCP DNS option 6 (`src/kernel/dhcp.c:161`) at boot so glibc `getaddrinfo` and Chrome's async DNS resolver work with zero manual config.
- Verify UDP `sendmsg`/`recvmsg` + `recvmmsg` + `IP_PKTINFO`/`IPV6_PKTINFO`/`IP_MTU_DISCOVER`/`SO_RCVBUF`/`SO_SNDBUF` for **HTTP/3 (QUIC)** and **WebRTC ICE/STUN/TURN**; ensure unsupported socket options return clean `-ENOPROTOOPT` so Chrome's fallbacks never crash.
- Complete IPv6 address dumps in `src/kernel/linux_compat_netlink.c:19` (currently empty for `AF_INET6`) so `getifaddrs()` reports IPv6 interfaces accurately.
- Verify non-blocking `connect()` + `EPOLLOUT` + `getsockopt(SO_ERROR)` + TCP half-close (`shutdown(SHUT_WR)`) + high concurrency under multi-tab load.

### Gap 8 — ARM64 Linux-ABI Parity (In-Scope Dual-Arch Blocker, Software Rendering OK)
All ARM64 Linux-ABI compatibility code MUST share the arch-neutral `src/kernel/linux_compat*.c` implementations, adding only minimal AArch64 arch shims (`src/kernel/linux_compat_arm64.c` + `src/kernel/arch/arm/` trap/signal hooks):
1. **AArch64 ELF Loader & Linux `svc #0` Dispatch:** Enable Linux `PT_INTERP` ELF loading (`EM_AARCH64`) in `src/kernel/linux_exec.c` / `src/kernel/elf_loader.c`, route Linux EL0 `svc #0` (`x8` = syscall nr, `x0..x5` = args, `x0` = ret) through `asm-generic/unistd.h` syscall table into the shared `linux_compat*` handlers, and maintain `TPIDR_EL0` per-thread TLS across context switches and `clone`/`clone3`.
2. **AArch64 `rt_sigframe` & NEON/FP Context:** Implement Linux AArch64 `rt_sigframe` (`ucontext_t` + `siginfo_t` + `fpsimd_context`) and `rt_sigreturn` so V8 Wasm `SIGSEGV` bounds traps and Seccomp `SIGSYS` broker traps (`AUDIT_ARCH_AARCH64`) work identically to x86_64.
3. **ARM64 Scale & Limits (`src/include/process.h:30,214`):** Implement ASID generation/rollover (or 16-bit ASID support) to lift ARM64 `MAX_PROCESSES` from `192` → `4096` and `MAX_OPEN_FDS` from `256` → `4096` using the same dynamic PCB/FD pools as x86_64, while keeping SMP ≥ 4 (`GEMINI.md` §9).
4. **ARM64 Debian 13 Rootfs & Software Rendering:** Build a matching `debootstrap` Debian 13 (Trixie, `glibc 2.41`) `arm64` ext2 rootfs validated on local macOS QEMU (`qemu-system-aarch64`, SMP ≥ 4, virtio-net + virtio-blk + `XHOBBY.BIN` + IceWM + SwiftShader/software rendering — no hardware GPU required).

### Explicitly Out of Scope (Excluded from v1 Plan)
The following items are **explicitly excluded** and MUST NOT block or expand scope:
- **Webcam / V4L2** (`/dev/video0`, UVC, virtio-video).
- **USB / xHCI / FIDO2** (`usbfs`, `hidraw`, WebUSB, WebHID, WebSerial, WebAuthn USB security keys).
- **Bluetooth / BlueZ** (`AF_BLUETOOTH`, HCI/L2CAP/RFCOMM, Web Bluetooth).
- **VA-API / Hardware Video Decode** (`libva`, Vulkan Video HW decode).
- **Windows binaries** (`ChromeSetup.exe`, Omaha 4 Windows, Wine Chrome).

---

## 4. Gated Milestone Ladder (C0 → C8 + Dual-Arch Final Validation)

Every gate has a **single runnable acceptance script**, an **artifact log/screenshot**, and a **falsifier** (what fails the gate). Do not skip ahead or tick a gate without running its falsifier.

```mermaid
flowchart LR
    C0["C0: Evidence & Probe [DONE]\n(x64 + ARM64 .deb / strace audit)"]
    C1["C1: Debian 13 Trixie ext2 Root\n& glibc 2.41 Hello [DONE]"]
    C2["C2: Kernel Scale, EPOLLET,\ninotify & IPC Hardening [DONE]"]
    C3["C3: Official .deb Install\n(dpkg/apt/gpgv/postinst) [DONE]"]
    C4["C4: Tier-1 Chrome Boot\n(Web + Sync + Widevine) [DONE]"]
    C5["C5: Auto-Update E2E\n(apt/cron + Omaha) [DONE]"]
    C6["C6: Real Multi-Layer Sandbox\n(Creds + NS + Seccomp-BPF) [DONE]"]
    C7["C7: Windowed GPU Accel (x64)\n(XHOBBY DRI3/GLX -> NVK) [DONE]"]
    CARM["C-ARM: ARM64 Linux-ABI Parity\n(ELF/svc/sigframe/sandbox) [DONE]"]
    C8["C8: Desktop Services & 10-Site\nDual-Arch Acceptance [DONE]"]

    C0 --> C1 --> C2 --> C3 --> C4 --> C5
    C2 --> C6
    C2 --> C7
    C2 --> CARM
    C4 --> C6
    C4 --> C7
    C4 --> C8
    C5 --> C8
    C6 --> C8
    C6 --> CARM
    C7 --> C8
    CARM --> C8
```

*Critical path to Tier 1:* `C0 → C1 → C2 → C3 → C4 → C5`.
*Parallelism for Tier 2:* Once `C2` lands, **C6 (Sandbox)**, **C7 (x86_64 DRI3+Present GPU on `c2`)**, **C-ARM (ARM64 Linux-ABI & SW Chrome on local macOS QEMU)**, and **C8 (Desktop Services)** touch mostly disjoint subsystems and execute in parallel lanes!

### Gate C0 — Measured Evidence Pack (x86_64 COMPLETE)
- **Status:** **COMPLETE for x86_64** (`docs/chrome-evidence-x64.md`, measured 2026-12-02 on Proxmox `c2` VM 220 `hobbyos-chrome-x64`, Debian 13.8 Trixie / `glibc 2.41`).
- **Key Locked Measurements:**
  1. Official `.deb`s exist natively for **BOTH `amd64` and `arm64`** (`google-chrome-stable` v`158.0.8127.107-1`; `amd64` SHA-256 `fad82464...`, `arm64` SHA-256 `5219b93a...`).
  2. Max ELF symbol floor = **`GLIBC_2.25`**, 39 external `DT_NEEDED` DSOs; `postinst` writes DEB822 `/etc/apt/sources.list.d/google-chrome.sources` + `/usr/share/keyrings/google-chrome.gpg` + `/etc/cron.daily/google-chrome`.
  3. 154 unique syscalls observed across `apt install`, `--no-sandbox`, full sandboxed Chrome (`chrome://sandbox` ALL GREEN), and `apt update` → 111 wired & real, 18 partial/stub, **25 unwired** (exact diff in `docs/chrome-evidence-x64.md`).
  4. Critical sandbox findings: Chrome calls `chroot("/proc/self/fdinfo/")`, requires `-EFAULT` on NULL seccomp filter pointers, and requires `SECCOMP_FILTER_FLAG_SPEC_ALLOW` (`0x8`).
  5. X11 socket-proxy audit: only `DRI3` + `Present` are missing in `XHOBBY.BIN`; GPU PCI ID discovery reads `/sys/dev/char/226:0` → `drm/card0/device/*`.
- **Artifact:** `docs/chrome-evidence-x64.md` (with ARM64 ABI design in `docs/chrome-arm64-abi.md`).

### Gate C1 — Debian 13 Trixie (`glibc 2.41`) Rootfs on ext2 & Dynamic Loader Parity (AD-2 LOCKED)
- **Goal:** Boot HobbyOS x86_64 with a reproducible `debootstrap` **Debian 13 (Trixie, `glibc 2.41`)** `amd64` rootfs on ext2 and run glibc 2.41 dynamic binaries (`bash`, `dash`, `coreutils`, `curl`, `gpgv`, `python3`, `gtk3-demo`).
- **Kernel work:** Wire glibc 2.41 startup syscalls identified by C0 in `src/kernel/linux_compat*.c` (`clone3`, `faccessat2`, `recvmmsg`, `sync_file_range`, `copy_file_range`, `sendfile`, `getpgrp`, `waitid`, `pidfd_open`, `fstatfs` fallback); populate `/etc/resolv.conf` from DHCP DNS; mount `/dev/shm` tmpfs + `/dev/fd` → `/proc/self/fd`; expand `/proc/{stat,meminfo,filesystems,<pid>/stat,<pid>/statm,<pid>/task,self/cmdline}`. Expand automated kernel/host tests for every new syscall.
- **Gate / Falsifier:** Unmodified Debian 13 `curl https://example.com` + `gpgv` + multi-threaded glibc 2.41 `pthread` stress test pass in-guest with zero `[LCOMPAT] ENOSYS` crashes; `make host_tests`, `make hobbyos.elf ARCH=intel`, `make hobbyos.elf ARCH=arm`, and existing Cyberpunk/JDK smoke gates stay GREEN.

### Gate C2 — Kernel Scale, True `EPOLLET`, `inotify` & IPC Hardening
- **Goal:** Eliminate the known kernel ceilings and correctness gaps before touching Chrome.
- **Kernel work (Linux-specific logic isolated in `src/kernel/linux_compat*.c`, paired with new unit/differential tests):**
  1. Dynamic PCB / fd / signal-table allocation raising `MAX_PROCESSES` from `512` → `4096` (`src/include/process.h:28`).
  2. Raise `MAX_SOCKETS` from `256` → `2048+` (`src/include/net.h:23`).
  3. Real `EPOLLET`, `EPOLLONESHOT`, `EPOLLRDHUP` in `src/kernel/linux_compat_timers.c:572` across sockets, pipes, `eventfd`, `timerfd`, `signalfd`, `inotify`.
  4. Real `inotify` (`inotify_init1`/`add_watch`/`rm_watch`/read/poll/epoll) on ext2 + tmpfs (`src/kernel/linux_compat_fd.c:1900`).
  5. Real `SO_PEERCRED` + `SCM_CREDENTIALS` (`src/kernel/ipc_proto.c`, `src/kernel/unix.c`) + fix `AF_UNIX` `MSG_PEEK`.
  6. Real `MADV_WIPEONFORK` (`src/kernel/linux_compat_mem.c:703`).
  7. Missing file/IO syscalls from C0 (`copy_file_range`, `sendfile`, `splice`, `preadv`/`pwritev`, `recvmmsg`, `sync_file_range`, `fstatfs`, `truncate`/`ftruncate`, `symlink`/`symlinkat`, `chown` family).
- **Gate / Falsifier:** Dedicated T3 differential probe suite (`tools/chrome/c2_probes.sh`) + expanded `make host_tests` pass 100% identically on host Linux and HobbyOS: 800 concurrent threads, 500 concurrent TCP sockets, `EPOLLET` non-spinning `EPOLLOUT` test (<1% CPU), `inotify` modify/rename/delete test, `SCM_CREDENTIALS` + `SO_PEERCRED` round-trip, `MADV_WIPEONFORK` zeroing after `fork()`.

### Gate C3 — Official Google Chrome `.deb` Installation (`dpkg` + `apt` + `postinst`)
- **Goal:** Run Google's **unmodified** installation workflow inside HobbyOS from a freshly downloaded `.deb`.
- **Tasks:**
  1. Inside HobbyOS, download `https://dl.google.com/linux/direct/google-chrome-stable_current_amd64.deb` (via `curl`/`wget` or HobbyOS WebKit browser).
  2. Run `apt-get install -y ./google-chrome-stable_current_amd64.deb` (resolving Debian deps from mirror or local APT cache + unpacking via `dpkg` + executing Google's `postinst` unmodified).
  3. Verify `postinst` side effects: `/opt/google/chrome/chrome`, `/opt/google/chrome/chrome-sandbox` (`04755`), `/usr/bin/google-chrome-stable`, `/etc/apt/sources.list.d/google-chrome.sources`, `/usr/share/keyrings/google-chrome.gpg`, `/etc/cron.daily/google-chrome`, `/usr/share/applications/google-chrome.desktop`.
- **Gate / Falsifier:** `dpkg --verify google-chrome-stable` exits 0; `apt-cache policy google-chrome-stable` shows Google's official HTTPS repository signed and valid via `gpgv`; rebooting preserves the ext2 filesystem `e2fsck -fn` clean.

### Gate C4 — Tier-1 Milestone: Official Google Chrome Runs & Browses Live Web (`--no-sandbox`)
- **Goal:** Launch the `dpkg`-installed `/usr/bin/google-chrome-stable` inside IceWM (`XHOBBY.BIN`) using software/SwiftShader rendering (`--no-sandbox --disable-gpu-sandbox` initially).
- **Tasks:**
  1. Bring up Browser, Network, Storage, Utility, GPU (SwiftShader), and Renderer processes cleanly (verify Mojo IPC over `AF_UNIX` + `memfd` + `SCM_RIGHTS` + `EPOLLET`).
  2. Verify V8 JIT + Wasm `SIGSEGV` trap handler (`ucontext_t` PC rewrite) + PartitionAlloc + SQLite/LevelDB profile persistence across restarts.
  3. Verify live HTTPS browsing (Google Search, Wikipedia, Gmail/Docs, GitHub, YouTube 1080p playback with ALSA audio, WebGL via SwiftShader), Chrome DevTools, Extensions (CRX3 install from Chrome Web Store), Google Account Sign-In & Sync, and **Widevine L3 CDM** download + EME playback.
- **Gate / Falsifier:** Automated QMP screenshot + CDP (Chrome DevTools Protocol `--remote-debugging-port`) harness proves: 10 concurrent complex tabs stay alive without OOM/deadlock, Speedometer/Wasm test completes, `chrome://components` shows Widevine CDM `Up-to-date`, profile persists cleanly across a full guest reboot, 0 kernel panics.

### Gate C5 — End-to-End Auto-Update Verification (Both Pipelines)
- **Goal:** Prove **both** Chrome update mechanisms work end-to-end without manual intervention.
- **Tasks:**
  1. **Binary auto-update:** Stage an older official `google-chrome-stable` `.deb` (version $N-1$) installed at C3; run HobbyOS's `cron` + `unattended-upgrades` (or scheduled `apt` updater service) against Google's official signed APT repo (or a local signed mirror replicating exact `InRelease`/GPG structure for deterministic CI testing); confirm Chrome automatically upgrades to version $N$ cleanly while Chrome is running AND Chrome's built-in `UpgradeDetectorImpl` displays the **"Relaunch to update"** prompt; relaunch confirms `chrome --version` == $N$ with profile intact.
  2. **In-browser Omaha Component & Extension auto-update:** Trigger component update check (`chrome://components` / Omaha HTTPS to `update.googleapis.com`) and extension update check (`clients2.google.com`); verify CRX3 signature check, unpack, and live component reload.
- **Gate / Falsifier:** Both version $N-1 \to N$ binary upgrade (with GPG verification — tampered `Release.gpg` MUST be rejected!) and Omaha component download succeed inside the guest and persist across reboot.

### Gate C6 — Tier-2 Core: Real Multi-Layer Linux Security Sandbox (No `--no-sandbox`)
- **Goal:** Launch Chrome as a **non-root user (`uid=1000`)** with **all sandboxes GREEN** in `chrome://sandbox` (Layer-1 Namespace Sandbox = Yes, PID/Net Namespace = Yes, Seccomp-BPF Sandbox = Yes, Seccomp-BPF TSYNC = Yes, Yama/Ptrace = Yes).
- **Kernel work (3 sub-phases, all Linux ABI logic in `src/kernel/linux_compat_*.c`, paired with differential unit + host tests):**
  - **C6a — Credentials & Non-Root Session (`linux_compat_cred.c`):** `struct cred` (`uid`/`euid`/`suid`/`gid`/`egid`/`sgid`/groups/capabilities/`no_new_privs`), `setresuid`/`setresgid`/`capget`/`capset`, VFS permission checks, setuid `execve`, desktop session login as `uid=1000`.
  - **C6b — Namespaces & `chroot` (`linux_compat_ns.c`):** `CLONE_NEWUSER` (`/proc/self/{uid_map,gid_map,setgroups}`), `CLONE_NEWPID` (PID translation + init-1 reaping), `CLONE_NEWNET` (isolated empty netns), `unshare(2)`, `chroot(2)` (per-process VFS root).
  - **C6c — Seccomp-BPF Engine (`linux_compat_seccomp.c`):** `seccomp(2)` + `prctl(PR_SET_SECCOMP)`, `TSYNC`, cBPF verifier + interpreter on compat syscall entry, `SECCOMP_RET_TRAP` → `SIGSYS` (`si_syscall`, `si_arch`, `si_call_addr`).
- **Gate / Falsifier:**
  1. Chrome runs **with zero `--no-sandbox` flags** as `uid=1000`; `chrome://sandbox` reports **Adequately Sandboxed = Yes** (every layer green).
  2. Negative security test: a hostile probe inside a renderer's sandbox attempting `open("/etc/shadow")` or `socket(AF_INET, ...)` or a disallowed syscall is **actually blocked/killed by the kernel** (never a fake "stub returning success"!).

### Gate C7 — Tier-2 GPU (x86_64 on Proxmox `c2`, AD-3 LOCKED): Windowed Hardware Acceleration (ANGLE + Skia + WebGL 2 + WebGPU)
- **Goal:** Move x86_64 Chrome from software/SwiftShader to real hardware GPU acceleration on Proxmox `c2`'s physical **NVIDIA RTX 6000 Ada (`10de:26b1`, `0000:21:00`)** via **Mesa NVK**. *(ARM64 is exempt from hardware GPU acceleration and validates with software/SwiftShader rendering under C-ARM and C8.)*
- **Work (AD-3 LOCKED — X11 DRI3 + Present on `XHOBBY.BIN` + Mesa NVK):**
  - Enable `-Ddri3=true` + Present extension in `XHOBBY.BIN` (preserving IceWM + HBRDP), wire PRIME/DMA-BUF fd import over `SCM_RIGHTS` into `hw/hobbyos` DDX, expose `/sys/dev/char/226:0` → `drm/card0/device/{vendor,device,subsystem_*,uevent}` for Chrome GPU PCI ID discovery, verify `10de:26b1` recognition in `src/kernel/nv/nv_pci.c`, and rebuild Mesa NVK against Debian 13 (`glibc 2.41`) with X11 DRI3 WSI enabled.
- **Gate / Falsifier:** On x86_64 (`c2` GPU VM with RTX 6000 Ada `10de:26b1`), `chrome://gpu` reports **Hardware accelerated** for Canvas, Compositing, Rasterization, WebGL, WebGL2, and **WebGPU**; WebGL Aquarium (1,000+ fish) and a WebGPU compute/render sample sustain smooth interactive FPS (measured, not guessed) inside a normal managed window (not fullscreen-only), with zero GPU process crashes over 10 min.

### Gate C-ARM — ARM64 Linux-ABI Parity & Local macOS QEMU Bring-Up (Software Rendering OK)
- **Goal:** Bring HobbyOS AArch64 (`make hobbyos.elf ARCH=arm`, SMP ≥ 4) to full Linux-ABI + real-sandbox + Debian 13 `arm64` rootfs parity on local macOS QEMU, running official Linux ARM64 Chrome (`google-chrome-stable_current_arm64.deb`) with software/SwiftShader rendering.
- **Work (sharing `src/kernel/linux_compat*.c`, adding minimal AArch64 arch glue + expanded unit/host tests):**
  1. **C-ARM1 (ELF + Syscall + TLS + Signals):** Enable `EM_AARCH64` `PT_INTERP` dynamic ELF loading, Linux `svc #0` (`x8`) `asm-generic/unistd.h` dispatch into shared `linux_compat*` handlers, `TPIDR_EL0` TLS, and AArch64 `rt_sigframe` + `rt_sigreturn` (including `fpsimd_context` and `SIGSEGV`/`SIGSYS`).
  2. **C-ARM2 (Scale + IPC + Sandbox):** Lift ARM64 `MAX_PROCESSES` (`192` → `4096` with ASID generation/reuse) and `MAX_OPEN_FDS` (`256` → `4096`), verify `EPOLLET`, `inotify`, `SO_PEERCRED`/`SCM_CREDENTIALS`, namespaces, and Seccomp-BPF (`AUDIT_ARCH_AARCH64`).
  3. **C-ARM3 (Debian 13 `arm64` Rootfs + `.deb` Install + Auto-Update + Sandboxed Launch):** Boot Debian 13 (Trixie, `glibc 2.41`) `arm64` ext2 rootfs on local macOS QEMU (`qemu-system-aarch64`, SMP ≥ 4), install official `google-chrome-stable_current_arm64.deb` via `dpkg`/`apt`, verify auto-update + Omaha Component Updater, and launch sandboxed Chrome with software/SwiftShader rendering in IceWM (`XHOBBY.BIN`).
- **Gate / Falsifier:** On local macOS QEMU (ARM64, SMP ≥ 4): `dpkg --verify` exits 0, auto-update succeeds, `chrome://sandbox` reports **Adequately Sandboxed = Yes** as `uid=1000` (zero `--no-sandbox`), hostile sandbox probe is blocked by kernel, and software/SwiftShader rendering displays cleanly with 0 kernel panics.

### Gate C8 — Tier-2 Desktop Services & Dual-Arch 10-Website Final Acceptance Gate
- **Goal:** Complete the daily-driver desktop ecosystem and pass full end-to-end acceptance validation on **BOTH x86_64 (with GPU on Proxmox `c2`) and ARM64 (software rendering on local macOS QEMU)**.
- **Desktop Services Tasks:**
  1. `dbus-daemon` (system + session) launched by `XSESSION.BIN`; verified via `busctl`/`dbus-send`.
  2. `gnome-keyring-daemon` (`org.freedesktop.secrets`) so Chrome Password Manager, cookies, and Google Sync tokens use encrypted `os_crypt` (no `--password-store=basic`).
  3. **PulseAudio** (or **PipeWire**) daemon over HobbyOS ALSA (null sink allowed on headless ARM64 QEMU): simultaneous audio from 3+ tabs + WebAudio + per-tab mute.
  4. GTK3 native file picker (upload + Save As), clipboard + HBRDP sync, drag-and-drop, desktop notifications (`dunst`), full Noto + CJK + Color Emoji fonts, CUPS printing (`cupsd` + Save-to-PDF), HTTP/3 QUIC verified (`chrome://net-internals` / protocol `h3`), IPv6 Netlink `getifaddrs()`.
- **Mandatory Final Acceptance Matrix (BOTH x86_64 + ARM64):**
  1. **Official Install & Auto-Update:** Clean `.deb` install (`dpkg --verify` = 0, `e2fsck -fn` clean) + binary auto-update ($N-1 \to N$ via `apt`/`cron` with GPG rejection of tampered metadata) + in-browser Omaha Component Updater (`chrome://components`) verified on both architectures.
  2. **Zero-Workaround Daily-Driver Mode:** Non-root user (`uid=1000`), `chrome://sandbox` all green (no `--no-sandbox`, no `--password-store=basic`, no `--disable-dev-shm-usage`, no `--disable-quic`). On x86_64 (`c2`), `chrome://gpu` hardware-accelerated (no `--disable-gpu`); on ARM64 (macOS QEMU), software/SwiftShader rendering OK.
  3. **10 Well-Known Real Websites Validated Live on BOTH x86_64 AND ARM64** (rendered, interactive scroll/click/search verified with captured screenshots + CDP/console health logs, zero renderer crashes / OOM / kernel panics):
     1. **Google Search** (`https://www.google.com`) — query execution + results render
     2. **YouTube** (`https://www.youtube.com`) — page load + video playback
     3. **Wikipedia** (`https://en.wikipedia.org`) — article navigation + media/typography
     4. **GitHub** (`https://github.com`) — repository browse + code/diff view
     5. **Reddit** (`https://www.reddit.com`) — dynamic SPA feed load + post open
     6. **BBC or CNN** (`https://www.bbc.com` / `https://www.cnn.com`) — heavy news layout + media
     7. **Hacker News** (`https://news.ycombinator.com`) — listing + comments thread
     8. **MDN Web Docs** (`https://developer.mozilla.org`) — docs + live search/interactive examples
     9. **OpenStreetMap** (`https://www.openstreetmap.org`) — interactive pan/zoom tile map
     10. **Stack Overflow** (`https://stackoverflow.com`) — Q&A render + code blocks

---

## 5. Parallel Lane Breakdown, Ownership Boundaries & Engineering Rules

Modeled directly on `docs/cyberpunk.md` §7 so multiple engineers or agent lanes can execute without stepping on each other's files:

| Lane | Owns | Depends On | Key Gate |
|---|---|---|---|
| **L0 — Audit & Harness** | `tools/chrome/`, `docs/chrome-evidence-x64.md`, Proxmox `c2` VM provisioning (`220` builder + `221` GPU test VM) | — | C0 [DONE], C4, C5, C8 |
| **L1 — Rootfs & Packaging** | `tools/chrome/rootfs/` (`debootstrap` Debian 13 Trixie amd64 & arm64, Debian mirror/cache, `apt`, `unattended-upgrades`, Mesa NVK glibc-2.41 rebuild) | C0 | C1, C3, C5 |
| **L2 — Kernel Core & IPC** | Core scaling hooks (`src/kernel/process.c` dynamic PCBs, `src/kernel/net.c` `MAX_SOCKETS`/QUIC, `src/kernel/unix.c` `SO_PEERCRED`/`SCM_CREDENTIALS`/`MSG_PEEK`) + Linux compat in `src/kernel/linux_compat_timers.c` (`EPOLLET`), `src/kernel/linux_compat_fd.c` (`inotify`, syscalls), `src/kernel/linux_compat_mem.c` (`MADV_WIPEONFORK`), `src/kernel/linux_compat_proc.c` (`/proc`, `/sys`) | C0 | C1, C2 |
| **L3 — Kernel Sandbox** | New `src/kernel/linux_compat_cred.c`, `src/kernel/linux_compat_ns.c` (`user`/`pid`/`net` ns, `chroot`), `src/kernel/linux_compat_seccomp.c` (cBPF verifier + interpreter + `SIGSYS`), minimal OS-neutral hooks in `process.c`/`vfs.c`/`net.c` + dispatch in `linux_compat*.c` / `linux_exec.c` | C2 | C6 |
| **L4 — Windowed GPU (x86_64)** | `third_party/x11/` (`XHOBBY.BIN` DRI3 + Present) + `src/kernel/nv/nv_drm.c` / `nv_pci.c` (`10de:26b1` RTX 6000 Ada on `c2`) PRIME export + `/sys/dev/char/226:0` + Mesa NVK glibc-2.41 WSI | C1, C2 | C7 |
| **L5 — Desktop Services** | `src/user/x11sess/` (`XSESSION.BIN` launching `dbus-daemon`, `gnome-keyring-daemon`, `pulseaudio`/`pipewire`, `dunst`, `cupsd`, non-root user session) | C2, C6a | C8 |
| **L6 — ARM64 Linux-ABI Parity** | `src/kernel/linux_compat_arm64.c` + `src/kernel/arch/arm/` (`svc #0` Linux dispatch, `TPIDR_EL0`, AArch64 `rt_sigframe`, ASID rollover) + `linux_exec.c`/`elf_loader.c` AArch64 support + local macOS QEMU validation | C0, C2 | C-ARM, C8 |

### Engineering, Isolation & Testing Invariants (Mandatory Across All Lanes)

1. **Linux-Isms Contained in `src/kernel/linux_compat*`:** All Linux ABI constants, structs, syscall dispatchers, `prctl`/`ioctl` translations, credential/namespace/seccomp compat code, and `/proc`/`/sys`/`inotify` semantics MUST live in `src/kernel/linux_compat*.c` (and `src/include/linux_*.h`). Core HobbyOS kernel files (`process.c`, `vfs.c`, `net.c`, `vm.c`, `unix.c`) keep only clean, OS-neutral primitives/hooks.
2. **Tests Expanded Alongside Every Kernel Feature:** Every kernel feature branch MUST add corresponding automated tests (`make host_tests` unit/differential tests, `make unit_tests` kernel unit tests, and/or in-guest differential probes) testing both normal paths and negative/security falsifiers.
3. **Branch & Merge Discipline:** All Chrome effort work integrates exclusively on `hobbyos-chrome-effort` (NEVER commit or push directly to `main`). Every merge into `hobbyos-chrome-effort` MUST pass `make host_tests`, `make hobbyos.elf ARCH=intel`, and `make hobbyos.elf ARCH=arm`, and is pushed to `origin/hobbyos-chrome-effort` at every milestone.

---

## 6. Architectural Decisions (AD-1 .. AD-7)

| ID | Decision | Options | v1.1 Status & Resolution |
|---|---|---|---|
| **AD-1** | **Architecture scope** | (a) x86_64-first only vs. (b) Dual-arch x86_64 (with GPU) + ARM64 (SW rendering) | **LOCKED — (b) Dual-Arch:** x86_64 WITH hardware GPU acceleration (validated on Proxmox `c2` RTX 6000 Ada `10de:26b1`) **AND** ARM64 WITHOUT GPU (software/SwiftShader rendering OK, validated on local macOS QEMU). |
| **AD-2** | **Base Debian release for ext2 rootfs** | (a) Debian 12 Bookworm (`glibc 2.36`) vs. (b) Debian 13 Trixie (`glibc 2.41`) | **LOCKED (Gate C0) — (b) Debian 13 (Trixie, `glibc 2.41`).** Supported through 2028+, exceeds Chrome's measured `GLIBC_2.25` floor cleanly, installs official `.deb` (`dpkg --verify` = 0), matches `c2` VM 220 1:1, and adds zero unexpected 6.x syscall blockers. |
| **AD-3** | **Windowed GPU presentation path (x86_64)** | (a) Add DRI3 + Present to `XHOBBY.BIN` (keeps IceWM + HBRDP intact) vs. (b) Wayland compositor + Chrome `--ozone-platform=wayland` | **LOCKED (Gate C0) — (a) X11 DRI3 + Present on `XHOBBY.BIN` + Mesa NVK (`10de:26b1` RTX 6000 Ada on `c2`).** C0 socket-proxy audit proved only `DRI3` + `Present` are missing in `XHOBBY.BIN`; keeps IceWM + HBRDP fully intact. |
| **AD-4** | **Layer-1 Sandbox strategy** | (a) Full unprivileged User + PID + Net namespaces + `chroot` vs. (b) Setuid `chrome-sandbox` only | **LOCKED — (a) User + PID + Net NS + `chroot("/proc/self/fdinfo/")` (plus setuid `execve` for `sudo`/fallback).** Confirmed live in C0 trace (`CLONE_NEWUSER|NEWPID|NEWNET` + `chroot("/proc/self/fdinfo/")`). |
| **AD-5** | **Audio server** | (a) PulseAudio over HobbyOS ALSA vs. (b) PipeWire + `pipewire-pulse` | **(a) PulseAudio** for Tier 2 (simpler daemon, zero portal/SPA complexity, proven on X11; null sink fallback on headless ARM64 QEMU). |
| **AD-6** | **Installer & Auto-update track** | (a) Official Linux `.deb` + `apt`/`cron` + built-in Omaha Component Updater vs. (b) Windows `ChromeSetup.exe`/Wine | **LOCKED — (a) Official Linux `.deb` track ONLY.** Authentic `dpkg`/`apt` + `unattended-upgrades`/`cron` + Chrome's built-in Omaha Component Updater. Windows binaries explicitly excluded. |
| **AD-7** | **Tier-3 Hardware Peripherals** | Include vs. Exclude (webcam/V4L2, USB/FIDO2, BT, VA-API) | **LOCKED — EXCLUDED (Out of Scope).** Keeps scope focused on daily-driver browsing, real sandbox, GPU on x64, and dual-arch parity. |

---

## 7. Top Risks & Mitigations

1. **Seccomp-BPF `SIGSYS` + `TSYNC` subtlety (High):** Chrome's renderer sandbox installs cBPF filters (measured len 657..661 with `SECCOMP_FILTER_FLAG_SPEC_ALLOW`) that trap `openat`/`stat` via `SECCOMP_RET_TRAP` and expect `ucontext_t` + `siginfo_t.si_syscall` to rewrite the return register in userland (both `AUDIT_ARCH_X86_64` and `AUDIT_ARCH_AARCH64`). A single wrong field offset or missed `TSYNC` race across threads silently crashes every tab.
   - *Mitigation:* Build a standalone host-vs-guest differential Seccomp test (`tools/chrome/seccomp_diff.c`) testing every cBPF opcode, `SPEC_ALLOW`, `NULL` → `-EFAULT` probe sequence, `TSYNC`, and `SIGSYS` register rewrite on both architectures before enabling Chrome's sandbox.
2. **glibc floor creep under auto-update (Medium):** Because Chrome auto-updates continuously, a future Chrome release will eventually bump its minimum `glibc` or `libstdc++` version (currently measured `GLIBC_2.25` at v158).
   - *Mitigation:* Locked to Debian 13 (Trixie, `glibc 2.41`) per AD-2 and keep `apt` pointing at Debian's own security/stable repos alongside Google's Chrome repo.
3. **DMA-BUF / PRIME coherence in windowed DRI3 (High, x86_64):** Fullscreen Cyberpunk scanout bypasses X11 compositing (`DRM_IOCTL_HOBBYOS_PRESENT`), whereas windowed Chrome requires synchronized cross-process GPU/X11 buffer sharing (`explicit sync` or implicit GEM fences) with damage rects.
   - *Mitigation:* Start C7 with explicit-fence sync + CPU-mappable linear staging fallback in DRI3 before optimizing zero-copy tiled VRAM blits; measure FPS at every step like `docs/l88-fps-report.md`.
4. **Memory pressure & OOM under multi-process Chrome (Medium):** Chrome + 10+ tabs + GPU process + Debian services easily consumes 3–6 GiB RSS. HobbyOS's `MADV_DONTNEED` (`src/kernel/linux_compat_mem.c:687`) already zaps pages, but verify physical frame reclamation, ext2 page-cache eviction under pressure, and graceful `ENOMEM` / OOM behavior instead of kernel panics.
5. **User-space lock/scheduling contention under 500+ Chrome threads (Medium):** Chrome spawns dozens of short-lived threads and heavy futex/epoll wakeups across 4–8+ cores.
   - *Mitigation:* Run C2's 800-thread + 500-socket stress gate under SMP=8 (x64) and SMP≥4 (ARM64) — 30-second deadlock law applies strictly — before running Chrome.
6. **ARM64 Linux-ABI bring-up & local macOS QEMU performance (Medium–High):** Porting the full Linux-ABI compat layer to AArch64 (`svc #0`, `TPIDR_EL0`, AArch64 `rt_sigframe`, ASID rollover) is a significant arch effort, and running Chrome software-rendered under QEMU needs HVF (`-accel hvf` on Apple Silicon macOS) or generous timeouts to avoid false-positive hangs. *(Native official `google-chrome-stable_current_arm64.deb` availability has been confirmed at Gate C0.)*
   - *Mitigation:* Share ≥90% of syscall/sandbox logic across architectures in `src/kernel/linux_compat*.c`; validate local macOS QEMU with `-accel hvf` (where supported on Apple Silicon) and progressive milestones (`C-ARM1` → `C-ARM2` → `C-ARM3`).
