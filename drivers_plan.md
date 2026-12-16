# HobbyOS User-Mode Linux Driver Service Plan (`drivers_plan.md`)

**Status:** Draft plan (no code modified yet).  
**Scope:** User-mode Linux driver runtime for wired Ethernet, USB host/class devices, and Wi-Fi adapters on real hardware, while keeping display/GPU drivers (`src/kernel/nv/`, framebuffer/DRM) custom and in-kernel.  
**Hardware Progression:** QEMU emulated devices → Proxmox (`192.168.10.174`) IOMMU + PCIe passthrough → dedicated bare-metal x86_64 test machine (with clean arch abstractions preserved for future ARM64 SMMUv3/GICv3 ITS parity).

---

## High-Level Plan Summary

### 1. Goal & Core Strategy
To run HobbyOS reliably on real hardware without hand-writing dozens of complex NIC, USB, and Wi-Fi drivers from scratch, we will build an **isolated user-mode Linux driver framework** (modeled after Genode's `dde_linux` and Linux Kernel Library / LKL):

- **Pin a single LTS Linux kernel tree (e.g., 6.12 LTS)** and compile Linux's real driver subsystems (`net/core`, `usbcore`, `xhci-hcd`, `mac80211`/`cfg80211`, `crypto`, `slub`, `workqueue`) as user-space services on HobbyOS, replacing only the bottom ~50–80 architecture/hardware primitives.
- **Why not load arbitrary prebuilt distro `.ko` binaries?** Linux has no stable internal kernel ABI (`sk_buff`, `net_device`, `urb`, `CONFIG_*`, per-CPU offsets, and inline helpers change across builds), and Wi-Fi/USB drivers depend deeply on large in-kernel subsystems. Pinning one LTS tree gives 100% ABI match while still allowing dynamic `ET_REL` `.ko` loading for modules built against that pinned tree.
- **Process-level sandboxing & GPLv2 boundary:** Each driver class (`netdrv`, `usbdrv`, `wifidrv`) runs in its own unprivileged user-space process. Hardware DMA is strictly confined by the kernel's IOMMU (`iommu_vtd.c`), and HobbyOS's kernel remains clean of GPLv2 driver code.
- **Display stays in-kernel:** Kernel GPU/display drivers (`src/kernel/nv/`, `virtio_gpu*`, framebuffer) claim their devices first through a unified kernel PCI registry; only unclaimed devices are exposed to user-mode driver services.

### 2. Target Architecture

```text
  [ HobbyOS Apps / IceWM / XHOBBY.BIN / wpa_supplicant ]
                          │
       ┌──────────────────┴──────────────────────┐
       ▼  (Standard sockets, evdev, VFS/blkdev)  ▼
┌──────────────────────────────────────────────────────────┐
│                     HobbyOS Kernel                       │
│  [net.c + tap]  [evdev.c + uinput]  [blkdev.c + ublk]    │
│  [In-Kernel Display/GPU]  [Unified PCI/ECAM Registry]    │
│  [Mini-VFIO Device API] [4KB IOMMU Domains] [MSI/MSI-X]  │
└───────────▲──────────────────────────────────┬───────────┘
  Frames /  │ Input / Blocks       BAR mmap /  │ IOVA / IRQ fd
┌───────────┴──────────────────────────────────▼───────────┐
│   Isolated User-Mode Driver Services (DDE-Linux / LKL)   │
│  [netdrv]  [usbdrv]  [wifidrv]  (+ pinned .ko loader)    │
│  [Linux Core Subsystems] + [HobbyOS Userland Glue Layer] │
└──────────────────────────────────────────────────────────┘
```

### 3. Phased Roadmap

| Phase | Milestone | Complexity | Primary Test Environment | Exit Gate |
| :--- | :--- | :--- | :--- | :--- |
| **Phase 0** | Kernel platform prerequisites (ACPI RSDP, PCI/ECAM registry, MSI/MSI-X, 4 KB VT-d IOMMU) | Medium | QEMU `q35` + `intel-iommu` | Unit tests pass; 4 KB per-device VT-d domains & MSI-X verified |
| **Phase 1** | Kernel mini-VFIO device API + OS bridges (`tap`, `uinput`, `ublk`) | Medium | QEMU `q35` + host/unit tests | Negative security tests pass; `SIGKILL` triggers FLR + IOMMU teardown |
| **Phase 2** | User-mode Linux driver runtime (DDE/LKL glue, `.ko` loader, supervisor) | Medium–High | Host mocks + QEMU | Runtime boots in user space and binds a mock/emulated PCI driver |
| **Phase 3** | Wired Ethernet (`e1000e`, `igb`/`igc`, `r8169`) | Medium–High | QEMU → Proxmox PCIe passthrough | DHCP + TCP/TLS + crash-restart pass on real passed-through Intel NIC |
| **Phase 4** | USB Host & Classes (`xhci-hcd`, `usbhid`, `usb-storage`, `usbnet`) | High | QEMU → Proxmox PCIe xHCI passthrough | Real physical USB keyboard, mouse, hub, flash drive, and USB NIC work |
| **Phase 5** | Wi-Fi (`iwlwifi` + `mac80211`/`cfg80211` + `wpa_supplicant`) | Very High | Proxmox Intel AX200/AX210 passthrough | WPA2/WPA3 connect, DHCP, TLS browsing, reconnect & crash recovery |
| **Phase 6** | Dedicated bare-metal real-hardware bring-up | Medium–High | Dedicated Intel x86_64 test box | `hobbyos-usb.img` boots bare metal with wired NIC, Wi-Fi, and USB live |

### 4. Hardware & Validation Approach
1. **QEMU first (0 hardware cost, fastest loop):** Emulates `e1000e`, `igb` (MSI-X), `qemu-xhci`, `usb-kbd`/`usb-mouse`/`usb-storage`/`usb-net`, and `intel-iommu` — validates ~85–90% of the entire design automatically.
2. **Proxmox (`192.168.10.174`) IOMMU + PCIe passthrough next (covers ~90–95%):** Pass through a dedicated Intel PCIe NIC, an Intel AX200/AX210 Wi-Fi card, and a **dedicated PCIe USB 3.x xHCI controller card** (which exposes *any* real physical USB device plugged into it directly to HobbyOS) alongside nested `intel-iommu`, keeping `qm terminal`, GDB, and instant SSH resets.
3. **Dedicated bare-metal box last (closes the final 5–10%):** Catches real UEFI/ACPI quirks (multi-DRHD, RMRR, MCFG), non-coherent VT-d page-table walks (`ECAP.C == 0`), real TSC/HPET/APIC timing without KVM paravirt, and xHCI BIOS handoff (`USBLEGSUP`).

---

## Detailed Task Breakdown

### Phase 0: Kernel Platform Prerequisites

> Goal: Give the HobbyOS kernel the bus, interrupt, and IOMMU foundation required to safely hand real PCIe devices to unprivileged user-space processes without weakening memory protection.

- [ ] **D0.1 — Reliable Boot-Time ACPI RSDP Discovery (UEFI + Legacy Fallback)**
  - **Context:** `src/kernel/arch/x64/boot.s` currently uses Multiboot1 (`0x1BADB002`), and `src/kernel/iommu_vtd.c` only scans the legacy BIOS ROM range (`0xE0000–0xFFFFF`), which often fails to locate ACPI tables on pure UEFI bare metal.
  - **Files:** `src/kernel/arch/x64/boot.s`, `src/kernel/main.c`, `src/kernel/iommu_vtd.c`, new `src/kernel/acpi.c` / `src/include/acpi.h`.
  - **Work:**
    - Add Multiboot2 (or native Limine RSDP request) handoff so UEFI passes the RSDP physical address cleanly to the kernel, retaining the BIOS scan only as a fallback.
    - Extract shared ACPI table lookup (`acpi_find_table("DMAR")`, `"MCFG"`, `"MADT"`, `"HPET"`) out of `iommu_vtd.c` into a reusable `acpi.c`.
  - **Validation:** Kernel logs valid RSDP, MADT, MCFG, and DMAR physical addresses under OVMF UEFI boot in QEMU (`make unit_tests`).

- [ ] **D0.2 — Unified Kernel PCI/PCIe Bus Registry, ECAM, and FLR**
  - **Context:** PCI config scanning (`0xCF8/0xCFC`) is currently duplicated across `src/kernel/nv/nv_pci.c`, `src/kernel/xhci.c`, `src/kernel/ahci.c`, and `src/kernel/virtio_*.c`. Modern NICs/Wi-Fi cards require PCIe extended configuration space (offsets `0x100–0xFFF`) via ECAM.
  - **Files:** New `src/kernel/pci.c` / `src/include/pci.h`; refactor consumers in `nv_pci.c`, `xhci.c`, `ahci.c`, `virtio_*.c`.
  - **Work:**
    - Parse ACPI `MCFG` to map PCIe ECAM regions (falling back to `0xCF8/0xCFC` for legacy offsets `0x00–0xFF`).
    - Enumerate all PCI buses/devices/functions once at boot into a central table tracking BDF, VID/DID, class/subclass, BAR bases/sizes/flags, capabilities, and **owner** (`NONE`, `KERNEL_IN_TREE`, `USER_VFIO`).
    - Implement PCIe **Function Level Reset (FLR)** (`PCI_CAP_ID_PCIE` + Device Control initiate FLR + 100 ms settle) and D0 power-state transition helpers.
    - Migrate in-kernel drivers (`nv/`, `ahci`, `xhci`, `virtio_*`) to claim devices from the registry so user mode can never touch kernel-owned display or boot devices.
  - **Validation:** Host/unit tests verify BAR decoding, ownership conflict rejection, and QEMU boot enumerates all devices identically with zero regressions across `make unit_tests` and `make test`.

- [ ] **D0.3 — Generic Kernel MSI & MSI-X Interrupt Allocator**
  - **Context:** `nv_pci.c` currently hardcodes legacy single-vector MSI (`0xFEE00000`). Modern NICs (`igb`/`igc`), xHCI controllers, and Wi-Fi (`iwlwifi`) require multi-vector **MSI-X**.
  - **Files:** `src/kernel/arch/x64/gic.c`, `src/kernel/arch/x64/trap.c`, `src/include/gic.h`, `src/kernel/pci.c`.
  - **Work:**
    - Implement a dynamic x86_64 IDT/LAPIC vector allocator (reserving a range of vectors for PCI MSI/MSI-X, respecting both xAPIC and x2APIC destination IDs).
    - Implement PCI MSI and MSI-X capability parsing, BAR-backed MSI-X table mapping, per-vector mask/unmask, and handler registration `(vector -> callback(ctx))`.
    - Design the IRQ allocation interface arch-neutrally so ARM64 can later back it with GICv3 ITS.
  - **Validation:** Kernel unit test exercises MSI-X allocation/masking/teardown against QEMU `-device igb` or `-device qemu-xhci` and confirms interrupt delivery and clean release.

- [ ] **D0.4 — Harden Intel VT-d IOMMU (`iommu_vtd.c`) for 4 KB User-Space DMA Isolation**
  - **Context:** `src/kernel/iommu_vtd.c` currently handles a single DRHD with static 2 MB huge-page tables, which is too coarse for Linux's 4 KB scatter-gather DMA API and insufficient for multi-DRHD real motherboards.
  - **Files:** `src/kernel/iommu_vtd.c`, `src/include/iommu_vtd.h`, new arch-neutral wrapper `src/include/iommu.h`.
  - **Work:**
    - Parse **all** DRHD units from `DMAR` (matching PCI bus/devfn scope) and parse **RMRR** entries (identity-mapping required reserved ranges).
    - Upgrade page tables to dynamic frame-backed (`frame.c`) **4 KB** 3-level/4-level tables supporting per-device IOMMU domains (`iommu_domain_create/destroy`, `iommu_attach_device`, `iommu_map_4k`, `iommu_unmap_4k`).
    - Respect `ECAP.C` (Page-Walk Coherency): issue `clflush` + `mfence` on modified root/context/page-table cache lines whenever `ECAP.C == 0`.
    - Add DMAR fault register (`FSTS`/`FRCD`) logging/handler so blocked illegal DMA writes are immediately visible in diagnostics.
    - Expose an arch-neutral `iommu_ops` interface so AMD-Vi (`IVRS`) and ARM64 SMMUv3 can plug in cleanly later.
  - **Validation:** Unit tests verify 4 KB map/unmap/IOTLB invalidation, multi-domain isolation, and DMAR fault reporting under QEMU `-machine q35 -device intel-iommu,intremap=on,caching-mode=on`.

---

### Phase 1: Kernel Mini-VFIO Interface & OS Device Bridges

> Goal: Provide the minimal, sandboxed kernel ABI allowing user space to drive PCI devices and inject network, input, and block traffic back into HobbyOS subsystems.

- [ ] **D1.1 — Mini-VFIO Kernel Subsystem (`/dev/hbpci` / `SYS_PCI_*` or `ioctl` API)**
  - **Files:** New `src/kernel/vfio_lite.c` / `src/include/vfio_lite.h`, `src/kernel/vfs.c`, `src/include/syscall.h`, `src/kernel/process.c` (cleanup hook on process exit).
  - **Work:**
    - Expose unclaimed PCI devices as controllable handles (e.g., `/dev/hbpci/0000:00:04.0` or ioctl-driven control fd) restricted to privileged driver services.
    - Operations per claimed device handle:
      1. `CLAIM` / `RELEASE`: atomically claims PCI device, creates a dedicated IOMMU domain, and executes FLR before handing control to user space.
      2. `GET_INFO`: returns VID/DID, class, BAR descriptors, IRQ capabilities.
      3. `CFG_READ` / `CFG_WRITE`: scoped config-space access; kernel rejects writes to BAR base addresses and enforces bus-master enable only when IOMMU domain is active.
      4. `BAR_MMAP`: maps ONLY the claimed device's BAR pages into the caller's address space with Uncacheable/Device attributes (never Cacheable RAM).
      5. `DMA_ALLOC_MAP` / `DMA_UNMAP`: allocates pinned physical frames (or pins user `memfd` pages), maps them into the device's IOMMU domain at a safe IOVA, and returns `(user_va, iova)`.
      6. `IRQ_ALLOC` / `IRQ_BIND_FD`: allocates MSI/MSI-X vectors and returns a `poll()`/`read()`-able IRQ fd that wakes user space on each interrupt (with safe masking/re-arming).
    - **Mandatory Process-Exit Teardown:** On fd close or unexpected process crash (`SIGKILL`/fault), the kernel automatically disables PCI bus-mastering, runs FLR, unmasks/frees MSI-X vectors, tears down the IOMMU domain, and releases pinned DMA frames.
  - **Validation:** Integration test claims an emulated QEMU PCI device, maps BAR0, allocates a 4 KB DMA buffer, receives an IRQ wakeup, and verifies clean teardown on close.

- [ ] **D1.2 — Mini-VFIO Security & Fault-Injection Test Suite**
  - **Files:** New `src/kernel/vfio_lite_test.c`, `src/user/vfio_sec_test.c`.
  - **Work:**
    - Negative tests: attempt to claim an already-claimed kernel device (e.g., GPU/boot disk), map out-of-bounds BAR offsets, write forbidden config registers, or supply invalid/unowned pointers to `DMA_MAP`.
    - DMA isolation test: configure a test device to DMA to an unmapped IOVA and verify VT-d blocks it and logs a fault without corrupting kernel memory.
    - Crash test: `SIGKILL` a process actively holding BAR mappings, DMA buffers, and MSI-X vectors; confirm zero leaked frames, clean FLR, and immediate re-claim by a new process.
  - **Validation:** All tests pass within HobbyOS's 30 s test budget (`make unit_tests`, `make test`).

- [ ] **D1.3 — Kernel `netdev` Abstraction & User-Space `tap` / Ring-Buffer NIC Bridge**
  - **Context:** `src/kernel/net.c` currently calls `virtio_net_send()`, `virtio_net_get_mac()`, `virtio_net_tx_free()`, and `virtio_net_poll_rx()` directly.
  - **Files:** `src/kernel/net.c`, `src/include/net.h`, `src/kernel/virtio_net.c`, new `src/kernel/net_tap.c`.
  - **Work:**
    - Introduce `struct netdev` + `struct netdev_ops` (`tx`, `get_mac`, `tx_free`, `poll_rx`, `link_state`) in `net.c`; support multiple interfaces with clean default-route selection.
    - Refactor `virtio_net.c` to register as a `netdev` backend with zero behavioral change.
    - Add a user-space NIC bridge (`/dev/hbtap` backed by a lockless shared-memory TX/RX frame ring + `poll()` wakeup) allowing a user-mode driver daemon to register/unregister a `netdev`, set MAC/MTU/link status, inject RX Ethernet frames into `net_rx_packet()`, and drain TX frames.
    - Automatically mark link down and detach the `netdev` if the owning daemon exits.
  - **Validation:** Host/QEMU loopback test injects synthetic ARP/ICMP/DHCP/TCP frames through `/dev/hbtap` and verifies end-to-end HobbyOS socket connectivity; existing `make test` (`net_test`, `net_ipv6_test`, `dns_test`) stays green.

- [ ] **D1.4 — User-Space Input Injection Bridge (`/dev/uinput`)**
  - **Files:** `src/kernel/evdev.c`, `src/kernel/input_node.c`, `src/include/evdev.h`.
  - **Work:**
    - Generalize the existing `evdev` ring (beyond `SYS_EVDEV_PUSH`) to expose a `/dev/uinput` device node supporting virtual keyboard, relative/absolute mouse, and gamepad registration and `struct input_event` injection.
    - Ensure injected events flow seamlessly to `XHOBBY.BIN` / IceWM and Linux-ABI `/dev/input/event*` readers, with automatic device removal on fd close.
  - **Validation:** Integration test injects keyboard + mouse events via `/dev/uinput` and verifies delivery to an X11/evdev consumer.

- [ ] **D1.5 — User-Space Block Device Bridge (`ublk`)**
  - **Files:** `src/kernel/blkdev.c`, `src/include/blkdev.h`, new `src/kernel/blk_ublk.c`.
  - **Work:**
    - Implement a shared-memory request/completion ring device (`/dev/hbublk`) that registers a dynamic `blkdev` instance (sector size, sector count, read/write/flush callbacks forwarding to the user-space daemon).
    - Ensure clean unplug/I/O-error completion (no hung kernel threads!) if the daemon crashes mid-request.
  - **Validation:** Integration test creates a RAM-backed user-space block device via `/dev/hbublk`, probes partitions via `part.c`, mounts a FAT16/ext2 filesystem, reads/writes files, and tests mid-I/O daemon kill recovery.

---

### Phase 2: User-Mode Linux Driver Runtime (DDE-Linux / LKL Core)

> Goal: Stand up the reusable user-space runtime that compiles real Linux driver subsystems against HobbyOS's POSIX/Linux userland and Phase 1 mini-VFIO.

- [ ] **D2.1 — Pin LTS Linux Kernel Tree & Build Pipeline**
  - **Files:** New `third_party/linux-dde/` (pinned tarball + SHA256 checksum + minimal patch set), build scripts under `tools/dde/`, `Makefile` integration.
  - **Work:**
    - Select and pin an LTS Linux kernel version (e.g., 6.12.x LTS) with verified checksums matching HobbyOS's `third_party/` conventions.
    - Configure a minimal `arch/hobbyos` (or LKL-derived) Kbuild/Clang build target that compiles selected Linux core directories (`kernel/workqueue.c`, `mm/slub.c`, `lib/`, `drivers/base/`, `drivers/pci/`, etc.) into static archives linkable into HobbyOS user-space binaries.
    - Keep all GPLv2-derived objects strictly inside `third_party/linux-dde/` and standalone user-space driver binaries, never linked into `hobbyos.elf`.
  - **Validation:** `make dde-core` reproducibly builds the core runtime archive with Clang/LLD for x86_64 (and compiles cleanly for ARM64 headers/stub target).

- [ ] **D2.2 — DDE/LKL User-Space OS Glue Layer**
  - **Files:** New `src/user/drv_runtime/` (`dde_sched.c`, `dde_time.c`, `dde_mem.c`, `dde_fw.c`, `dde_log.c`).
  - **Work:**
    - Implement Linux core host hooks using HobbyOS's existing userland primitives (`SYS_THREAD_CREATE`, `SYS_FUTEX`, `SYS_MMAP`, `SYS_GETTIME`, `SYS_POLL`):
      - Threading & synchronization: `kthread_run`, `spinlock_t`, `mutex`, `semaphore`, `completion`, `wait_queue`, `rcu` (userspace/QSBR or LKL cooperative+preemptive thread model), `workqueue`.
      - Time: `jiffies`, `ktime_get`, `hrtimer`, `msleep`, `udelay`/`ndelay`, `timer_list`.
      - Memory: page allocator & `kmalloc`/`vmalloc` backed by `mmap`.
      - Firmware loader: `request_firmware()` reading from `/lib/firmware/<path>` on HobbyOS's root filesystem.
      - Logging: route `printk` / `dev_info` / `dev_err` to a structured driver log / syslog sink.
  - **Validation:** Host/QEMU self-test binary exercises workqueues, timers, `kmalloc`/slab stress, RCU grace periods, and `request_firmware()` with zero leaks or deadlocks.

- [ ] **D2.3 — Linux PCI, DMA, and IRQ/Softirq Hardware Glue**
  - **Files:** `src/user/drv_runtime/` (`dde_pci.c`, `dde_dma.c`, `dde_irq.c`).
  - **Work:**
    - Bridge Linux PCI APIs (`pci_register_driver`, `pci_enable_device`, `pci_iomap`, `pci_read/write_config_*`, `pci_set_master`, `pci_alloc_irq_vectors`) to Phase 1 mini-VFIO.
    - Bridge Linux DMA APIs (`dma_alloc_coherent`, `dma_map_single`, `dma_map_sg`, `dma_sync_*`) to mini-VFIO's IOMMU-backed DMA allocator (with an internal IOVA slab/pool to avoid per-packet syscalls on fast paths!).
    - Implement a dedicated high-priority IRQ dispatch loop (`poll()` on mini-VFIO IRQ fds → run Linux `request_irq` hardirq handler → wake threaded IRQ / softirq / NAPI workers) while honoring `local_irq_save`/`in_interrupt()` semantics.
  - **Validation:** Mock-VFIO host test verifies DMA pool reuse, scatter-gather mapping, and IRQ/softirq ordering without deadlocks.

- [ ] **D2.4 — Modular `.ko` Loader (`ET_REL` Relocator & `modules.alias` Matcher)**
  - **Files:** `src/user/drv_runtime/ko_loader.c`, `src/user/drv_runtime/ksymtab.c`.
  - **Work:**
    - Implement an `ET_REL` ELF loader for `.ko` modules built against the pinned LTS tree:
      - Allocate `.text` (`RX`), `.rodata` (`R`), `.data`/`.bss` (`RW`), `.init.text`.
      - Apply `R_X86_64_*` (and `R_AARCH64_*`) relocations against the daemon's exported `ksymtab` (plus intra-module section symbols).
      - Verify `vermagic` matches the pinned runtime build before executing `init_module`.
      - Parse `modules.alias` to match PCI `vXXXXdXXXX` / USB `vXXXXpXXXX` IDs to `.ko` files on disk (`/lib/modules/<ver>/`).
  - **Validation:** Host & QEMU tests dynamically load a trivial test `.ko` module, verify symbol resolution, reject a mismatched `vermagic` `.ko`, and cleanly run `exit_module`.

- [ ] **D2.5 — Driver Supervisor Daemon (`drvsupervised`)**
  - **Files:** New `src/user/drv_supervisor/drvsupervised.c`.
  - **Work:**
    - At boot (and on hotplug), enumerate unclaimed PCI devices from `/dev/hbpci/`, match device class/VID:PID against configured driver profiles (`netdrv`, `usbdrv`, `wifidrv` + `.ko` name), and spawn an isolated worker process per controller.
    - Monitor worker processes via `waitpid`; implement bounded crash-restart with backoff (relying on kernel mini-VFIO FLR cleanup between attempts).
  - **Validation:** QEMU test kills a managed driver worker and verifies `drvsupervised` restarts it cleanly and restores device functionality within 2 seconds.

---

### Phase 3: Milestone 1 — Wired Ethernet Drivers (QEMU → Real NIC Passthrough)

> Goal: Prove the entire end-to-end architecture on real wired NICs first, where the Linux subsystem surface is smallest and easiest to debug.

- [ ] **D3.1 — Build `netdrv` Daemon (`net/core` + NAPI → HobbyOS `tap` Ring)**
  - **Files:** `src/user/netdrv/netdrv.c`, `tools/dde/build_netdrv.sh`.
  - **Work:**
    - Compile Linux `net/core` (`sk_buff`, `net_device`, `napi`, `phylink`/`phy`/`mdio`, `ethtool` core) plus initial wired drivers (`e1000e`, `igb`, `igc`, `r8169`) as linked drivers or pinned `.ko` modules.
    - Bridge Linux `netif_receive_skb`/`napi_gro_receive` → HobbyOS `/dev/hbtap` RX ring and `/dev/hbtap` TX ring → `netdev_ops->ndo_start_xmit`.
    - Propagate link-up/link-down carrier notifications and MAC address to `net.c`.
  - **Validation:** `netdrv` compiles cleanly and initializes with zero unresolved Linux symbols.

- [ ] **D3.2 — QEMU Emulated NIC Gate (`e1000e` & MSI-X `igb`)**
  - **Files:** New `tools/drivers/run_netdrv_qemu_test.py`, `Makefile` target (`make netdrv_test`).
  - **Work:**
    - Boot HobbyOS in QEMU `q35` + `intel-iommu` with `-device e1000e` (no `virtio-net`), and separately with `-device igb` (multi-vector MSI-X).
    - Verify: PCI claim → VT-d DMA setup → link up → DHCP lease → DNS lookup → HTTP/TLS transfer → `SIGKILL netdrv` mid-transfer → automatic FLR + restart → transfer resumes.
  - **Validation:** Automated test passes deterministically in < 30 s.

- [ ] **D3.3 — Proxmox Real NIC Passthrough Gate (`192.168.10.174`)**
  - **Hardware:** Dedicated PCIe Intel NIC (e.g., Intel I225/I226 or I350 — NOT Proxmox's `vmbr0` NIC) passed through via `hostpci` to a HobbyOS `q35` VM with nested `intel-iommu`.
  - **Work:**
    - Validate real PHY negotiation, real MSI-X interrupts, sustained TCP/NFS throughput, WebKit browsing, and repeated `qm stop` / `qm start` FLR stability.
    - Measure packet latency and IRQ wakeup overhead; tune batching/NAPI budget if needed.
  - **Validation:** Sustained 10+ minute transfer + 5 consecutive cold VM restarts with zero hangs, DMAR faults, or dropped links.

---

### Phase 4: Milestone 2 — USB Host & Device Classes (QEMU → Real xHCI Passthrough)

> Goal: Unlock broad real-world peripheral support (keyboards, mice, hubs, flash drives, USB Ethernet, audio) by running Linux's `xhci-hcd` + `usbcore` in an isolated `usbdrv` daemon.

- [ ] **D4.1 — Build `usbdrv` Daemon (`usbcore` + `xhci-hcd`) & Boot-Controller Ownership Policy**
  - **Files:** `src/user/usbdrv/usbdrv.c`, `tools/dde/build_usbdrv.sh`, `src/kernel/xhci.c`.
  - **Work:**
    - Compile Linux `drivers/usb/core/` and `drivers/usb/host/xhci*` into `usbdrv`.
    - Define clean controller ownership with in-kernel `src/kernel/xhci.c`:
      - Option A: Kernel `xhci.c` only binds when booting from USB (or can be disabled via boot flag `kernel.xhci=0` when booting from AHCI/NVMe/virtio-blk).
      - Option B: Implement explicit kernel-to-user xHCI handoff once rootfs is mounted or pivoted to RAM.
  - **Validation:** `usbdrv` probes QEMU `qemu-xhci`, enumerates root hubs, and handles port connect/disconnect events cleanly.

- [ ] **D4.2 — Wire USB Class Drivers to HobbyOS Bridges**
  - **Files:** `src/user/usbdrv/` (`usb_hid_bridge.c`, `usb_blk_bridge.c`, `usb_net_bridge.c`, optional `usb_snd_bridge.c`).
  - **Work:**
    - **HID (`usbhid` + `hid-generic`):** translate Linux input events to HobbyOS `/dev/uinput` (keyboards, mice, scroll wheels, gamepads).
    - **Mass Storage (`usb-storage` / `uas` + minimal SCSI midlayer):** expose LUNs through `/dev/hbublk` → `blkdev.c`.
    - **USB Ethernet (`usbnet`, `cdc_ether`, `r8152`, `ax88179_178a`):** bridge through `/dev/hbtap` → `net.c`.
    - *(Stretch)* **USB Audio (`snd-usb-audio`):** bridge PCM playback to `src/kernel/linux_snd.c`.
  - **Validation:** Each class driver loads cleanly (or via `.ko` match on USB VID:PID) and attaches/detaches on hotplug without leaking descriptors.

- [ ] **D4.3 — QEMU Emulated USB Gate**
  - **Files:** New `tools/drivers/run_usbdrv_qemu_test.py`, `Makefile` target (`make usbdrv_test`).
  - **Work:**
    - Attach `-device qemu-xhci` with `usb-kbd`, `usb-mouse`, `usb-storage`, and `usb-net`.
    - Verify keyboard/mouse input reaches IceWM/evdev, USB disk mounts and passes read/write checksums, USB NIC passes DHCP/ping, and QMP `device_del` / `device_add` hotplug + `SIGKILL usbdrv` restart recover cleanly.
  - **Validation:** Automated test passes deterministically in < 30 s.

- [ ] **D4.4 — Proxmox Real PCIe xHCI Controller Passthrough Gate (`192.168.10.174`)**
  - **Hardware:** Dedicated PCIe USB 3.x xHCI card (e.g., Renesas/ASMedia) passed through to the HobbyOS VM on Proxmox with nested `intel-iommu`.
  - **Work:**
    - Plug real physical USB devices into the card: USB hub, USB keyboard + mouse, USB 3.0 flash drive, and a USB Ethernet dongle.
    - Test real electrical hotplug/unplug, multi-tier hub enumeration, and large file copies.
  - **Validation:** All plugged physical devices enumerate, survive hot-unplug/re-plug, and work smoothly in the IceWM desktop.

---

### Phase 5: Milestone 3 — Wi-Fi Drivers (`iwlwifi` / `mt7921` / `rtw89`)

> Goal: Tackle modern Wi-Fi using Linux's real `mac80211`/`cfg80211` stack and standard `wpa_supplicant`, keeping all Wi-Fi complexity out of the HobbyOS kernel.

- [ ] **D5.1 — Build `wifidrv` Daemon (`cfg80211` + `mac80211` + Crypto + Firmware)**
  - **Files:** `src/user/wifidrv/wifidrv.c`, `tools/dde/build_wifidrv.sh`.
  - **Work:**
    - Compile Linux `net/wireless/` (`cfg80211`), `net/mac80211/`, required `crypto/` algorithms (`aes`, `ccm`, `gcm`, `cmac`, `sha256`, `arc4`), regulatory DB support, and `iwlwifi` (starting with Intel AX200/AX210 as the primary target; `mt7921`/`rtw89` as follow-ons).
    - Package required `/lib/firmware/iwlwifi-*.ucode` and `regulatory.db` assets onto the HobbyOS root filesystem.
    - Bridge the decrypted 802.3 data plane to HobbyOS `/dev/hbtap` → `net.c`.
  - **Validation:** `wifidrv` links cleanly, loads firmware files from HobbyOS ext2/FAT via `request_firmware()`, and registers `wlan0` on a mock/passed-through device.

- [ ] **D5.2 — `nl80211` Control Plane & `wpa_supplicant` / `iw` Integration**
  - **Files:** `src/user/wifidrv/nl80211_bridge.c`, `src/kernel/linux_compat_netlink.c` (if kernel-proxied) or `AF_UNIX` transport, `third_party/wpa_supplicant/`, minimal `src/user/wifi.c` CLI/tray helper.
  - **Work:**
    - Expose Linux Generic Netlink (`nl80211`) from `wifidrv` to user-space Wi-Fi tools (either via an `AF_UNIX` netlink proxy or forwarding through HobbyOS's `linux_compat_netlink.c`).
    - Cross-compile or run Linux-ABI `wpa_supplicant` and `iw` against HobbyOS's Linux compat layer so WPA2/WPA3-SAE authentication runs unmodified in user space.
    - Add a small HobbyOS `wifi` CLI (`wifi scan`, `wifi connect <ssid> <psk>`, `wifi status`) driving `wpa_supplicant`'s control socket.
  - **Validation:** `iw list` / `wifi scan` queries capabilities cleanly over `nl80211` without stalls.

- [ ] **D5.3 — Proxmox Real Wi-Fi Passthrough Gate (`192.168.10.174`)**
  - **Hardware:** Intel AX200 or AX210 Wi-Fi card (via M.2-to-PCIe adapter) passed through to the HobbyOS VM with nested `intel-iommu`.
  - **Work:**
    - Firmware upload (`iwlwifi` MSI-X handshake) → scan local APs → WPA2/WPA3 association → DHCP over `/dev/hbtap` → TLS fetch / WebKit page load → disconnect/reconnect → `SIGKILL wifidrv` + restart + re-associate.
  - **Validation:** Stable Wi-Fi session over 15+ minutes of traffic plus clean crash-restart recovery.

---

### Phase 6: Bare-Metal Real-Hardware Bring-Up (Closing the Final 5–10%)

> Goal: Boot HobbyOS directly outside QEMU/Proxmox on a physical x86_64 machine and fix the platform/firmware edge cases that virtualization hides.

- [ ] **D6.1 — Provision Dedicated Bare-Metal Test Machine**
  - **Recommended Spec:** Inexpensive used x86_64 Intel desktop or mini-PC (e.g., ThinkCentre Tiny / OptiPlex Micro / Intel desktop) featuring:
    - Intel VT-d enabled in BIOS/UEFI,
    - Intel wired NIC + Intel AX200/AX210 Wi-Fi + USB 3.x ports,
    - **Physical serial COM port or Intel AMT Serial-over-LAN (SOL)** for early kernel logs (plus an optional smart plug / PiKVM for remote rebooting).

- [ ] **D6.2 — Bare-Metal Platform Hardening**
  - **Files:** `src/kernel/arch/x64/gic.c`, `src/kernel/arch/x64/timer.c`, `src/kernel/iommu_vtd.c`, `src/kernel/pci.c`, `src/kernel/xhci.c`, `src/kernel/kconsole.c`.
  - **Work:**
    - **Timers & APIC without KVM:** Audit `arch/x64/gic.c` and `timer.c` so `kvm_pv_eoi` and KVM clock assumptions degrade cleanly; calibrate TSC/LAPIC timer using real CPUID `0x15`/HPET/PIT.
    - **Real VT-d strictness:** Validate multi-DRHD routing, RMRR identity mappings, `ECAP.C == 0` cacheline flushes, and Queued Invalidation on real Intel silicon.
    - **BIOS/UEFI device handoff:** Implement xHCI `USBLEGSUP` BIOS-to-OS ownership handoff before resetting xHCI controllers; ensure PCIe devices are transitioned cleanly out of D3hot and handle BIOS-configured ASPM safely.
    - **Early crash visibility:** Mirror early boot/panic logs to both serial UART (COM1 / PCI serial) and UEFI GOP framebuffer so headless/no-COM crashes remain diagnosable.

- [ ] **D6.3 — Bare-Metal Acceptance Gate**
  - **Work:**
    - Flash `hobbyos-usb.img` (`make usb-image`) and boot directly on the dedicated bare-metal test box.
    - Verify end-to-end: UEFI boot → SMP (≥ 4 cores active) → VT-d active with zero DMAR faults → IceWM desktop on native kernel display driver → wired Ethernet (DHCP + web) → Wi-Fi (WPA2/WPA3 + web) → physical USB keyboard, mouse, and USB flash drive hotplug → `SIGKILL` recovery of `netdrv`/`usbdrv`/`wifidrv` without panicking HobbyOS.

---

## Appendix A: Proxmox Passthrough Preparation Checklist (`192.168.10.174`)

Before starting Phase 3/4/5 hardware tests on `r1`:
1. Verify IOMMU groups on the Proxmox host:
   ```bash
   find /sys/kernel/iommu_groups/ -type l | sort -V
   ```
   Confirm each target card (add-in Intel NIC, PCIe xHCI USB card, Intel AX200/AX210 Wi-Fi card) sits in a clean IOMMU group separate from Proxmox's management NIC (`vmbr0`) and host storage.
2. Bind target PCI IDs to `vfio-pci` on the Proxmox host so the host Linux kernel does not hold them.
3. Configure the HobbyOS test VM with `q35` + nested Intel vIOMMU (`intel-iommu,intremap=on,caching-mode=on`) + `hostpciN` with `pcie=1`, keeping serial console (`qm terminal`) enabled for automated test harnesses.

## Appendix B: Non-Negotiable Constraints Preserved by This Plan
- **SMP (≥ 4 cores):** All new kernel locks (PCI registry, VT-d domains, mini-VFIO, `netdev`/`tap`/`uinput`/`ublk`) must be SMP-safe and validated at `SMP >= 4`.
- **Memory Protection & Sandboxing:** User-space drivers never receive unrestricted physical memory access; DMA is gated on active per-device IOMMU domains, and BAR mappings are strictly scoped and non-cacheable.
- **Kernel/User Separation & Display Policy:** Display/GPU drivers remain custom and in-kernel; Linux driver code lives strictly in isolated user-space processes.
- **ARM64 Portability:** Kernel mini-VFIO, `tap`/`uinput`/`ublk`, and the DDE/LKL runtime remain arch-neutral above `pci_ops` / `iommu_ops` / MSI allocator boundaries so ARM64 (SMMUv3 + GICv3 ITS) can adopt the exact same user-space driver services later.
- **Test Discipline:** Every automated QEMU unit/integration gate (`vfio_sec_test`, `netdrv_test`, `usbdrv_test`) must shut down QEMU cleanly on pass/fail and complete well within the 30-second defect threshold.
