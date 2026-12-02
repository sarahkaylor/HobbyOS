# HobbyOS ARM64 (AArch64) Linux-ABI & Official Google Chrome Bring-Up Design

This document captures the Wave 0 measured audit, Apple Silicon HVF bring-up
results, authoritative AArch64 Linux ABI specification, file-by-file codebase gap
inventory, and phased implementation plan for running unmodified official Linux
Google Chrome (`google-chrome-stable_current_arm64.deb`, full install + real
sandbox + auto-update + 10 real websites) on HobbyOS ARM64, validated locally in
QEMU on Apple Silicon.

**Scope:**
- **Target:** Official Linux `google-chrome-stable` (`arm64`) running on HobbyOS
  `ARCH=arm` under local macOS `qemu-system-aarch64` (`-accel hvf` primary,
  `-accel tcg` fallback), with software rendering (MIT-SHM + bundled
  SwiftShader), real Chrome sandbox (`chrome://sandbox` all green, no
  `--no-sandbox`), real `.deb` install & APT/Omaha auto-update, and audio via
  `virtio-sound-device` (VirtIO-MMIO).
- **Out of scope:** GPU hardware acceleration on ARM64, webcam/V4L2, USB/FIDO2,
  Bluetooth, VA-API.
- **Architectural boundary:** Keep Linux ABI logic isolated inside
  `src/kernel/linux_compat*` and `src/include/linux_*.h`, with minimal,
  OS-neutral hooks in `src/kernel/arch/arm/`, `src/kernel/vm.c`,
  `src/kernel/process.c`, `src/kernel/elf_loader.c`, and
  `src/kernel/program_loader.c`.

---

## 1. Local macOS QEMU / Apple Silicon HVF Bring-Up (Measured)

**Host:** Apple M5 Max (`Darwin arm64`, 18 cores, 128 GiB RAM), Homebrew
`qemu-system-aarch64 10.2.2` (`hvf` + `tcg`), Homebrew LLVM/Clang.

Prior to Wave 0, `ARCH=arm` hardcoded `-M virt -cpu cortex-a53 -accel tcg,thread=multi`
and crashed immediately under `-accel hvf` (`Assertion failed: (isv), hvf.c:1883`).
Wave 0 diagnosed and resolved **seven** root causes (five HVF bring-up blockers
and two pre-existing ARM64 SMP/TLB bugs exposed by real Apple Silicon hardware):

| # | Symptom under HVF | Root Cause | Fix |
|---|---|---|---|
| 1 | Immediate QEMU abort `assert(isv)` at `pa=0x3fffffd0` on `-kernel` / hang under Limine | `uart_init()` -> `cons_init()` -> `wire_lock()` ran `ldaxr`/`stlxr` before `mmu_init()` (MMU off = `Device-nGnRnE`, recursive EL1 Data Abort overflowed stack) | Call `mmu_init()` before `uart_init()` on `#ifndef __x86_64__` (`src/kernel/main.c`) |
| 2 | `ldaxr`/`stlxr` exclusives fail / trap on Normal RAM under HVF | `mmu.c` mapped Normal RAM as `MAIR_NORMAL_NC (0x44)` + Non-Shareable (`SH=0b00`), `TCR_EL1.SH0=0b01` (reserved), and left `SCTLR_EL1.C=0, I=0` | Switch Normal RAM to `MAIR_NORMAL_WB (0xFF)` + Inner Shareable (`PT_SH_IS = 0b11 << 8`), `TCR_EL1.SH0 = 0b11`, `SCTLR_EL1 |= M\|C\|I`; update `src/kernel/mmu_test.c:37` |
| 3 | EL1 `EC=0x00` trap in `timer_init` (`msr cntp_tval_el0`) | Apple Silicon Hypervisor.framework exposes only the EL1 Virtual Timer (`CNTV_*`, PPI 27), not the Physical Timer (`CNTP_*`, PPI 30) | Switch `src/kernel/arch/arm/{timer.c,trap.c,gic.c}` and `src/kernel/main.c` to `CNTV_*_EL0` / `CNTVCT_EL0` + PPI 27 (works on HVF, TCG, KVM, and real silicon with zero VM-exit on counter reads) |
| 4 | QEMU HVF `assert(isv)` in `gic_init_distributor` + GICv3 IRQ silence + TCG GICv2 external abort at `0x0800FFE8` | (a) Clang `-O2` unrolled volatile MMIO loops into post-indexed `str ..., [x], #imm` (`ESR_EL2.ISV=0`); (b) GICv3 `RD_base` (+0x00000) and `SGI_base` (+0x10000) were swapped and `GICD_IGROUPR`/`IROUTER`/`ARE_NS`/`ICC_SRE_EL1` were missing; (c) reading `GICD_PIDR2_V3 (+0xFFE8)` faults on 4 KiB GICv2 window | Add non-writeback inline-asm `mmio_{r,w}{32,64}`, full GICv3 distributor + per-PE redistributor init, and check `GICD_PIDR2_V2 (+0xFE8)` before touching `+0xFFE8` (`src/kernel/arch/arm/gic.c`) |
| 5 | `halt` traps under HVF (`hlt #0xF000` semihosting) | HVF does not support AArch64 semihosting `hlt #0xF000` | Invoke `PSCI SYSTEM_OFF` (`0x84000008` via `hvc #0`) ahead of semihosting fallback in `src/kernel/arch/arm/boot.s` |
| 6 | **Pre-existing ARMv8-A ASID/TLBI bug:** `HDYN.BIN` killed after COW (`retry-budget n=4` on writable PTE) under HVF | `mmu.c` shifted ASID by `<< 56` instead of `<< 48`. Per ARMv8-A DDI 0487, ASID occupies `[63:48]` (`[55:48]` for 8-bit ASID, `[63:56]` RES0). On Apple Silicon, `TTBR0` ran as ASID `0x0000` while `TLBI VAE1IS` flushed ASID `asid << 8`, leaving stale RO TLB entries after COW! | Fix all four ASID shifts (`arm_v2_flush_va`, `vm_arch_switch` TTBR0 & `tlbi aside1`, `arm_free_tables` `tlbi aside1is`) to `<< 48` and add Break-Before-Make on output-address replacement (`src/kernel/arch/arm/mmu.c`) |
| 7 | **Pre-existing EL1 `arch_yield()` bug:** concurrent `LSDYN.BIN`/`CATDYN.BIN` faulted at `ELR=0, LR=0, EC=0x21` under 8-core HVF | `page_cache.c` `pc_busy_pause()` invokes `arch_yield()` (`svc #0xFF`) from EL1 inside a user page fault. Unlike `arch/x64/trap.c:5566`, `arch/arm/trap.c:2050` called `schedule()` without guarding `!ycur->is_kernel_process`, overwriting the per-CPU kernel stack and returning to `ELR=0`. Also `process.c:3684` applied x86 RFLAGS `0x200` unconditionally on ARM64 | Mirror x86_64's yield guard in `src/kernel/arch/arm/trap.c:2050` and `#ifdef __x86_64__` guard `process.c:3684` |

