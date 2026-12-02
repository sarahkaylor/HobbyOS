# Google Chrome on HobbyOS — Gate C0 Measured Evidence Pack (x86_64) & `c2` Infrastructure Inventory

**Measured date:** 2026-12-02 UTC  
**Measurement environment:** Dedicated Proxmox VM `220` (`hobbyos-chrome-x64`) on `c2` — Debian GNU/Linux 13.8 (Trixie), Linux `6.12.118+deb13-amd64`, `glibc 2.41`, 32 vCPUs (`cpu: host`, nested `/dev/kvm`), 64 GiB RAM (1 GiB hugepages), 250 GiB disk.  
**HobbyOS baseline diffed against:** `src/include/linux_syscall.h`, `src/kernel/linux_compat*.c`, `src/kernel/{ext2,tmpfs,vfs}_compat.c`, `src/kernel/arch/x64/trap.c` (204 wired Linux x86_64 syscalls at Wave 0 HEAD).

---

## 1. Proxmox `c2` Infrastructure Inventory & New Builder VM

### 1.1 Host `c2` Hardware & Constraints (`ssh c2` / `root@192.168.0.19`)
- **CPUs:** 2x AMD EPYC 7513 32-Core (128 hardware threads), `kvm_amd` nested virtualization **enabled (`nested=1`)**.
- **Memory:** 2.0 TiB DDR4 total; **1,970 x 1 GiB HugePages pre-allocated** (`893/985` free on NUMA node 0, `893/985` free on NUMA node 1; only ~17 GiB normal 4K RAM free). **CRITICAL RULE:** Every VM created on `c2` **MUST** set `hugepages: 1024`, `numa: 1`, `balloon: 0`, and `numa0`/`numa1` bindings so it allocates from the 1.78 TiB hugepage pool rather than exhausting 4K host RAM.
- **Network Bridges:** `vmbr0` (`192.168.0.19/24`, UP, gateway `192.168.0.1`, DHCP active); `vmbr1` (`10.99.0.1/24`, DOWN).
- **Storage Pools (`pvesm status`):**
  - `c2flash` (CIFS, fast NVMe NAS): 9.68 TiB total, **5.15 TiB available** (46.85% used) — recommended for VM disks.
  - `flash` (CIFS): 3.63 TiB total, 1.63 TiB available.
  - `local-lvm` (lvmthin): 319.5 GiB total, 168.5 GiB available.
  - `local` (dir): 93.9 GiB total, 75.0 GiB available.
  - `unas` (CIFS): 74.5 TiB total, 27.0 TiB available.

### 1.2 Existing VMs on `c2` (Untouched) + Cluster VMID Inventory
| VMID | Name | Status | vCPUs | RAM | Disk | Notes |
|---:|---|---|---:|---:|---:|---|
| 113 | `c2flash` | running | 64 | 64 GiB | 64 GiB | HostPCI `0000:01:00` (MegaRAID PERC H755) — DO NOT TOUCH |
| 115 | `head-node` | running | 64 | 64 GiB | 512 GiB | `192.168.0.110` — DO NOT TOUCH |
| 123 | `plex` | running | 24 | 24 GiB | 384 GiB | DO NOT TOUCH |
| 126 | `linuxci` | running | 48 | 32 GiB | 250+120 GiB | `192.168.0.25`, Ubuntu 26.04.1 LTS (kernel 7.0.0-44), 72 GiB free — verified healthy, UNTOUCHED |
| 140 | `kimi-k31` | stopped | 128 | 1.55 TiB | 200 GiB | References `hostpci0: 0000:21:00`, `hostpci1: 0000:81:00` |
| 210 | `nv-c2-stage` | stopped | 16 | 16 GiB | 200 GiB | `192.168.0.210` (prior NVIDIA staging VM) |
| 211 | `nv-hobbyos` | stopped | 12 | 32 GiB | raw NVMe | Prior HobbyOS RTX VM (`hostpci0: 0000:21:00,pcie=1`, OVMF, q35) |
| **220** | **`hobbyos-chrome-x64`** | **running** | **32** | **64 GiB** | **250 GiB** | **NEW dedicated Chrome builder/test VM (Debian 13.8, `192.168.0.60`, nested KVM)** |

*(Other Proxmox cluster nodes occupy VMIDs 100–111, 117, 118; VMIDs 220–299 are free across the cluster.)*

