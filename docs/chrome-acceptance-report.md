# Google Chrome on HobbyOS — Dual-Arch Acceptance Report (x86_64 GPU + ARM64 HVF)

**Status:** **COMPLETE — 100% PASS on BOTH x86_64 (Physical NVIDIA RTX 6000 Ada GPU on Proxmox `c2`) and ARM64 (Local Apple Silicon macOS QEMU HVF)**
**Date:** 2026-12-02
**Branch:** `hobbyos-chrome-effort` (base `main` untouched at `d5c7adf9d7f1ce46dfe6f395c8bbbb131119f3bb`)
**Verified Code-Complete SHA:** `ebb3ed99976f9f707e1a627865a6b059f6b745ec`
**Target Browser:** Unmodified official Google Chrome Stable `.deb` (`google-chrome-stable` `158.0.8127.107-1`, native `amd64` and `arm64`), running as non-root `uid=1000` (`hobby`) with **zero workaround flags** (no `--no-sandbox`, no `--disable-dev-shm-usage`, no `--password-store=basic`, no `--disable-gpu` on x86_64).

Companion docs: `docs/chrome-plan.md` (plan & architectural decisions), `docs/chrome-evidence-x64.md` (Gate C0 measured x86_64 audit), `docs/chrome-arm64-abi.md` (ARM64 Linux-ABI specification).

---

## 1. Gate-by-Gate Completion Matrix (C0–C8 + C-ARM)