### Measured Boot & Test Comparison (8 cores, 16 GiB RAM)

| Workload | HVF direct (`-kernel`) | HVF EDK2+Limine | TCG EDK2+Limine | Notes |
|---|---|---|---|---|
| Kernel `unit_tests` (467 tests) | **7.36 s** (`467/467 PASS`, `irqoff_max_us=504`) | **11.57 s** (`467/467 PASS`, `irqoff_max_us=1757`) | **16.12 s** (`467/467 PASS`, `irqoff_max_us=8772`) | 0 lock errors across all 3 modes; 12–17× lower worst-case IRQ latency on HVF |
| 8-core SMP dynamic ELF (`MODE=so_test`: `HDYN`, `LSDYN`, `CATDYN`) | **0.13 s** (all 3 exit `0`) | **5.25 s** (all 3 exit `0`, ~5 s UEFI/Limine menu) | **5.71 s** (all 3 exit `0`) | All 7 secondary cores booted via PSCI `CPU_ON`; DHCP `10.0.2.15`; clean PSCI poweroff |

`Makefile` now auto-selects `ARM_ACCEL ?= hvf` on `Darwin-arm64` (`-M virt,gic-version=3,highmem=on -cpu host -accel hvf`) and keeps `ARM_ACCEL ?= tcg` (`-M virt -cpu cortex-a53 -accel tcg,thread=multi -semihosting`) on all other hosts (overridable via `ARM_ACCEL=tcg|hvf`).

---

## 2. Official Google Chrome ARM64 `.deb` Audit (Measured)

Measured directly against `https://dl.google.com/linux/direct/google-chrome-stable_current_arm64.deb`
and `https://dl.google.com/linux/chrome/deb/dists/stable/InRelease`:

- **Package:** `google-chrome-stable` **`158.0.8127.107-1`** (`Architecture: arm64`)
- **Direct URL:** `https://dl.google.com/linux/direct/google-chrome-stable_current_arm64.deb` (HTTP 200)
- **APT repository:** `https://dl.google.com/linux/chrome/deb/dists/stable/InRelease` officially lists `Architectures: amd64 arm64`.
- **Size / Installed-Size:** `142,290,768` bytes (`460,516` KiB installed)
- **SHA-256:** `5219b93ae567c8ccc4e80626d1c5f959147222caee961b8efa6bd2f60f1b9fa5`
- **Installer (`postinst` / `cron/google-chrome`):**
  - `Pre-Depends: dpkg (>= 1.14.0)`
  - Writes DEB822 `/etc/apt/sources.list.d/google-chrome.sources` (`URIs: https://dl.google.com/linux/chrome-stable/deb/`, `Architectures: arm64`, `Signed-By: /usr/share/keyrings/google-chrome.gpg`)
  - Decodes signing key with `base64 -d` (no `gpg` invocation required in `postinst`), uses `apt-config shell`
  - Installs `/opt/google/chrome/chrome-sandbox` mode `4755` (setuid root)
  - `/opt/google/chrome/google-chrome` wrapper uses `#!/bin/bash` with `exec > >(exec cat)` process substitution (requires `bash`, `/dev/fd -> /proc/self/fd`, pipes)

### ELF Symbol & Dynamic Link Audit (All 11 ELFs in `/opt/google/chrome/`, via `llvm-readelf`)