### 1.3 PCIe GPUs & IOMMU Groups on `c2`
| PCIe Addr | Device | PCI ID | Driver | IOMMU Group | Current Status |
|---|---|---|---|---:|---|
| `0000:21:00.0` | **NVIDIA AD102GL [RTX 6000 Ada Generation]** (48 GB) | `10de:26b1` | `vfio-pci` | **44** (isolated) | **FREE & HEALTHY** — not attached to any running VM; ready for passthrough (`hostpci0: 0000:21:00,pcie=1`) |
| `0000:21:00.1` | NVIDIA AD102 High Definition Audio | `10de:22ba` | `vfio-pci` | **45** (isolated) | Companion audio function for `0000:21:00` |
| `0000:81:00.0` / `.1` | NVIDIA AD102GL [RTX 6000 Ada Generation] (#2) | `10de:26b1` / `10de:22ba` | *(vanished)* | *(boot: 128/129)* | **OFFLINE since Nov 28 FLR timeout** (`vfio-pci 0000:81:00.0: not ready 65535ms after FLR`, `Unable to change power state from D3cold to D0`). Requires a future `c2` host reboot to recover; do not reboot while VMs 113/115/123/126 are running. |
| `0000:62:00.0` | Matrox G200eW3 Integrated BMC VGA | `102b:0536` | `mgag200` | — | Host BMC console only |

**GPU Passthrough Attachment Plan:**
- Keep `0000:21:00` **detached** from `hobbyos-chrome-x64` (VM 220) so the builder/CI VM stays running 24/7 (using nested KVM + `virtio-gpu`/Venus/SwiftShader for Gates C1–C6) without locking the physical RTX 6000 Ada.
- For Gate C7/C8 native x86_64 GPU validation, attach `hostpci0: 0000:21:00,pcie=1` directly to a dedicated HobbyOS Proxmox VM (e.g. VM 221 `hobbyos-chrome-gpu`, modeled on proven `211.conf`: `q35`, `ovmf`, `cpu: host`, `hugepages: 1024`, `numa: 1`, NVMe ext2 root + `hostpci0: 0000:21:00,pcie=1`). HobbyOS's `nv_drm.c` already targets AD102 (`10de:2684`/`10de:26b1`) + Mesa NVK.

### 1.4 New Dedicated VM Access (`hobbyos-chrome-x64`, VM 220)
- **Direct SSH (verified passwordless from Mac):**
  ```bash
  ssh -i ~/.ssh/id_proxmox sarah@192.168.0.60   # also accepts ~/.ssh/id_linuxci and ~/.ssh/id_localdomain
  ```
- **Specs:** Debian 13.8 (Trixie), Linux `6.12.118+deb13-amd64`, `glibc 2.41`, 32 vCPUs (`cpu: host`), 64 GiB RAM (1G hugepages, node 0), 250 GiB raw disk on `c2flash` (235 GiB free), MAC `BC:24:11:84:F0:C0`, DHCP IP `192.168.0.60`, `qemu-guest-agent` active, `/dev/kvm` verified (`sarah` in `kvm` group), passwordless `sudo`.
- **Preinstalled tools:** `clang-19`, `lld`, `llvm`, `build-essential`, `nasm`, `meson`, `ninja-build`, `qemu-system-x86` (10.0.13), `ovmf`, `debootstrap`, `e2fsprogs`, `strace`, `xvfb`, `dbus-x11`, `mesa-vulkan-drivers`, `google-chrome-stable` (`158.0.8127.107-1`).

---

## 2. Official Google Chrome `.deb` & APT Repository Audit

### 2.1 Official Download URLs, Versions & SHA-256s (Both `amd64` and `arm64` Confirmed!)
| Arch | Official Direct URL | Version | Size (bytes) | SHA-256 |
|---|---|---|---:|---|
| `amd64` | `https://dl.google.com/linux/direct/google-chrome-stable_current_amd64.deb` | `158.0.8127.107-1` | `152,350,628` | `fad824640cf22c30d0107952e4fa725da307e249e3401ffce67106e9229d6c78` |
| `arm64` | `https://dl.google.com/linux/direct/google-chrome-stable_current_arm64.deb` | `158.0.8127.107-1` | `142,290,768` | `5219b93ae567c8ccc4e80626d1c5f959147222caee961b8efa6bd2f60f1b9fa5` |

- **Official APT Repository (BOTH `amd64` and `arm64` published in `Release`):**
  - Legacy URL still live: `https://dl.google.com/linux/chrome/deb/dists/stable/Release` (`Architectures: amd64 arm64`).
  - **IMPORTANT MEASURED CHANGE:** Chrome 158's `postinst` / `/opt/google/chrome/cron/google-chrome` now writes a **DEB822** source file `/etc/apt/sources.list.d/google-chrome.sources` pointing to **`https://dl.google.com/linux/chrome-stable/deb/`** with `Signed-By: /usr/share/keyrings/google-chrome.gpg` (decoded directly via `base64 -d`, no `apt-key`).
  - Verified `apt-cache policy google-chrome-stable` after `apt-get update` on Debian 13:
    ```
google-chrome-stable:
  Installed: 158.0.8127.107-1
  Candidate: 158.0.8127.107-1
  Version table:
 *** 158.0.8127.107-1 500
        500 https://dl.google.com/linux/chrome-stable/deb stable/main amd64 Packages
        100 /var/lib/dpkg/status
    ```

### 2.2 Package Metadata (`dpkg-deb -I`)
```
new Debian package, version 2.0.
 size 152350628 bytes: control archive=12444 bytes.
    1112 bytes,    12 lines      control
   20135 bytes,   504 lines   *  postinst             #!/bin/sh
   14993 bytes,   354 lines   *  postrm               #!/bin/sh
    1614 bytes,    48 lines   *  prerm                #!/bin/sh
 Package: google-chrome-stable
 Version: 158.0.8127.107-1
 Architecture: amd64
 Maintainer: Chrome Linux Team <chromium-dev@chromium.org>
 Installed-Size: 471152
 Pre-Depends: dpkg (>= 1.14.0)
 Depends: ca-certificates, fonts-liberation, libasound2 (>= 1.0.17), libatk-bridge2.0-0 (>= 2.5.3), libatk1.0-0 (>= 2.11.90), libatspi2.0-0 (>= 2.9.90), libc6 (>= 2.25), libcairo2 (>= 1.14.0), libcups2 (>= 1.7.0), libcurl3-gnutls | libcurl3-nss | libcurl4 | libcurl3, libdbus-1-3 (>= 1.9.14), libexpat1 (>= 2.1~beta3), libgbm1 (>= 17.1.0~rc2), libglib2.0-0 (>= 2.49.3), libgtk-3-0 (>= 3.9.10) | libgtk-4-1, libnspr4 (>= 2:4.9-2~), libnss3 (>= 2:3.35), libpango-1.0-0 (>= 1.14.0), libudev1 (>= 183), libvulkan1, libx11-6 (>= 2:1.4.99.1), libxcb1 (>= 1.9.2), libxcomposite1 (>= 1:0.4.4-1), libxdamage1 (>= 1:1.1), libxext6, libxfixes3, libxkbcommon0 (>= 0.5.0), libxrandr2, wget, xdg-utils (>= 1.0.2)
 Provides: www-browser
 Section: web
 Priority: optional
 Description: The web browser from Google
  Google Chrome is a browser that combines a minimal design with sophisticated technology to make the web faster, safer, and easier.
```
- `arm64` control metadata is identical (`Installed-Size: 460516`, same `Pre-Depends` and `Depends`).
- **Key file permissions verified in payload:** `/opt/google/chrome/chrome-sandbox` = **`4755`** (`-rwsr-xr-x`), `/opt/google/chrome/chrome` = `755` (`309.3 MB`), `chrome_crashpad_handler` = `755` (`2.0 MB`), bundled `WidevineCdm/_platform_specific/linux_{x64,arm64}/libwidevinecdm.so` included in `.deb`.

### 2.3 Maintainer Scripts (`postinst`, `prerm`, `postrm`), `cron/google-chrome`, and Launcher Wrapper
- **`postinst` (504 lines, `#!/bin/sh`):**
  - External commands required: `apt-config`, `base64`, `cat`, `chmod`, `find`, `grep`, `ln`, `mkdir`, `mv`, `rm`, `sed`, `touch`, `update-alternatives`, `xdg-icon-resource` (optional: `apparmor_parser` only if AppArmor ABI 4.0 present).
  - Side effects verified: creates `/usr/share/keyrings/google-chrome.gpg`, `/etc/apt/sources.list.d/google-chrome.sources`, `/etc/default/google-chrome`, `/etc/cron.daily/google-chrome`, registers `update-alternatives` for `x-www-browser` / `gnome-www-browser` / `google-chrome`, installs icons & `.desktop` entry.
  - `dpkg --verify google-chrome-stable` exited `0` (clean).
- **`prerm` (48 lines) / `postrm` (354 lines):** mirror `update-alternatives`, `xdg-icon-resource`, and cleanup of `.sources` + keyring on purge.
- **`/opt/google/chrome/cron/google-chrome` (327 lines, `#!/bin/sh`):** idempotently refreshes `/usr/share/keyrings/google-chrome.gpg` via `base64 -d` + atomic `mv`, migrates legacy `.list` to DEB822 `.sources`, and uses `apt-config shell` to query `Dir::Etc::sourceparts/d` and `Dir::Etc::trustedparts/d`.
- **`/opt/google/chrome/google-chrome` wrapper (IMPORTANT RUNTIME REQUIREMENT):**
  - Uses **`#!/bin/bash`** (not `/bin/sh`) with **bash process substitution**:
    ```bash
    exec < /dev/null
    exec > >(exec cat)
    exec 2> >(exec cat >&2)
    exec -a "$0" "$HERE/chrome" "$@"
    ```
  - Requires `bash`, `readlink -f`, `dirname`, `mkdir -p`, `touch`, `cat`, pipes, and `/dev/fd/*` (`/proc/self/fd/*`).

---

## 3. ELF Symbol Version Ceiling (`objdump -T` / `readelf -V`) & Debian 12 vs 13 Recommendation

### 3.1 Measured Max Required Symbol Versions (`*UND*` via `objdump -T` & `VERNEED` via `readelf -V`)
| Binary (in `/opt/google/chrome/`) | amd64 max `GLIBC` | amd64 max `GLIBCXX`/`GCC`/`CXXABI` | arm64 max `GLIBC` | arm64 max `GLIBCXX`/`GCC`/`CXXABI` |
|---|---|---|---|---|
| `WidevineCdm/_platform_specific/linux_x64/libwidevinecdm.so` | `2.17` | GCC_3.0 | `2.17` | GCC_3.0 |
| `chrome` | `2.25` | GCC_4.2.0 | `2.25` | GCC_4.5.0 |
| `chrome-management-service` | `2.25` | GCC_3.0 | `2.25` | GCC_3.0 |
| `chrome-sandbox` | `2.4` | *(none)* | `2.17` | *(none)* |
| `chrome_crashpad_handler` | `2.17` | GCC_3.0 | `2.17` | GCC_3.0 |
| `libLiteRtWebGpuAccelerator.so` | `2.25` | GCC_4.2.0 | `2.25` | GCC_4.2.0 |
| `liboptimization_guide_internal.so` | `2.25` | GCC_4.2.0 | `2.25` | GCC_4.2.0 |
| `libqt5_shim.so` | `2.14` | CXXABI_1.3.9, GLIBCXX_3.4 | `2.17` | CXXABI_1.3.9, GLIBCXX_3.4 |
| `libqt6_shim.so` | `2.14` | CXXABI_1.3.9, GLIBCXX_3.4 | `2.17` | CXXABI_1.3.9, GLIBCXX_3.4 |
| `libvk_swiftshader.so` | `2.17` | GCC_3.0 | `2.17` | GCC_3.0 |
| `libvulkan.so.1` | `2.16` | GCC_3.0 | `2.17` | GCC_3.0 |

- **Overall ceiling across ALL bundled Chrome ELFs (both amd64 & arm64):**
  - **`GLIBC_2.25`** (highest across `chrome`, `chrome-management-service`, `libLiteRtWebGpuAccelerator.so`, `liboptimization_guide_internal.so`).
  - **`GLIBCXX_3.4` / `CXXABI_1.3.9`** (ONLY in optional `libqt5_shim.so` / `libqt6_shim.so`; `chrome` itself links its own static `libc++` and has **zero** `libstdc++` dependency!).
  - **`GCC_4.2.0`** (amd64) / **`GCC_4.5.0`** (arm64).
- **Complete External `DT_NEEDED` Closure (39 DSOs, identical on amd64 & arm64 except dynamic linker):**
  - `ld-linux-x86-64.so.2`, `libQt5Core.so.5`, `libQt5Gui.so.5`, `libQt5Widgets.so.5`, `libQt6Core.so.6`, `libQt6Gui.so.6`, `libQt6Widgets.so.6`, `libX11.so.6`, `libXcomposite.so.1`, `libXdamage.so.1`, `libXext.so.6`, `libXfixes.so.3`, `libXrandr.so.2`, `libasound.so.2`, `libatk-1.0.so.0`, `libatk-bridge-2.0.so.0`, `libatspi.so.0`, `libc.so.6`, `libcairo.so.2`, `libcups.so.2`, `libdbus-1.so.3`, `libdl.so.2`, `libexpat.so.1`, `libgbm.so.1`, `libgcc_s.so.1`, `libgio-2.0.so.0`, `libglib-2.0.so.0`, `libgobject-2.0.so.0`, `libm.so.6`, `libnspr4.so`, `libnss3.so`, `libnssutil3.so`, `libpango-1.0.so.0`, `libpthread.so.0`, `libsmime3.so`, `libstdc++.so.6`, `libudev.so.1`, `libxcb.so.1`, `libxkbcommon.so.0`
  - *(Note: `libQt5*`/`libQt6*` are only needed by optional `libqt5_shim.so`/`libqt6_shim.so`; GTK3 `libgtk-3.so.0` and `libvulkan.so.1`/`libEGL.so.1`/`libGL.so.1` are loaded via `dlopen` at runtime.)*

### 3.2 Rootfs Recommendation: **Debian 13 (Trixie, `glibc 2.41`)** vs Debian 12 (Bookworm, `glibc 2.36`)
| Criterion | Debian 12 (Bookworm, `glibc 2.36`) | **Debian 13 (Trixie, `glibc 2.41`) — RECOMMENDED** |
|---|---|---|
| Satisfies Chrome's `GLIBC_2.25` / `GLIBCXX_3.4` floor | Yes | **Yes** |
| Support status (Dec 2026) | Regular security support ended June 2026 (LTS only) | **Current Debian Stable (`13.8`), active mirrors & security updates through 2028+** |
| Official `apt install ./google-chrome-stable_current_amd64.deb` | Works | **Verified 100% GREEN** (Debian 13's `*t64` packages provide virtual `libasound2`, `libgtk-3-0`, `libglib2.0-0`, `libcups2`, etc. cleanly — 0 dependency errors, `dpkg --verify` exits 0) |
| Mesa / GTK3 / NSS / OpenSSL / PipeWire / CA certs | Older (Mesa 22.3, OpenSSL 3.0) | **Modern (Mesa 25.0, OpenSSL 3.5, GTK 3.24.49, PipeWire 1.4, current CA bundle)** |
| Syscall surface delta vs HobbyOS | Still needs `clone3`, `faccessat2`, `rseq`/`statx` | **Identical finite 25-syscall diff** (measured directly on Debian 13.8 below — zero unexpected 6.x blockers; `apt` + `dpkg` + full sandboxed Chrome all cleanly bounded) |
| Dual-arch `debootstrap` parity (`amd64` + `arm64`) | Yes | **Yes — matches our `hobbyos-chrome-x64` test/builder VM 1:1 for zero-drift differential testing!** |

> **Verdict:** Pin our HobbyOS Chrome ext2 rootfs (`amd64` and `arm64`) to **Debian 13 (Trixie, `glibc 2.41`)**.

---

## 4. Measured Runtime Verification (`chrome://sandbox`, `chrome://gpu`, `chrome://components`, X11)

### 4.1 Full Sandboxed Chrome Verified During `strace -f` (`chrome://sandbox`)
```
Sandbox Status
Layer 1 Sandbox	Namespace
PID namespaces	Yes
Network namespaces	Yes
Seccomp-BPF sandbox	Yes
Seccomp-BPF sandbox supports TSYNC	Yes
Ptrace Protection with Yama LSM (Broker)	No
Ptrace Protection with Yama LSM (Non-broker)	No

You are adequately sandboxed.
```
### 4.2 Omaha Component Updater (`chrome://components`)
- Loaded **22 components**, including live Omaha update (`Optimization Guide On DeviceModels Manifest - Version: 1.20261108.2 Status - Updated`) and `Widevine Content Decryption Module`.
### 4.3 `chrome://gpu` (Under Software Xvfb in VM 220)
- Reported `Chrome/158.0.8127.107`, `Skia/158`, `ANGLE commit 5325970247c1`, `--ozone-platform=x11`, clean software compositing/rasterization fallback when no hardware DRI3/GPU is attached (exact baseline for ARM64 & Gate C4 before Gate C7 RTX 6000 Ada + DRI3 bring-up).

### 4.4 Measured X11 `QueryExtension` List (17 Extensions via Unix-Socket Proxy)
| X11 Extension | Current `XHOBBY.BIN` (`third_party/x11/build-server.sh`) | Gate |
|---|---|---|
| `BIG-REQUESTS` | Built-in (X.Org core) | Ready |
| `Composite` | Enabled | Ready |
| `DAMAGE` | Enabled | Ready |
| `DRI3` | **DISABLED (`-Ddri3=false`)** | **Gate C7 (REQUIRED for windowed GPU)** |
| `GLX` | Disabled (`-Dglx=false`) | Optional if ANGLE uses Vulkan/DRI3; verify C7 |
| `Generic Event Extension` | Built-in (XGE core) | Ready |
| `MIT-SCREEN-SAVER` | Enabled (`-Dscreensaver=true`) | Ready |
| `MIT-SHM` | Enabled (`-Dmitshm=true`) | Ready |
| `Present` | Disabled with DRI3 | **Gate C7 (REQUIRED with DRI3)** |
| `RANDR` | Enabled | Ready |
| `RENDER` | Enabled | Ready |
| `SHAPE` | Built-in (Xext core) | Ready |
| `SYNC` | Built-in (Xext core) | Ready |
| `XFIXES` | Enabled | Ready |
| `XInputExtension` | Built-in (Xi core; verify XI2.2) | Verify C4/C7 |
| `XKEYBOARD` | Enabled (`US.XKM`) | Ready |
| `XTEST` | Built-in (Xext core) | Ready |

---

## 5. Complete Measured Syscall Diff (`strace -f -c` vs HobbyOS Kernel)

### 5.1 Workload Summary
| Workload | Unique Syscalls | Total Syscalls |
|---|---:|---:|
| (i) `apt-get install -y ./google-chrome-stable_current_amd64.deb` (fresh install + 50 deps + `postinst`) | 110 | 330,177 |
| (ii) `google-chrome-stable --no-sandbox` (`https://example.com` via CDP) | 129 | 150,473 |
| (iii) Full sandboxed `google-chrome-stable` (`example.com` + `chrome://sandbox` + `chrome://gpu` + `chrome://components`) | 132 | 310,781 |
| (iv) `apt-get update` (against Google official signed HTTPS repo + Debian 13) | 74 | 14,980 |

**Union across all 4 workloads:** **154 unique x86_64 syscalls** -> **111 wired & real** in HobbyOS, **18 wired but stub/partial/FS-specific**, and **exactly 25 unwired (`-ENOSYS`)**.

### 5.2 Exact Missing Syscalls Table (25 Unwired Syscalls -> `-ENOSYS` Today)
| x86_64 NR | Syscall | `apt install` | `--no-sandbox` | Sandboxed | `apt update` | Priority / Gate | Owner | Notes |
|---:|---|---:|---:|---:|---:|---|---|---|
| `40` | `sendfile` | 0 | 2 | 2 | 0 | Tier-1 / C2 | @kernel-ipc | File/socket copy (`sendfile`); 2 calls in Chrome |
| `81` | `fchdir` | 0 | 2 | 0 | 0 | Tier-1 / C2 | @kernel-ipc | `fchdir` — directory fd chdir (2 calls in Chrome --no-sandbox / helpers) |
| `111` | `getpgrp` | 0 | 2 | 2 | 0 | Tier-1 / C2 | @kernel-ipc | `getpgrp` — trivial wrapper around `getpgid(0)` (2 calls) |
| `115` | `getgroups` | 1 | 0 | 0 | 1 | Tier-1 / C6a | @kernel-sandbox | `getgroups` — `apt` privilege drop + multi-user cred query |
| `116` | `setgroups` | 5 | 0 | 0 | 8 | Tier-1 / C6a | @kernel-sandbox | `setgroups` — **`apt` (`_apt` user drop)** & sandbox; required for C3/C6a |
| `117` | `setresuid` | 5 | 0 | 0 | 8 | Tier-1 / C6a | @kernel-sandbox | `setresuid` — **`apt` (`_apt` user drop)** & Chrome sandbox; required for C3/C6a |
| `118` | `getresuid` | 3 | 2 | 5 | 6 | Tier-1 / C6a | @kernel-sandbox | `getresuid` — Chrome + `apt` identity check; required for C3/C6a |
| `119` | `setresgid` | 5 | 0 | 0 | 8 | Tier-1 / C6a | @kernel-sandbox | `setresgid` — **`apt` (`_apt` user drop)** & Chrome sandbox; required for C3/C6a |
| `120` | `getresgid` | 3 | 2 | 5 | 6 | Tier-1 / C6a | @kernel-sandbox | `getresgid` — Chrome + `apt` identity check; required for C3/C6a |
| `125` | `capget` | 2 | 0 | 2 | 0 | Tier-2 / C6a | @kernel-sandbox | `capget` — `libcap` / Chrome / `dpkg` capability query (`_LINUX_CAPABILITY_VERSION_3`) |
| `126` | `capset` | 2 | 25 | 43 | 0 | Tier-1 / C6a | @kernel-sandbox | `capset` — Chrome calls 25–43x to drop all caps (`eff=perm=inh=0`) |
| `161` | `chroot` | 0 | 0 | 1 | 0 | Tier-2 / C6b | @kernel-sandbox | `chroot` — Chrome Layer-1 sandbox calls **`chroot("/proc/self/fdinfo/")`** |
| `219` | `restart_syscall` | 0 | 1 | 1 | 0 | Kernel internal | N/A | `restart_syscall` — kernel-synthesized restart after signal; not user-invoked directly |
| `247` | `waitid` | 0 | 0 | 1 | 0 | Tier-2 / C2 | @kernel-ipc | `waitid` — used by Chrome sandboxed child management (`P_PID`/`P_PIDFD`) |
| `272` | `unshare` | 0 | 0 | 2 | 0 | Tier-2 / C6b | @kernel-sandbox | `unshare` — Chrome Layer-1 sandbox calls **`unshare(CLONE_NEWUSER)`** (2x) |
| `277` | `sync_file_range` | 2,576 | 0 | 0 | 0 | Tier-1 / C2 | @kernel-ipc | `sync_file_range` — **`dpkg` calls 2,576x** during `.deb` unpack (writeback hint; safe to map to ext2 sync/no-op) |
| `299` | `recvmmsg` | 0 | 228 | 4,502 | 0 | Tier-1 / C2 | @kernel-ipc | `recvmmsg` — Chrome network/QUIC calls **4,502x** (batch UDP recv); implement loop over `recvmsg` |
| `317` | `seccomp` | 10 | 0 | 118 | 0 | Tier-2 / C6c | @kernel-sandbox | `seccomp` — **118 calls** in sandboxed Chrome (`SECCOMP_SET_MODE_FILTER` with `TSYNC` & `SPEC_ALLOW`, NULL->`-EFAULT` probe); 10x in `apt` |
| `326` | `copy_file_range` | 14 | 0 | 0 | 0 | Tier-1 / C2 | @kernel-ipc | `copy_file_range` — `apt`/`dpkg`/coreutils copy (14 calls); falls back on `-ENOSYS` but trivial to implement |
| `329` | `pkey_mprotect` | 0 | 146 | 239 | 0 | Optional / ENOSYS | Safe fallback | `pkey_mprotect` — V8 PKU JIT write protection; only called if `pkey_alloc` succeeds |
| `330` | `pkey_alloc` | 0 | 2 | 2 | 0 | Optional / ENOSYS | Safe fallback | `pkey_alloc` — V8 probes PKU; `-ENOSYS`/`-ENOSPC` cleanly disables PKU |
| `434` | `pidfd_open` | 0 | 1 | 1 | 0 | Tier-1 / C2 | @kernel-ipc | `pidfd_open` — `dbus-daemon` & Chrome process supervision (1 call; fallback exists, easy to wire) |
| `435` | `clone3` | 102 | 369 | 259 | 0 | Tier-1 / C1-C2 | @kernel-ipc | `clone3` — **glibc 2.34+ `pthread_create` & `posix_spawn`** (102–369 calls); MUST implement cleanly |
| `439` | `faccessat2` | 47 | 79 | 79 | 20 | Tier-1 / C1-C2 | @kernel-ipc | `faccessat2` — **glibc 2.33+ `faccessat()`** (20–79 calls across all 4 workloads); simple extension of `faccessat` with flags |
| `444` | `landlock_create_ruleset` | 0 | 1 | 1 | 0 | Optional / ENOSYS | Safe fallback | `landlock_create_ruleset` — Chrome probes Landlock (1x); `-ENOSYS` cleanly skips |

### 5.3 Wired Syscalls Requiring Upgrades / Semantic Fixes (18 Entries + Known Runtime Gaps)
| x86_64 NR | Syscall | `apt install` | `--no-sandbox` | Sandboxed | `apt update` | Current HobbyOS Handler | Required Work |
|---:|---|---:|---:|---:|---:|---|---|
| `24` | `sched_yield` | 0 | 65 | 120 | 0 | `linux_compat.c:l_core_yield`, `arch/x64/trap.c:switch` | Voluntary reschedule check (`sched_yield` currently no-op in `l_core_yield`) |
| `77` | `ftruncate` | 368 | 518 | 702 | 2 | `ext2_compat.c:e2c_ftruncate` | `e2c_ftruncate` calls `file_ftruncate` (handles ext2, memfd, VFS); verify tmpfs `/dev/shm` `ftruncate` op |
| `85` | `creat` | 0 | 150 | 301 | 0 | `ext2_compat.c:e2c_creat`, `tmpfs_compat.c:t_creat` | `creat` handled by ext2 + tmpfs (sufficient for ext2 rootfs + `/tmp` + `/dev/shm`) |
| `86` | `link` | 5 | 11 | 0 | 0 | `ext2_compat.c:e2c_link`, `tmpfs_compat.c:t_link` | `link` handled by ext2 + tmpfs |
| `88` | `symlink` | 78 | 4 | 4 | 2 | `ext2_compat.c:e2c_symlink`, `tmpfs_compat.c:t_symlink` | `symlink` handled by ext2 + tmpfs |
| `102` | `getuid` | 127 | 26 | 27 | 37 | `linux_compat.c:l_core_getuid` | **Hardcoded `0`!** Must return real `cred->uid` (Gate C6a, `@kernel-sandbox`) |
| `104` | `getgid` | 64 | 26 | 27 | 15 | `linux_compat.c:l_core_getuid` | **Hardcoded `0`!** Must return real `cred->gid` (Gate C6a, `@kernel-sandbox`) |
| `107` | `geteuid` | 138 | 76 | 90 | 37 | `linux_compat.c:l_core_getuid` | **Hardcoded `0`!** Must return real `cred->euid` (Gate C6a, `@kernel-sandbox`) |
| `108` | `getegid` | 42 | 28 | 28 | 7 | `linux_compat.c:l_core_getuid` | **Hardcoded `0`!** Must return real `cred->egid` (Gate C6a, `@kernel-sandbox`) |
| `138` | `fstatfs` | 198 | 108 | 108 | 0 | `ext2_compat.c:e2c_fstatfs`, `tmpfs_compat.c:t_fstatfs` | `fstatfs` handled by ext2 + tmpfs; add fallback for `/proc`, `memfd`, sockets/pipes so `fstatfs` never returns `-ENOSYS` on non-ext2 fds |
| `144` | `sched_setscheduler` | 0 | 1 | 2 | 0 | `linux_compat_proc.c:l_proc_sched_setscheduler` | No-op stub returning 0 (acceptable unless RT audio needed) |
| `145` | `sched_getscheduler` | 0 | 1 | 20 | 0 | `linux_compat_proc.c:l_proc_sched_getscheduler` | Returns `SCHED_OTHER` (0) (acceptable) |
| `157` | `prctl` | 95 | 955 | 1,577 | 78 | `linux_compat_proc.c:l_proc_prctl` | **PARTIAL:** Missing `PR_SET_SECCOMP`, `PR_GET_SECCOMP`, `PR_SET_NO_NEW_PRIVS`, `PR_GET_NO_NEW_PRIVS`, `PR_CAPBSET_READ`, `PR_SET_KEEPCAPS`, `PR_SET_PTRACER`, `PR_SET_SPECULATION_CTRL`/`GET`, `PR_SET_VMA` (see §6.1) |
| `202` | `futex` | 15,426 | 21,181 | 34,659 | 114 | `linux_compat_thr.c:l_thr_futex` | Verify `FUTEX_WAIT_BITSET` / `FUTEX_REQUEUE` / `FUTEX_CMP_REQUEUE` / `FUTEX_CLOCK_REALTIME` under 500+ threads |
| `253` | `inotify_init` | 0 | 2 | 2 | 0 | `linux_compat_fd.c:l_fd_inotify_init` | **Returns `-ENOSYS`!** Must implement real `inotify` (`inotify_init`/`init1`/`add_watch`/`rm_watch` + `FIONREAD` + `epoll`, Gate C2, `@kernel-ipc`) |
| `316` | `renameat2` | 2 | 0 | 0 | 0 | `ext2_compat.c:e2c_renameat2`, `tmpfs_compat.c:t_renameat2` | `renameat2` handled by ext2 + tmpfs (verify `RENAME_NOREPLACE`/`RENAME_EXCHANGE`) |
| `332` | `statx` | 0 | 662 | 158 | 20 | `linux_compat_proc.c:l_proc_statx` | **Returns `-ENOSYS`!** glibc 2.41 calls 662x (`statx`); falls back to `newfstatat` on `-ENOSYS` OR implement cleanly in C1/C2 |
| `334` | `rseq` | 540 | 387 | 625 | 20 | `linux_compat_misc.c:l_misc_rseq` | **Returns `-ENOSYS`!** glibc 2.41 calls 625x (`rseq`); glibc cleanly disables on `-ENOSYS` |

**Plus critical behavioral upgrades on already-wired syscalls (verified by C0 counts):**
- **`epoll_wait` (49,743 calls!) / `epoll_ctl` (2,985 calls):** Must fix `EPOLLET`/`EPOLLONESHOT`/`EPOLLRDHUP` (`linux_compat_timers.c:572`) — Gate C2 (`@kernel-ipc`).
- **`clone` (447 calls):** Currently refuses ALL `CLONE_NEW*` (`linux_compat_thr.c:2080`). Must support `CLONE_NEWUSER|CLONE_NEWPID|CLONE_NEWNET|SIGCHLD`, `CLONE_NEWUSER|SIGCHLD`, `CLONE_NEWPID|SIGCHLD` — Gate C6b (`@kernel-sandbox`).
- **`madvise` (4,134 calls):** `MADV_WIPEONFORK` (7 calls in BoringSSL) is currently a no-op (`linux_compat_mem.c:703`) — Gate C2 (`@kernel-ipc`).
- **`setsockopt` / `getsockopt` + `recvmsg` (39,439 calls!):** Must support real `SO_PASSCRED` (47 calls) + `SO_PEERCRED` + `SCM_CREDENTIALS` + `AF_UNIX` `MSG_PEEK` — Gate C2 (`@kernel-ipc`).

---

## 6. Exact Measured `prctl`, `clone`/`clone3`, `seccomp`, `ioctl`, `sockopt`, `madvise`, and `/proc`+`/sys` Tables

### 6.1 `prctl(2)` Options Observed (Sandboxed Chrome + `apt`)
| `prctl` Option | Chrome Sandboxed | `apt` install/update | HobbyOS Today (`linux_compat_proc.c`) | Required Action |
|---|---:|---:|---|---|
| `PR_SET_NAME` (15) | 544 | 0 | Implemented | OK |
| `PR_GET_NAME` (16) | 500 | 1 | Implemented | OK |
| `PR_SET_VMA` (`0x53564d41`, `PR_SET_VMA_ANON_NAME`) | 299 | 0 | `-EINVAL` | Optional no-op or `-EINVAL` (PartitionAlloc/V8 ignores `-EINVAL`) |
| `PR_SET_SECCOMP` (`SECCOMP_MODE_FILTER`) | 77 | 0 | `-EINVAL` | **REQUIRED (C6c):** Must return **`-EFAULT`** when `arg3 == NULL` (Chrome's feature probe!) and install filter otherwise |
| `PR_GET_SECCOMP` (21) | 0 | 2 | `-EINVAL` | **REQUIRED (C6c):** Return current seccomp mode (0/1/2) |
| `PR_SET_NO_NEW_PRIVS` (38) | 41 | 6 | `-EINVAL` | **REQUIRED (C6a + C3 `apt`):** Set irreversible `cred->no_new_privs = 1` |
| `PR_GET_NO_NEW_PRIVS` (39) | 0 | 1 | `-EINVAL` | **REQUIRED (C6a):** Return `cred->no_new_privs` |
| `PR_GET_SPECULATION_CTRL` (52) / `PR_SET_SPECULATION_CTRL` (53) | 76 | 0 | `-EINVAL` | Return `PR_SPEC_NOT_AFFECTED` (0) or `-ENODEV`/`-EINVAL` safely |
| `PR_SET_PTRACER` (`0x59616d61`) | 7 | 0 | `-EINVAL` | Accept `PR_SET_PTRACER_ANY` (`-1`) as 0 (Crashpad) |
| `PR_CAPBSET_READ` (23) | 30 | 115 | `-EINVAL` | **REQUIRED (C6a + C3 `apt`):** Return 1/0 for valid cap (<= `CAP_LAST_CAP`), `-EINVAL` for invalid cap (Chrome & `apt` probe up to cap 48 to find `CAP_LAST_CAP`!) |
| `PR_SET_KEEPCAPS` (8) / `PR_GET_SECUREBITS` (27) / `PR_CAP_AMBIENT` (47) | 0 | 3 | `-EINVAL` | Implement `PR_SET_KEEPCAPS`/`GET` in C6a (`apt` calls `PR_SET_KEEPCAPS`) |

### 6.2 `seccomp(2)`, `clone`/`clone3`, `unshare`, `chroot`, `capset` Exact Measured Sequences (CRITICAL for `@kernel-sandbox`)
1. **Layer-1 Namespace Sandbox Bring-up (measured verbatim):**
   ```text
   clone(flags=CLONE_NEWUSER|SIGCHLD)                           -> probe unprivileged userns
   clone(flags=CLONE_NEWUSER|CLONE_NEWPID|CLONE_NEWNET|SIGCHLD) -> spawn Layer-1 Zygote
   unshare(CLONE_NEWUSER)                                       -> 2 calls
   write(/proc/self/setgroups, "deny") + write(/proc/self/uid_map, ...) + write(/proc/self/gid_map, ...)
   chroot("/proc/self/fdinfo/")                                 -> CRITICAL! /proc/self/fdinfo/ MUST exist as a readable dir!
   clone(flags=CLONE_NEWPID|SIGCHLD)                            -> 38 calls (per-renderer PID namespaces)
   capset({version=_LINUX_CAPABILITY_VERSION_3, pid=0}, {0,0,0}) -> 43 calls (drop all caps)
   ```
2. **Layer-2 Seccomp-BPF Probe & Filter Install Sequence (measured verbatim — every renderer & utility process):**
   ```text
   prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)                                          = 0
   prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, NULL)                                = -1 EFAULT  <-- MUST return EFAULT, not EINVAL!
   seccomp(SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, NULL)               = -1 EFAULT  <-- MUST return EFAULT (turns TSYNC=Yes in chrome://sandbox!)
   seccomp(SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_SPEC_ALLOW, NULL)          = -1 EFAULT  <-- MUST accept SPEC_ALLOW (bit 3 = 0x8) & return EFAULT!
   seccomp(SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_SPEC_ALLOW, {len=657..661})= 0          <-- Installs actual ~661-insn cBPF filter!
   ```
   - **Note for `@kernel-sandbox`:** `SECCOMP_FILTER_FLAG_SPEC_ALLOW` (`1U << 3 = 8`) is passed on **every single real Chrome filter install** (76 calls)! Accepting `SPEC_ALLOW` and validating flags BEFORE checking `NULL` (`-EFAULT`) is mandatory.
3. **`clone3` flags measured:**
   - Thread creation (`pthread_create`, 262x): `CLONE_VM|CLONE_FS|CLONE_FILES|CLONE_SIGHAND|CLONE_THREAD|CLONE_SYSVSEM|CLONE_SETTLS|CLONE_PARENT_SETTID|CLONE_CHILD_CLEARTID`.
   - `posix_spawn` (2x): `CLONE_VM|CLONE_VFORK|CLONE_CLEAR_SIGHAND`.

### 6.3 `ioctl(2)` Requests Observed
| `ioctl` Request | Target FD | Count (Chrome Sandboxed) | HobbyOS Status & Action |
|---|---|---:|---|
| `FIONREAD` (`0x541B`) | `anon_inode:inotify` (and pipes/sockets) | 3 | Implemented in `l_fd_ioctl` — wire `file_available()` for `inotify` fds (Gate C2) |
| `TCGETS` (`0x5401`) / `TIOCGWINSZ` (`0x5413`) | `/dev/null`, files, pipes | 6 | Already returns `-ENOTTY` cleanly |
| `TIOCGPGRP` (`0x540F`) | `/dev/null`, files | 8 | Returns `-ENOTTY` cleanly |
| `F2FS_IOC_GET_FEATURES` | regular files (SQLite/LevelDB probe) | 24 | Returns `-ENOTTY` cleanly (SQLite probes f2fs) |
| `FS_IOC_FIEMAP` | manpages during `apt` `mandb` trigger | 2500 | Returns `-ENOTTY`/`-EOPNOTSUPP` cleanly (`mandb` falls back) |
| `SIOCGIFNAME` / `SIOCETHTOOL` / `SIOCGIWNAME` / `SIOCGIWESSID` | sockets (Chrome network-type detector) | 10 | Returns `-ENOTTY`/`-EOPNOTSUPP` cleanly (non-fatal) |
| `DMA_BUF_IOCTL_EXPORT_SYNC_FILE` / `UDMABUF_CREATE` | `/dmabuf:`, `/dev/udmabuf` | 4 | Optional/fallback; Gate C7 uses `/dev/dri/renderD128` (`nv_drm.c`) + PRIME/DMA-BUF |

### 6.4 `setsockopt` / `getsockopt` & `madvise` & `fcntl` Observed (Sandboxed Chrome)
- **`setsockopt`/`getsockopt`:** `SO_ERROR` (48), **`SO_PASSCRED` (47 + 2 get — D-Bus/Mojo, Gate C2)**, `TCP_INFO` (31 — consider minimal struct fill or `-ENOPROTOOPT`), `TCP_NODELAY` (29), `SO_KEEPALIVE` (28), `TCP_KEEPIDLE` (28), `TCP_KEEPINTVL` (28), `SO_RCVBUF` (15), `SO_SNDBUF` (9), `IP_MTU_DISCOVER` (9 — QUIC), `IP_RECVTOS` (9 — QUIC), `SO_RCVBUFFORCE` (2), `SO_ATTACH_FILTER` (2 — `libudev`/Netlink socket filter; `-ENOPROTOOPT` or no-op fallback), `SO_REUSEADDR` (1).
- **`madvise`:** `MADV_DONTNEED` (3,042), `MADV_DODUMP` (235), `MADV_DONTDUMP` (17), **`MADV_WIPEONFORK` (7 — BoringSSL CSPRNG, Gate C2!)**, `0xffffffff` probe (7 — expects `-EINVAL`).
- **`fcntl`:** `F_GETFL` (1,758), `F_SETLK` (1,221 — SQLite/LevelDB!), `F_SETFL` (435), `F_SETFD` (75), `F_DUPFD` (47), `F_GETFD` (31), `F_DUPFD_CLOEXEC` (6) — all already wired in HobbyOS!

### 6.5 Essential `/proc`, `/sys`, and `/dev` Paths Measured in Sandboxed Chrome
| Path | Count | HobbyOS Today | Gate / Owner |
|---|---:|---|---|
| `/proc/<pid>/task/<tid>/status` & `/proc/<pid>/status` & `/proc/self/status` | 752 | Missing | **Gate C6 (`@kernel-sandbox`) + C1/C2** (`Uid:`, `Gid:`, `Groups:`, `CapEff:`, `CapPrm:`, `NoNewPrivs:`, `Seccomp:`, `NSpid:`, `TracerPid:`, `Threads:`) |
| `/proc/<pid>/stat` & `/proc/self/stat` & `/proc/<pid>/statm` | 222 | Missing | Gate C1/C2 (`@kernel-ipc`) |
| `/proc/self/fd/<n>`, `/proc/self/fd`, `/proc/self/maps`, `/proc/self/exe`, `/proc/self` | 277 | Implemented (`fs.c`) | Verify `/proc/<pid>/exe` (6 calls) |
| `/proc/<pid>/task` | 42 | Missing | Gate C1/C2 (thread count enumeration) |
| `/proc/self/cmdline` | 31 | Missing | Gate C1/C2 |
| `/proc/stat` & `/proc/meminfo` & `/proc/filesystems` | 24 | Missing | Gate C1/C2 (`@kernel-ipc` — Chrome sizes V8/renderers from `meminfo` + CPU count) |
| `/proc/self/uid_map`, `/proc/self/gid_map`, `/proc/self/setgroups` | 9 | Missing | **Gate C6b (`@kernel-sandbox`)** |
| `/proc/self/fdinfo/` | 1 | Missing | **Gate C6b (`@kernel-sandbox`) — `chroot("/proc/self/fdinfo/")` target!** |
| `/proc/sys/fs/inotify/max_user_watches` | 4 | Missing | Gate C2 (`@kernel-ipc`, return e.g. `65536`) |
| `/proc/sys/kernel/yama/ptrace_scope` | 1 | Missing | Gate C6 (`0` or `1`) |
| `/sys/dev/char/226:0` -> `/sys/devices/pci.../drm/card0/device/{vendor,device,subsystem_vendor,subsystem_device,uevent}` | 150 | Missing | **Gate C7 (GPU PCI ID discovery by Chrome GPU process!)** |
| `/sys/devices/system/cpu/{online,possible,present}` | 25 | Partially wired (`fs.c:828`) | Verify `online`/`possible`/`present` return `0-(N-1)` |
| `/dev/urandom`, `/dev/null`, `/dev/dri/card0`, `/dev/fd/<n>`, `/dev/shm` | 52 | All except `/dev/shm` tmpfs | Mount `/dev/shm` tmpfs (Gate C1/C2) |

---

## 7. Raw Artifacts & Reproducibility
All raw traces, CDP captures, ELF JSON audits, and scripts are preserved at:
- Local Mac: `/tmp/chrome-c0/chrome-evidence-x64.md`, `/tmp/chrome-c0/hobbyos_wired_syscalls.json`, `/tmp/chrome-c0/cdp_drive.py`, `/tmp/chrome-c0/remote/*`
- Proxmox VM 220 (`sarah@192.168.0.60`): `~/chrome-c0/traces/*`, `~/chrome-c0/cdp_sandboxed/*`, `~/chrome-c0/elf_audit_{amd64,arm64}.json`, `~/chrome-c0/chrome-evidence-x64.md`