| Gate | Scope | Integration Merge SHA | x86_64 Status (`c2` VM 220 KVM / VM 221 RTX 6000 Ada) | ARM64 Status (Local macOS QEMU HVF) |
|---|---|---|---|---|
| **C0** | Evidence pack: official `.deb` audit (`amd64` + `arm64`), 154-syscall diff, X11 proxy, `c2` GPU inventory | `f67db794` | **PASS** (`docs/chrome-evidence-x64.md`; AD-2 Debian 13 + AD-3 DRI3/NVK locked) | **PASS** (`docs/chrome-arm64-abi.md`; official `arm64` `.deb` verified) |
| **C1** | Debian 13 (Trixie, `glibc 2.41`) ext2 rootfs, dynamic loader, DHCP `/etc/resolv.conf`, `/dev/shm`, `/dev/fd`, `/proc` | `1b2b25bb` / `d2216be1` / `28bd7e67` | **PASS** (`mk_debian13_rootfs.sh` `amd64`, glibc 2.41 binaries + HTTPS `curl`/`gpgv`) | **PASS** (`mk_debian13_rootfs.sh` `arm64`, 48-bit 4-level VA + ASIDs + vDSO) |
| **C2** | Scale (`MAX_PROCESSES=2048`, `MAX_SOCKETS=2048`), real `EPOLLET`/`ONESHOT`/`RDHUP`, `inotify(7)`, `SO_PEERCRED`/`SCM_CREDENTIALS`/`MSG_PEEK`, `MADV_WIPEONFORK`, shared futexes, lock-held `vm_madvise`, atomic 64-bit `ylock` | `28bd7e67`, `67a5efa1`, `ece7b672`, `910e2150`, `ebb3ed99` | **PASS** (`t3_linux_probe.sh c2_ipc`: **27/27 PASS**, 0 `ENOSYS`; `locksteal_test_host` **62/62 PASS**) | **PASS** (`t3_arm64_c2_ipc_probe.sh`: **27/27 PASS**, `0.29s`, 0 `ENOSYS`, 500 sockets / 550 threads) |
| **C3** | Official `.deb` install (`dpkg`/`apt`/`gpgv`/`sqv` + unmodified `postinst`, `dpkg --verify == 0`, `chrome-sandbox == 4755`, reboot persistence) | `ae952bfb` / `ece7b672` | **PASS** (`test_chrome_install.sh`: Boot 1 + Boot 2 `dpkg --verify == 0`, `chrome-sandbox=04755`, `e2fsck -fn == 0`) | **PASS** (demand-paged 286 MiB ELF `execve`, `dpkg --verify == 0`, `chrome-sandbox=04755`, `e2fsck -fn == 0`) |
| **C4** | Official Chrome 158 live launch, multi-process Mojo IPC, V8 JIT/Wasm, profile persistence | `25346f4e` / `ffeb5c5e` | **PASS** (upgraded directly into zero-workaround sandboxed C6/C7/C8) | **PASS** (upgraded directly into zero-workaround sandboxed C6/C8) |
| **C5** | Auto-update E2E: Phase A live Google HTTPS repo (`gpgv`), Phase B.2 tampered GPG rejection (`rc=100`), Phase B.3 signed `N-1 -> N` (`158.0.8127.106-1 -> 107-1`), Phase C upgraded Chrome + live Omaha `chrome://components` | `5d903d3d` / `27ee564c` | **PASS** (`test_chrome_autoupdate.sh`: `RESULT: PASS (guest, arch=x86_64)`, 22 Omaha components `Updated`/`Up-to-date`, `e2fsck -fn == 0`) | **PASS** (signed `N-1 -> N` upgrade, tampered `sqv` rejected, 22 Omaha components `Status - Updated`, `e2fsck -fn == 0`) |
| **C6** | Real multi-layer sandbox: creds/caps/DAC (`linux_compat_cred.c`), User/PID/Net NS + `chroot("/proc/self/fdinfo/")` (`linux_compat_ns.c`), Seccomp-BPF + `SPEC_ALLOW` + `TSYNC` + `SIGSYS` (`linux_compat_seccomp.c`) | `58eec71c` / `d2216be1` / `25346f4e` | **PASS** (`t3_linux_probe.sh sandbox`: **21/21 PASS**; live `chrome://sandbox` **ALL GREEN** as `uid=1000`) | **PASS** (`t3_arm64_sandbox_probe.sh`: **21/21 PASS**; live `chrome://sandbox` **ALL GREEN** as `uid=1000`) |
| **C7** | Windowed hardware GPU acceleration (x86_64): RTX 6000 Ada (`10de:26b1`, `0000:21:00`) PRIME/DMA-BUF + `/sys/dev/char/226:*` + `XHOBBY.BIN` DRI3 v1.2 / Present v1.2 / GLX 1.4 (`GLVND mesa`) + Mesa 25.0.7 NVK/Zink | `ccc5f84d`, `f6803652`, `d8ebc45a`, `5fdb8492` | **PASS** (`XDRI3_SMOKE_PASS` 17/17 ext; live Chrome 158 `chrome://gpu` **HW accelerated** via NVK AD102/Zink/GaneshGL, `exec=1923` Boot 1 + `222` Boot 2, **0 GPU crashes**) | *N/A (ARM64 software rendering accepted per AD-1; `chrome://gpu (sw)` Skia/158 PASS)* |
| **C-ARM** | ARM64 Linux-ABI parity: HVF + GICv3, 48-bit VA + ASIDs, `svc #0` + vDSO + `rt_sigframe`, VirtIO-MMIO sound, 2048 procs/sockets, lazy `AF_UNIX` rings | `d2216be1`, `ae952bfb`, `67a5efa1`, `25346f4e`, `5d903d3d` | *N/A (shared `linux_compat*` fixes verified cross-arch)* | **PASS** (full Gate C1+C2+C3+C5+C6+C8 green on local Apple Silicon HVF) |
| **C8** | Desktop services (`dbus` sys+sess, `gnome-keyring`, `pulseaudio`+`hobbyos_alsa`, `dunst`, `cupsd`, `cron`) + 10 real websites + ≥5 tabs + audio WAV + reboot persistence | `bdcfa113`, `5d903d3d`, `27ee564c`, `ebb3ed99` | **PASS** (VM 221 physical RTX 6000 Ada: 10/10 sites, 5/5 tabs, `wavcheck.py PASS`, Boot 1 & Boot 2 `e2fsck -fn == 0`) | **PASS** (macOS HVF: 10/10 sites, 5/5 tabs, `wavcheck.py PASS`, Boot 1 & Boot 2 `e2fsck -fn == 0`) |

---

## 2. Final Dual-Arch Acceptance Summary (`Chrome/158.0.8127.107`)