| Binary | Size | Type / Interp | Max `GLIBC` | Max `GLIBCXX`/`CXXABI`/`GCC` | Notes |
|---|---|---|---|---|---|
| `chrome` | 299 MB | `ET_DYN`, `/lib/ld-linux-aarch64.so.1` | `GLIBC_2.25` | `GCC_4.5.0` (statically links `libc++`) | 32 `DT_NEEDED`; no mandatory BTI/PAC enforcement |
| `chrome-sandbox` | 16 KB | `ET_DYN`, `/lib/ld-linux-aarch64.so.1` | `GLIBC_2.17` | `GCC_4.5.0` | Setuid helper (`4755`) |
| `chrome_crashpad_handler` | 1.5 MB | `ET_DYN`, `/lib/ld-linux-aarch64.so.1` | `GLIBC_2.17` | `GCC_4.5.0` | Crashpad |
| `chrome-management-service` | 9.5 MB | `ET_DYN`, `/lib/ld-linux-aarch64.so.1` | `GLIBC_2.25` | `GCC_4.5.0` | — |
| `libvk_swiftshader.so` | 17 MB | `ET_DYN` DSO | `GLIBC_2.17` | `GCC_4.5.0` | Bundled CPU Vulkan renderer |
| `libvulkan.so.1` | 702 KB | `ET_DYN` DSO | `GLIBC_2.17` | `GCC_4.5.0` | Bundled Vulkan loader |
| `WidevineCdm/.../libwidevinecdm.so` | bundled | `ET_DYN` DSO | `GLIBC_2.17` | `GCC_4.5.0` | Bundled ARM64 Widevine CDM |
| `libqt5_shim.so`, `libqt6_shim.so` | optional | `ET_DYN` DSO | `GLIBC_2.17` | `GLIBCXX_3.4`, `CXXABI_1.3.9` | Optional Qt theme shims |
| `libLiteRtWebGpuAccelerator.so`, `liboptimization_guide_internal.so` | bundled | `ET_DYN` DSO | `GLIBC_2.25` | `GCC_4.5.0` | — |

**Global floor across all 11 ARM64 ELFs:** `GLIBC_2.25`, `GLIBCXX_3.4`, `CXXABI_1.3.9`, `GCC_4.5.0`.

**Rootfs alignment (AD-2 = Debian 13 Trixie `arm64`):**
- Verified against Debian 13 Trixie `binary-arm64` index:
  - `linux-libc-dev 6.12.107-1`
  - `libc6 2.41-12+deb13u5` (`usr/lib/aarch64-linux-gnu/{ld-linux-aarch64.so.1,libc.so.6}`, usr-merged `/lib -> usr/lib`)
  - `libasound2t64 1.2.14-1+deb13u1` (`Provides: libasound2 (= 1.2.14-1+deb13u1)`)
  - `libgtk-3-0t64 3.24.49-3` (`Provides: libgtk-3-0 (= 3.24.49-3)`)
- Matches x86_64 track 1:1 (`hobbyos-chrome-x64`) and satisfies every `Depends` entry via Debian 13 virtual `Provides:`.

---

## 3. Authoritative ARM64 Linux ABI Specification (Measured)

All numbers, flags, and struct layouts below were measured directly with
`clang --target=aarch64-linux-gnu` against Debian 13 Trixie (`linux-libc-dev 6.12.107-1`,
`libc6-dev 2.41-12+deb13u5`) and verified by disassembling `libc.so.6` (`__clone`).
Never rely on memorized x86_64 numbers; every value is locked in
`tests/fixtures/abi/linux_arm64_*.golden` and verified by `linux_arm64_abi_test`.

### 3.1 Syscall Calling Convention & Trap Routing

| Property | x86_64 Linux | AArch64 Linux | HobbyOS `struct trap_frame` (ARM64) |
|---|---|---|---|
| Trap instruction | `syscall` (`int 0x80` unused) | `svc #0` (`EC=0x15, ISS=0x00`) | `sync_lower_handler_c()` (`ec == 0x15 && iss != 0xFF`) |
| Syscall number | `rax` | **`x8`** | `tf->regs[8]` |
| Arguments 0..5 | `rdi, rsi, rdx, r10, r8, r9` (`regs[5,4,3,9,7,8]`) | **`x0, x1, x2, x3, x4, x5`** | **`tf->regs[0..5]`** (`l_arg(tf, i)`) |
| Return value | `rax` (`-errno` in `[-4095, -1]`) | **`x0`** (`-errno` in `[-4095, -1]`) | `tf->regs[0]` |
| Clobbered / saved | `rcx, r11` clobbered | Only `x0` written; `x1..x30` preserved! | **CRITICAL:** glibc `__clone` holds `fn/flags/arg` in `x10..x12` across `svc #0` |
| Restart rewind | `tf->elr -= 2` (`syscall` is 2 B) | **`tf->elr -= 4`** (`svc #0` is 4 B) | Already present on `#else` in `linux_compat.c` |
| User stack pointer | `tf->lr` (x64 wrapper stores user RSP) | **`sp_el0`** (`arch_get_user_sp()`) | **NOTE:** `tf->lr` is `x30` on ARM64, NOT user SP! |

**Strict ABI isolation rule:** In `src/kernel/arch/arm/trap.c`, when `ec == 0x15 && iss != 0xFF`
and `(cur->flags & PROC_FLAG_LINUX_ABI)` is set, dispatch exclusively to
`linux_compat_dispatch(cur, tf, tf->regs[8])`, returning `-ENOSYS` + logging via
`linux_compat_unhandled()` if unhandled — **never** fall through to native HobbyOS `SYS_*`.

### 3.2 `asm-generic` Syscall Number Differences vs x86_64

AArch64 uses `<asm-generic/unistd.h>` and **omits 26 legacy x86_64 syscalls**:
`open`, `stat`, `lstat`, `access`, `chmod`, `creat`, `dup2`, `epoll_create`,
`epoll_wait`, `eventfd`, `fork`, `link`, `mkdir`, `pause`, `pipe`, `poll`,
`readlink`, `rename`, `rmdir`, `select`, `signalfd`, `time`, `unlink`, `vfork`,
`alarm`, `arch_prctl`, `getpgrp`.

In `src/include/linux_syscall.h`, absent legacy syscalls resolve to `-1` on ARM64
(and `linux_compat.c` skips `nr < 0` entries when constructing its dispatch table).

Selected measured ARM64 numbers (including Gate C0 Chrome-observed syscalls):
- **File / VFS:** `openat=56`, `close=57`, `read=63`, `write=64`, `pread64=67`, `pwrite64=68`, `readv=65`, `writev=66`, `lseek=62`, `newfstatat=79`, `fstat=80`, `statx=291`, `statfs=43`, `fstatfs=44`, `ioctl=29`, `fcntl=25`, `dup=23`, `dup3=24`, `pipe2=59`, `getdents64=61`, `getcwd=17`, `chdir=49`, `fchdir=50`, `chroot=51`, `fchmod=52`, `fchmodat=53`, `fchmodat2=452`, `fchownat=54`, `fchown=55`, `faccessat=48`, `faccessat2=439`, `mkdirat=34`, `unlinkat=35`, `symlinkat=36`, `linkat=37`, `renameat=38`, `renameat2=276`, `readlinkat=78`, `utimensat=88`, `truncate=45`, `ftruncate=46`, `fallocate=47`, `fsync=82`, `fdatasync=83`, `sync_file_range=84`, `sendfile=71`, `copy_file_range=285`, `splice=76`, `flock=32`, `umask=166`.
- **Memory / SHM:** `brk=214`, `munmap=215`, `mremap=216`, `mmap=222`, `mprotect=226`, `msync=227`, `mlock=228`, `munlock=229`, `mincore=232`, `madvise=233`, `memfd_create=279`, `shmget=194`, `shmctl=195`, `shmat=196`, `shmdt=197`.
- **Process / Thread / Sync / Sandbox:** `exit=93`, `exit_group=94`, `waitid=95`, `set_tid_address=96`, `unshare=97`, `futex=98`, `set_robust_list=99`, `get_robust_list=100`, `clone=220`, `execve=221`, `execveat=281`, `wait4=260`, `prlimit64=261`, `setns=268`, `seccomp=277`, `getrandom=278`, `rseq=293`, `pidfd_open=434`, `clone3=435`, `getpid=172`, `getppid=173`, `getuid=174`, `geteuid=175`, `getgid=176`, `getegid=177`, `gettid=178`, `setuid=146`, `setgid=144`, `setreuid=145`, `setregid=143`, `setresuid=147`, `getresuid=148`, `setresgid=149`, `getresgid=150`, `getgroups=158`, `setgroups=159`, `setpgid=154`, `getpgid=155`, `getsid=156`, `setsid=157`, `capget=90`, `capset=91`, `prctl=167`, `uname=160`, `sysinfo=179`, `getrusage=165`, `sched_yield=124`, `sched_getaffinity=123`, `sched_setaffinity=122`.
- **Signals:** `kill=129`, `tkill=130`, `tgkill=131`, `sigaltstack=132`, `rt_sigsuspend=133`, `rt_sigaction=134`, `rt_sigprocmask=135`, `rt_sigpending=136`, `rt_sigtimedwait=137`, `rt_sigqueueinfo=138`, `rt_sigreturn=139`, `rt_tgsigqueueinfo=240`.
- **Timers / Poll / Epoll / Inotify:** `eventfd2=19`, `epoll_create1=20`, `epoll_ctl=21`, `epoll_pwait=22`, `epoll_pwait2=441`, `inotify_init1=26`, `inotify_add_watch=27`, `inotify_rm_watch=28`, `pselect6=72`, `ppoll=73`, `signalfd4=74`, `timerfd_create=85`, `timerfd_settime=86`, `timerfd_gettime=87`, `nanosleep=101`, `getitimer=102`, `setitimer=103`, `clock_gettime=113`, `clock_getres=114`, `clock_nanosleep=115`, `gettimeofday=169`.
- **Sockets:** `socket=198`, `socketpair=199`, `bind=200`, `listen=201`, `accept=202`, `connect=203`, `getsockname=204`, `getpeername=205`, `sendto=206`, `recvfrom=207`, `setsockopt=208`, `getsockopt=209`, `shutdown=210`, `sendmsg=211`, `recvmsg=212`, `accept4=242`, `recvmmsg=243`, `sendmmsg=269`.

### 3.3 Arch-Divergent Constants

- **`errno`:** Zero differences between x86_64 and AArch64.
- **`O_*` open flags (CRITICAL — differ from x86_64!):**
  - `O_DIRECTORY`: **`0x4000`** (`040000`) on ARM64 vs `0x10000` on x86_64
  - `O_NOFOLLOW`: **`0x8000`** (`0100000`) on ARM64 vs `0x20000` on x86_64
  - `O_DIRECT`: **`0x10000`** (`0200000`) on ARM64 vs `0x4000` on x86_64
  - `O_LARGEFILE`: `0x20000` (`0400000`) in kernel `asm/fcntl.h` (`0` in 64-bit glibc)
  - `O_CLOEXEC` (`0x80000`), `O_NONBLOCK` (`0x800`), `O_CREAT` (`0x40`), `O_EXCL` (`0x80`), `O_TRUNC` (`0x200`), `O_APPEND` (`0x400`) match x86_64.