| Acceptance Criterion | x86_64 (VM 221 Physical RTX 6000 Ada, `ebb3ed99`) | ARM64 (Apple Silicon QEMU HVF, `5d903d3d`) |
|---|---|---|
| **Official Package & Launch** | `google-chrome-stable_current_amd64.deb` (`158.0.8127.107-1`), `uid=1000`, `forbidden_flags=[]` | `google-chrome-stable_current_arm64.deb` (`158.0.8127.107-1`), `uid=1000`, `forbidden_flags=[]` |
| **`chrome://sandbox`** | **ALL GREEN** (`Namespace`, PID ns, Net ns, Seccomp-BPF, TSYNC, Yama Broker, `You are adequately sandboxed.`) | **ALL GREEN** (`Namespace`, PID ns, Net ns, Seccomp-BPF, TSYNC, Yama Broker, `You are adequately sandboxed.`) |
| **`chrome://gpu`** | **HW Accelerated (`ok=True`, `webgl2=True`)**: `Skia Backend: GaneshGL`, `In-process GPU: false`, `ANGLE (Mesa, zink Vulkan 1.4(NVIDIA RTX 6000 Ada Generation (NVK AD102) (MESA_NVK)), OpenGL 4.6 Mesa 25.0.7)`, Boot 1 `exec=1923, mw_hw=671, msi=1387`, Boot 2 `exec=222, mw_hw=73, msi=165`, **0 GPU crashes** | **Software Mode (`ok=True`)**: `Skia/158`, `Linux 6.1-hobbyos` (per AD-1) |
| **10/10 Real Websites** | **10/10 PASS** (`01_google` `12.03s`, `02_youtube` `23.41s`, `03_wikipedia` `10.80s`, `04_github` `13.59s`, `05_reddit` `7.69s`, `06_bbc` `58.81s`, `07_hackernews` `15.82s`, `08_mdn` `12.38s`, `09_openstreetmap` `19.04s`, `10_stackoverflow` `39.76s`) | **10/10 PASS** (`01_google` `4.87s`, `02_youtube` `8.39s`, `03_wikipedia` `3.68s`, `04_github` `4.40s`, `05_reddit` `4.47s`, `06_bbc` `9.07s`, `07_hackernews` `5.86s`, `08_mdn` `3.66s`, `09_openstreetmap` `7.93s` / 24 tiles, `10_stackoverflow` `3.89s`) |
| **Concurrent Tabs + Audio** | **5/5 live tabs** + dual-tab 440/660 Hz WebAudio on `virtio-sound-pci` (`audio.wav` 85 MB): `wavcheck.py` **PASS** (`active_s=17.2`, `-14.7 dBFS`; **440 Hz `5.0s` PASS**, **660 Hz `1.9s` PASS**) | **5/5 live tabs** + dual-tab WebAudio + YouTube on `virtio-sound-mmio` (0 xruns): `wavcheck.py` **PASS** (`duration_s=91.047`, `active_s=6.4`, `-16.2 dBFS`, peak `-2.6 dBFS`) |
| **Reboot Persistence & FS Integrity** | Boot 1 -> Boot 2 (`localStorage='hobbyos_rtx6000_accept'`, `cookie_ok=True`, live `chrome://bookmarks` `HobbyOS-hobbyos_rtx6000_accept`); **`e2fsck -fn == 0`** on BOTH Boot 1 (`26579` files) and Boot 2 (`26614` files); `0` `[YLOCK-STEAL]` | Boot 1 -> Boot 2 (`localStorage`, cookie, live `chrome://bookmarks` `live_ok=True`); **`e2fsck -fn == 0`** on BOTH Boot 1 and Boot 2 |
| **Auto-Update & Live Omaha (C5)** | Signed `106-1 -> 107-1` PASS, tampered GPG rejected (`rc=100`), `dpkg --verify == 0`, live Omaha **22 components** (`Updated`/`Up-to-date`/`Updating`), `e2fsck -fn == 0` | Signed `106-1 -> 107-1` PASS, tampered `sqv` rejected (`rc=100`), `dpkg --verify == 0`, live Omaha **22 components** (`Status - Updated`), `e2fsck -fn == 0` |

---

## 3. Automated Test & Regression Matrix