- **Seccomp / ELF / Signal magic:**
  - `AUDIT_ARCH_AARCH64` = `0xc00000b7` (`EM_AARCH64 | __AUDIT_ARCH_64BIT | __AUDIT_ARCH_LE`)
  - `R_AARCH64_RELATIVE` = `1027`
  - `FPSIMD_MAGIC` = `0x46508001`, `ESR_MAGIC` = `0x45535201`, `EXTRA_MAGIC` = `0x45585401`

### 3.4 Arch-Divergent Struct Layouts

1. **`struct stat` — 128 bytes** on AArch64 (`asm-generic/stat.h`) vs 144 bytes on x86_64:
   - `st_dev@0 (u64)`, `st_ino@8 (u64)`, `st_mode@16 (u32)`, `st_nlink@20 (u32)`, `st_uid@24 (u32)`, `st_gid@28 (u32)`, `st_rdev@32 (u64)`, `__pad1@40 (u64)`, `st_size@48 (s64)`, `st_blksize@56 (s32)`, `__pad2@60 (s32)`, `st_blocks@64 (s64)`, `st_atim@72 (timespec 16B)`, `st_mtim@88 (timespec 16B)`, `st_ctim@104 (timespec 16B)`, `__unused[2]@120 (u32[2])`.
2. **`struct epoll_event` — 16 bytes naturally aligned** on AArch64 vs 12 bytes packed on x86_64:
   - `events@0 (u32)`, `[4 bytes pad]`, `data@8 (u64)`.
3. **`ucontext_t` (4560 B), `mcontext_t` (4384 B), `fpsimd_context` (528 B):**
   - `ucontext_t`: `uc_flags@0 (8)`, `uc_link@8 (8)`, `uc_stack@16 (24)`, `uc_sigmask@40 (128)`, `uc_mcontext@176 (4384)`.
   - `mcontext_t`: `fault_address@0 (8)`, `regs[31]@8 (248)`, `sp@256 (8)`, `pc@264 (8)`, `pstate@272 (8)`, `__reserved[4096]@288` (16-byte aligned).
   - Inside `__reserved[0]`: `struct fpsimd_context` (`head.magic = 0x46508001 @ 0`, `head.size = 528 @ 4`, `fpsr@8`, `fpcr@12`, `vregs[32]@16` = 512 B), followed by 8-byte zero terminator `{0, 0}` at offset 528.
   - **Signal return trampoline (no `SA_RESTORER` on AArch64):** Linux AArch64 sets `x30` (LR) to the vDSO `__kernel_rt_sigreturn` stub (`mov x8, #139; svc #0`), mapped in a 1-page read-exec vDSO page advertised via `AT_SYSINFO_EHDR` (or fixed sigreturn trampoline page). `x0 = signum`, `x1 = &siginfo`, `x2 = &ucontext`, `sp = &rt_sigframe` (16-byte aligned).
4. **All other measured structs match x86_64:** `statx` (256), `sigaction` (152), `stack_t` (24), `termios` (60), `pollfd` (8), `iovec` (16), `timespec` (16), `timeval` (16), `dirent64` (280), `rlimit` (16), `rusage` (144), `itimerval` (32), `sysinfo` (112), `utsname` (390), `flock` (32), `timezone` (8).

### 3.5 `clone` Argument Order (`CONFIG_CLONE_BACKWARDS`) & TLS (`TPIDR_EL0`)

- **CRITICAL (`clone` arg swap):** Verified directly by disassembling Debian 13 glibc 2.41 `__clone`:
  - x86_64: `clone(flags, stack, ptid, ctid, tls)` -> `arg3=ctid, arg4=tls`.
  - **AArch64:** `clone(flags, stack, ptid, tls, ctid)` -> **`arg3=tls, arg4=ctid`**!
  - `clone3` uses `struct clone_args` (identical layout on both arches).
- **CRITICAL (`TPIDR_EL0` EL0-writable):**
  - Unlike x86_64 (`IA32_FS_BASE` requires `arch_prctl(ARCH_SET_FS)`), AArch64 EL0 glibc reads AND writes `TPIDR_EL0` directly via `mrs`/`msr tpidr_el0` with no syscall!
  - `save_context()` on AArch64 **MUST** capture live `mrs tpidr_el0` into `p->tls_base` when saving the currently executing EL0 thread (`tf->spsr & 0xF == 0`) so glibc's initial TLS setup (`__libc_setup_tls`) survives context switches and `fork()`!
  - `restore_context()` already restores `msr tpidr_el0, p->tls_base` via `tls_write_live()`.
- **FPU / NEON (`q0..q31`, `FPCR`, `FPSR`):**
  - `src/kernel/arch/arm/fpu.s` already enables `CPACR_EL1.FPEN = 0b11` per core and saves/restores the full 528-byte FPSIMD state per process across every context switch, and already exposes `arch_fpu_save_to` / `arch_fpu_restore_from` for signal frames.

---

## 4. Complete `#ifdef __x86_64__` Gap Inventory

Audit of every arch-guarded file across the Linux-ABI, loader, VM, process, VFS, and audio subsystems:

| File | Current `#ifdef __x86_64__` Guards | Required ARM64 Work |
|---|---|---|
| `src/include/linux_syscall.h` | Unconditional x86_64 numbers + x86 `O_*` flags | Dual-target `#if defined(__aarch64__) \|\| defined(LINUX_ABI_TARGET_ARM64)` `asm-generic` table (`-1` for absent legacy syscalls) + ARM64 `O_DIRECTORY/O_NOFOLLOW/O_DIRECT` |
| `src/include/linux_layout.h` | 1 guard (`__x86_64__` x86 struct layouts only) | Add ARM64 `linux_stat_t` (128 B), `linux_epoll_event_t` (16 B unpacked), `linux_ucontext_t` / `linux_mcontext_t` / `linux_fpsimd_context_t` |
| `src/include/linux_compat.h` | `l_arg()` hardcoded to x86_64 `regs[5,4,3,9,7,8]` | `#ifdef __x86_64__` vs `#else` `tf->regs[i]` (`x0..x5`); add `l_user_sp(tf)` helper (`arch_get_user_sp()` on ARM64 vs `tf->lr` on x86_64) |
| `src/include/linux_sigframe.h` | x86_64 `rt_sigframe` / `fpstate` | Add ARM64 `rt_sigframe` + `fpsimd_context` + vDSO sigreturn stub address |
| `src/kernel/arch/arm/trap.c` | No `PROC_FLAG_LINUX_ABI` routing in `sync_lower_handler_c()` | Route `ec == 0x15 && iss != 0xFF` for `PROC_FLAG_LINUX_ABI` exclusively to `linux_compat_dispatch(cur, tf, tf->regs[8])`; never fall through to native `SYS_*`; restore `sp_el0` on trap return if mutated by signal/exec |
| `src/kernel/linux_compat.c` | 2 guards (dispatch table + `l_skw_check` using `tf->lr` as RSP) | Skip `nr < 0` entries when building `l_dc[]`; use `l_user_sp(tf)` in `l_skw_check`; enable on ARM64 |
| `src/kernel/linux_compat_fd.c` | 1 guard (whole file `#ifdef __x86_64__` + `O_*` translation) | Enable on ARM64; guard absent x86-only legacy syscalls (`open/dup2/pipe/access/mkdir/rmdir/unlink/rename/link/readlink/chmod/creat`) cleanly; use arch-correct `L_O_DIRECTORY/L_O_NOFOLLOW/L_O_DIRECT` |
| `src/kernel/linux_compat_mem.c` | 0 guards! Uses `l_arg()` cleanly | Works immediately once `l_arg()` and `L_SYS_*` support ARM64; verify `mmap` VA layout & `mprotect` |
| `src/kernel/linux_compat_proc.c` | 1 guard + `sizeof(linux_stat_t) == 144` static assert + x86 stat packing | Enable on ARM64; fill 128-byte `asm-generic` `linux_stat_t`; guard x86-only `stat/lstat/fork/vfork` |
| `src/kernel/linux_compat_misc.c` | 2 guards (`arch_prctl` x86-only + aux/sysinfo/getrandom/etc.) | Enable on ARM64; omit `arch_prctl` on ARM64 (glibc uses `TPIDR_EL0` directly) |
| `src/kernel/linux_compat_timers.c` | 2 guards + 12 B packed `epoll_event` + x86 `poll/select/epoll_wait` | Enable on ARM64; use `linux_epoll_event_t` (16 B on ARM64, 12 B on x86_64); wire `ppoll`/`pselect6`/`epoll_pwait`/`epoll_create1`/`eventfd2`/`signalfd4` |
| `src/kernel/linux_compat_thr.c` | 5 guards (x86 `clone` arg order, x86 `rt_sigframe`, x86 `FS_BASE`, `futex`/`exit_group`) | Enable on ARM64; handle `CONFIG_CLONE_BACKWARDS` (`arg3=tls, arg4=ctid`), `TPIDR_EL0`, ARM64 `rt_sigframe` + vDSO `__kernel_rt_sigreturn`, and `rt_sigreturn` |
| `src/kernel/linux_compat_shm.c`, `linux_compat_netlink.c`, `linux_compat_cons.c`, `linux_compat_away.c`, `linux_compat_ntsync.c` | 0–3 guards (mostly `#ifdef __x86_64__` wrapper) | Enable shm, netlink, cons, away on ARM64 (ntsync can stay x86_64-only or compile cleanly) |
| `src/kernel/linux_exec.c` | 2 guards (x86 `CS/SS/RFLAGS`, `"x86_64"`) | Enable on ARM64 (`spsr=0` EL0t, `sp_el0=sp`, `tls_base=0`, `"aarch64"`, `x0..x30=0`) |
| `src/kernel/elf_loader.c` | 1 guard (`EM_X86_64` vs `EM_AARCH64`, compat interp lookup, `R_X86_64_RELATIVE`) | Detect foreign/Linux `EM_AARCH64` ELFs (`PT_INTERP` matching `ld-linux-aarch64.so.1`, or non-HobbyOS static Linux ELF via `EI_OSABI` / `PT_GNU_STACK` / absence of HobbyOS note), resolve `/lib/ld-linux-aarch64.so.1` & `/usr/lib/aarch64-linux-gnu/ld-linux-aarch64.so.1`, support `R_AARCH64_RELATIVE` (1027) |
| `src/kernel/program_loader.c` | 9 guards (compat SysV stack `argc/argv/envp/auxv`, `AT_PLATFORM`, `AT_HWCAP`, vDSO) | Enable Linux SysV stack block on ARM64 with `AT_PLATFORM="aarch64"`, `AT_HWCAP` probed from `ID_AA64ISAR0_EL1`/`ID_AA64PFR0_EL1`, `AT_SYSINFO_EHDR` vDSO page, `sp_el0 = stack_top` (16 B aligned), `x0 = 0` (`rtld_fini=NULL`) |
| `src/kernel/vfs_compat.c`, `ext2_compat.c`, `tmpfs_compat.c` | 2 guards each (wrapped `#ifdef __x86_64__`) | Enable on ARM64 so Linux paths, symlinks, `/proc`, `/dev`, `/tmp`, `/dev/shm` work identically |
| `src/kernel/vm.c`, `src/include/vm.h`, `src/kernel/arch/arm/mmu.c` | `vm_arch_set_compat` returns `-1`; `vm_arch_skip_absent` no-op; 39-bit VA (32 GiB window); 8-bit ASID = `tgid` | **Phase 1:** enable `vm_arch_set_compat` inside existing 39-bit VA (`0x1000000000..0x7FFFFFFFFF`) for immediate static+dynamic ELF bring-up. **Phase 2:** 48-bit VA (`T0SZ=16`, 4-level L0->L1->L2->L3, `0x00007FFFFFFFE000ULL`), real `vm_arch_skip_absent`, and ASID generation allocator (see §5) |
| `src/kernel/process.c`, `src/include/process.h` | `MAX_PROCESSES 192` & `MAX_OPEN_FDS 256` on ARM; `save_context` does not save live `TPIDR_EL0` | Save live `mrs tpidr_el0` in `save_context()` for EL0 threads; in Phase 2 decouple ASID from `tgid` and raise `MAX_PROCESSES` (1024+) + `MAX_OPEN_FDS` (1024+ / dynamic pool) |
| `src/kernel/virtio_snd.c`, `src/kernel/linux_snd.c` | Both `#ifdef __x86_64__` (PCI transport in `virtio_snd.c`) | **Phase 3:** add VirtIO-MMIO transport to `virtio_snd.c` (`DeviceID == 25`, scanning QEMU `virt` MMIO slots `0x0A000000..0x0A003E00`, sharing the VirtIO-SND protocol state machine + `linux_snd.c` ALSA `/dev/snd/*` with x86_64) |