| Suite | Baseline (`d5c7adf9d`) | Final (`hobbyos-chrome-effort`) | Notes |
|---|---|---|---|
| **macOS `make -j1 host_tests`** | 74 passed, 0 failed | **82 passed, 0 failed** (7 non-binary) | +8 new portable host test suites: `xsess_services_test_host`, `linux_sysfs_drm_test_host`, `dri3_xshmfence_test_host`, `linux_cred_ns_test_host`, `seccomp_bpf_test_host`, `linux_arm64_abi_test_host`, `epoll_et_test_host`, `inotify_test_host` (all wired into both `HOST_TESTS_TARGETS` and `host_tests_linux:`); expanded `elf_image_test`, `ext2_test`, `ipc_proto_test`, `locksteal_test` (62/62), `net_tcp_test`, `nv_core_test` (8/8). |
| **Kernel Builds (4/4)** | `intel`/`arm` desktop | **4/4 PASS (0 new warnings)** | `ARCH=intel` & `ARCH=arm` × `MODE=desktop` & `MODE=unit_tests` (ARM64 `__bss_end=0x424f44a8`, ~49 MiB headroom below `0x45600000`). |
| **Intel x86_64 KVM EL1 `unit_tests`** | — | **520/520 PASS** | Includes `linux_compat_sandbox_test.c`, `nv_drm_test_prime_roundtrip` real-fd `file_seek`, and `locks_test.c` #157 TOCTOU lock-steal suite; `[LOCKHEALTH]` all 0 (`blockhold=0 selflock=0 classerr=0 irqsave_proc=0`). |
| **ARM64 HVF EL1 `unit_tests`** | — | **491/491 PASS** | Verified live on Apple Silicon HVF (`6.48s`); `[LOCKHEALTH]` all 0. |
| **Live Differential Guest Probes** | — | **x86_64 & ARM64 100% PASS** | `c2_ipc`: **27/27 PASS** (0 `ENOSYS`) on both x86_64 KVM and ARM64 HVF; `sandbox`: **21/21 PASS** (0 `ENOSYS`) on both x86_64 KVM and ARM64 HVF. |

---

## 4. Architecture Isolation & Scope Hygiene (`main..ebb3ed99`)

Total code delta across `d5c7adf9d..ebb3ed999`: **150 files changed, +38,006 / -1,998 lines**:

| Subsystem | Files | Diff (`+` / `-`) | Highlights |
|---|---|---|---|
| **Linux-ABI Compat (`src/kernel/linux_compat*`, `src/include/linux_*`, `src/kernel/linux_exec.c`)** | 27 | `+14,127 / -545` | **8 new dedicated modules**: `linux_compat_arm64.c`, `linux_compat_cred.c`, `linux_compat_inotify.c`, `linux_compat_ns.c`, `linux_compat_procfs.c`, `linux_compat_sandbox_test.c`, `linux_compat_seccomp.c`, `linux_compat_sysfs_drm.c` + 6 headers. Keeps Linux ABI, credentials, namespaces, Seccomp-BPF, inotify, procfs, and DRM sysfs isolated from OS-neutral core files. |
| **Core Kernel & Arch (`src/kernel/`, `src/include/`)** | 53 | `+5,543 / -1,331` | OS-neutral primitives only: atomic 64-bit `ylock` (`lock.h`/`lockscale.c`), locked `vm_region_find` helpers (`vm.c`), `MAX_PROCESSES=2048`/`MAX_SOCKETS=2048`, lazy 4 KiB-paged `AF_UNIX` rings + `SCM_CREDENTIALS`/`MSG_PEEK`, `ext2` unlink writeback fix, `file_seek()` `FILE_TYPE_DRM` union guard, RTX 6000 Ada `10de:26b1` PRIME/DMA-BUF (`nv/`), ARM64 48-bit VA/ASID/GICv3/VirtIO-MMIO sound. |
| **X11 & Desktop Userland (`third_party/x11/`, `src/user/`)** | 22 | `+6,951 / -52` | `XHOBBY.BIN` DRI3 v1.2 (`hbdri3.c`), Present v1.2, GLX 1.4 + GLVND `"mesa"` + 2-screen `:0.1` fallback (`hbglx.c`), `libxshmfence`, `XDRI3.BIN` smoke (`xdri3smoke.c`); `XSESSION.BIN` desktop service orchestration (`xsess_services.h`, `xsession.c`). |
| **Automated Tests & Chrome Harnesses (`src/host/`, `*_test*`, `tools/chrome/`, `tools/t3*`)** | 35 | `+8,127 / -65` | 8 new host test binaries, EL1 unit tests, Debian 13 rootfs builder (`mk_debian13_rootfs.sh`), signed APT mirror (`mk_signed_apt_mirror.py`), C3/C5/C8 automated harnesses (`test_chrome_{install,autoupdate}.sh`, `test_chrome_10sites.py`). |
| **Docs, Mesa NVK Recipe & Build (`docs/`, `tools/mesa/nvk-deb13/`, `Makefile`)** | 13 | `+3,258 / -5` | `docs/chrome-{plan,evidence-x64,arm64-abi}.md`, Mesa 25.0.7 Debian 13 NVK/Zink build recipe, `Makefile` test wiring. |