---

## 5. ARM64 VA, ASID Rollover, Process/FD Scale & Audio Architecture

### 5.1 48-Bit User VA + Sparse Scan (Phase 2)

Chrome's V8 pointer-compression cage (4 GiB), PartitionAlloc GigaCage (8+ GiB),
and Blink/Oilpan arenas routinely reserve 12–32 GiB of sparse virtual address
space per renderer process. The current ARM64 `mmu.c` uses `T0SZ=25` (39-bit VA,
3-level L1->L2->L3) with a 32 GiB user window (`L1[64..95]`), which is enough
for Phase 1 glibc PIE bring-up, but too tight for multi-tab Chrome.

**Phase 2 upgrade (`src/kernel/arch/arm/mmu.c`):**
- Switch `TCR_EL1.T0SZ = 16` (48-bit VA, 4-level `L0 -> L1 -> L2 -> L3`, 256 TiB
  `TTBR0` span; `USER_COMPAT_VA_TOP = 0x00007FFFFFFFE000ULL`, matching x86_64
  canonical 48-bit user VA and Chrome/V8's 48-bit VA assumptions).
- Kernel identity map lives in `L0[0]` (covering `0..512 GiB`, referencing the
  existing `l1_table[cpu]` / `l1_kernel` for `0..18 GiB`); user compat mappings
  span `L0[0]` above `0x1000000000` through `L0[255]` (`0x00007FFFFFFFE000ULL`).
- Implement real `vm_arch_skip_absent(as, va)` that advances past empty `L0`
  (512 GiB), `L1` (1 GiB), and `L2` (2 MiB) entries in O(1) — preventing
  multi-second munmap/teardown/fork walks over Chrome's 10+ GiB sparse
  `PROT_NONE` reservations.
- Keep all new per-AS page-table frames dynamically allocated from `frame_alloc_zeroed()`
  (respecting `linker.ld`'s `__bss_end <= 0x45600000` assertion).

### 5.2 ASID Generation Allocator + 16-Bit ASID Detection (Phase 2)

`src/include/process.h:28` currently caps ARM64 at `MAX_PROCESSES 192` solely
because `as->asid = tgid` assumed 8-bit ASIDs (`1..255`). Chrome with 5+ tabs
spawns ~40–80 processes and 400–800+ threads/tasks with hundreds of FDs per
process (`MAX_OPEN_FDS 256` is also too small).

**Design (Linux `arch/arm64/mm/context.c` algorithm, simplified):**
- At boot (`mmu_init_tables`), read `ID_AA64MMFR0_EL1.ASIDBits` (bits `[7:4]`):
  - `0b0010` (16-bit ASID — Apple Silicon HVF, Neoverse, Cortex-A72+): set
    `TCR_EL1.AS = 1`, `asid_bits = 16` (`65,535` hardware ASIDs — rollover
    virtually never occurs!).
  - `0b0000` (8-bit ASID — Cortex-A53 TCG): keep `TCR_EL1.AS = 0`,
    `asid_bits = 8` (`255` hardware ASIDs).
- Maintain a monotonic 64-bit `(generation << asid_bits) | hw_asid` allocator
  (`as->asid_gen`, `as->hw_asid`). When `hw_asid` wraps:
  - Increment `global_generation`, preserve the `<= MAX_CPUS` (8) currently
    active ASIDs on running CPUs, and set a per-CPU `asid_flush_pending[cpu]`
    bit so each CPU executes a single local `tlbi vmalle1` on its next context
    switch.
- Because `TTBR0_EL1` and `TLBI` already use `<< 48` (fixed in Wave 0), both
  8-bit and 16-bit ASIDs share the exact same instruction encoding.
- Decoupling `hw_asid` from `tgid` removes the 192-process ceiling on ARM64,
  allowing ARM64 to adopt `@kernel-ipc`'s raised `MAX_PROCESSES` (1024+) and
  raised/dynamic `MAX_OPEN_FDS` (1024+) with zero `.bss` blowup (frame-backed
  tables or slab pools).

### 5.3 ARM64 Audio: `virtio-sound-device` over VirtIO-MMIO (Phase 3)

- Verified QEMU 10.2.2 supports `-device virtio-sound-device,audiodev=...,streams=1`
  on `-M virt` (VirtIO-MMIO, DeviceID = `25`, VirtIO 1.2 specification §5.14).
- `src/kernel/virtio_snd.c` already implements the full VirtIO-SND control/tx
  virtqueue protocol (`SET_PARAMS`, `PREPARE`, `START`, `STOP`, `RELEASE`,
  48 kHz S16_LE stereo PCM ring) over VirtIO-PCI (`#ifdef __x86_64__`).
- Phase 3 factors the transport register ops (`read_cfg`, `notify_vq`, `setup_vq`,
  `ack_irq`) cleanly between PCI (`x86_64`) and MMIO (`arm64`, scanning
  `0x0A000000..0x0A003E00` stride `0x200` for `Magic == 0x74726976`,
  `DeviceID == 25`, VirtIO Modern MMIO v2, matching `virtio_gpu.c`), and enables
  `src/kernel/linux_snd.c` (`/dev/snd/controlC0`, `/dev/snd/pcmC0D0p`) on ARM64
  so PulseAudio/ALSA and YouTube audio work identically to x86_64 and verify
  against `CP_AUDIO_WAV` + `wavcheck.py`.

---

## 6. Phased Implementation Plan

1. **Phase 1 (Immediate Next — ARM64 Linux-ABI Foundation + Static & Dynamic ELF Hello):**
   - Generate measured Debian 13 ARM64 ABI golden fixtures (`tests/fixtures/abi/linux_arm64_{syscalls,constants,layouts}.golden`) + generator (`tools/linux-abi/gen_arm64_goldens.py`).
   - Implement portable host golden test `src/host/linux_arm64_abi_test.c` (`-DLINUX_ABI_TARGET_ARM64`), wired into BOTH `HOST_TESTS_TARGETS` and `host_tests_linux:` in `Makefile`.
   - Dual-arch `linux_syscall.h`, `linux_layout.h`, `linux_compat.h` (`l_arg` = `x0..x5`, `l_user_sp`), `linux_sigframe.h`.
   - Wire `PROC_FLAG_LINUX_ABI` `svc #0` dispatch in `src/kernel/arch/arm/trap.c`, save live `TPIDR_EL0` in `process.c:save_context()`, enable core `linux_compat*.c`, `vfs_compat.c`, `ext2_compat.c`, `tmpfs_compat.c`, `elf_loader.c`, `program_loader.c`, `linux_exec.c`, and Phase 1 compat VA layout in `arch/arm/mmu.c`.
   - Add kernel unit tests for ARM64 compat dispatch + `struct stat` 128 B + `struct epoll_event` 16 B.
   - Validate TWO live ARM64 Linux ELF probes under Apple Silicon HVF:
     1. Static ARM64 Linux ELF (`svc #0` `write`/`uname`/`getpid`/`brk`/`mmap`/`exit_group`).
     2. Dynamic ARM64 Debian 13 glibc 2.41 PIE (`ld-linux-aarch64.so.1` + `libc.so.6`: `printf`, `stat`, `mmap`, `clock_gettime`, `TLS`).
2. **Phase 2 (Scale, Signals, Threads & 48-Bit VA):**
   - 48-bit VA (`T0SZ=16`, 4-level page tables) + `vm_arch_skip_absent`.
   - 16-bit/generation ASID allocator + raised `MAX_PROCESSES`/`MAX_OPEN_FDS`.
   - Full ARM64 `rt_sigframe` + `fpsimd_context` + vDSO `__kernel_rt_sigreturn` + `clone`/`clone3` (`CONFIG_CLONE_BACKWARDS`) + multi-threaded glibc `pthread` probe under 8-core HVF.
3. **Phase 3 (ARM64 Audio):**
   - `virtio-sound-device` VirtIO-MMIO transport + `linux_snd.c` ALSA enablement + WAV tone verification via `CP_AUDIO_WAV`.
4. **Phase 4 (IPC, Sandbox & Debian 13 ARM64 Chrome Install):**
   - Integrate `@kernel-ipc` (C1/C2) and `@kernel-sandbox` (C6, verifying `AUDIT_ARCH_AARCH64` in seccomp-bpf + `chroot("/proc/self/fdinfo/")` + user/pid/net namespaces on ARM64).
   - Boot `@rootfs-desktop`'s Debian 13 arm64 ext2 rootfs under HVF, run `apt-get install -y ./google-chrome-stable_current_arm64.deb`, verify `dpkg --verify` & `e2fsck -fn`.
5. **Phase 5 (Full Official ARM64 Chrome + Auto-Update + 10 Websites):**
   - Launch unmodified official Google Chrome ARM64 on IceWM (`XHOBBY.BIN` MIT-SHM + SwiftShader + PulseAudio/ALSA), verify `chrome://sandbox` ALL GREEN (no `--no-sandbox`), auto-update, and all 10 real websites locally under Apple Silicon HVF.