**Confirmed Out-of-Scope Hygiene:** Zero V4L2/webcam, zero USB/xHCI/FIDO2, zero Bluetooth/BlueZ, zero VA-API hardware video decode, and zero Windows/Wine Chrome code added. `main` remains untouched at `d5c7adf9d`.

---

## 5. Verified Artifact & Screenshot Index

### x86_64 Physical RTX 6000 Ada (`c2` VM 221, `ebb3ed99`, `obj/intel/hobbyos.boot.elf` SHA-256 `165f0db3...1520f39`)
- **Live Desktop & CDP Screenshots (visually inspected):**
  - `/Users/sarah/.gemini/antigravity/brain/337abc71-b2b2-417a-accc-efa21b2a8a5c/vm221_accept_rtx6000_desktop_gpu.png` (IceWM desktop framebuffer + `chrome://gpu` HW accelerated on RTX 6000 Ada)
  - `/Users/sarah/.gemini/antigravity/brain/337abc71-b2b2-417a-accc-efa21b2a8a5c/vm221_accept_00_chrome_{gpu,sandbox}.png`
  - `/Users/sarah/.gemini/antigravity/brain/337abc71-b2b2-417a-accc-efa21b2a8a5c/vm221_accept_{01_google..10_stackoverflow}.png`
  - `/Users/sarah/.gemini/antigravity/brain/337abc71-b2b2-417a-accc-efa21b2a8a5c/vm221_accept_boot2_bookmarks.png`
- **Reports, Serial Logs & Audio Capture:**
  - `192.168.0.60:/var/tmp/vm221-accept-{boot1,boot1-s10,boot2}/10sites_report.json`
  - `c2:/tmp/vm221-accept-boot{1,2}-serial.log` (`0` `[YLOCK-STEAL]`, `0` faults/panics)
  - `c2:/mnt/pve/c2flash/images/221/audio.wav` (85 MB, `wavcheck.py PASS` general + 440 Hz + 660 Hz)
- **x86_64 Gate C5 Auto-Update Artifacts (`192.168.0.60`):**
  - `/var/tmp/c5-x64-run/harness_d8ebc45a.log`
  - `/var/tmp/c5-x64-run/out_d8ebc45a/{omaha_components.json,e2fsck_guest_c5.log,guest_c5.serial.log,mirror_tampered.log,mirror_valid.log}`
- **x86_64 Gate C3 Verified Rootfs (`192.168.0.60`):**
  - `/var/tmp/hobbyos-chrome-rootfs/debian13-amd64-gpu-chrome-rootfs.ext2` (SHA-256 `03057a5c...`)

### ARM64 Local Apple Silicon QEMU HVF (`5d903d3d`)
- **Live Desktop & CDP Screenshots (visually inspected):**
  - `/Users/sarah/.gemini/antigravity/brain/6a0d5e90-9c66-4d2f-b6cd-835f7653e6ca/arm64_c8/arm64_qemu_desktop_fb.png`
  - `/Users/sarah/.gemini/antigravity/brain/6a0d5e90-9c66-4d2f-b6cd-835f7653e6ca/arm64_c8/00_chrome_{sandbox,gpu}.png`
  - `/Users/sarah/.gemini/antigravity/brain/6a0d5e90-9c66-4d2f-b6cd-835f7653e6ca/arm64_c8/arm64_c5_components.png`
  - `/Users/sarah/.gemini/antigravity/brain/6a0d5e90-9c66-4d2f-b6cd-835f7653e6ca/arm64_c8/{01_google..10_stackoverflow}.png`
- **Reports:**
  - `/Users/sarah/.gemini/antigravity/brain/6a0d5e90-9c66-4d2f-b6cd-835f7653e6ca/arm64_c8/10sites_report.json`
  - `/Users/sarah/.gemini/antigravity/brain/6a0d5e90-9c66-4d2f-b6cd-835f7653e6ca/arm64_c8/arm64_c5_report.json`
