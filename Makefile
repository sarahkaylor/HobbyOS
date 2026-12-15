# Default architecture
ARCH ?= intel

# --- OS Detection ---
# Detect whether we are on macOS (Homebrew) or Linux (system packages)
UNAME_S := $(shell uname -s)

# GB-308: OS was never defined anywhere, so `$(filter macos,$(OS))` was always
# empty and ICU_CC stayed on the kernel compiler.  On macOS that means the ICU
# host/target build dies in configure/link with
#   ld: tapi error: malformed file ... libSystem.B.tbd: unknown architecture
# unless the caller happened to pass OS=macos (two workers lost a whole session
# to this).  Derive it, so a plain `make` and `make OS=macos` agree.
ifeq ($(UNAME_S),Darwin)
OS ?= macos
else
OS ?= $(shell echo $(UNAME_S) | tr 'A-Z' 'a-z')
endif
ifeq ($(UNAME_S),Darwin)
  OS := macos
else
  OS := linux
endif

# --- Tool paths ---
# On macOS, tools are in /opt/homebrew; on Linux, use system PATH
ifeq ($(OS),macos)
  CC = /opt/homebrew/opt/llvm/bin/clang
  CXX = /opt/homebrew/opt/llvm/bin/clang
  LD = /opt/homebrew/bin/ld.lld
  OBJCOPY = /opt/homebrew/opt/llvm/bin/llvm-objcopy
  AR = /opt/homebrew/opt/llvm/bin/llvm-ar
  # ELF readers for the evidence gates (tools/build_libs.sh).  Homebrew's llvm
  # is keg-only, so llvm-readelf/llvm-nm are NOT on PATH: without these the
  # libc.so gates call `llvm-readelf`, get "command not found" for every probe
  # and report a wall of FAILs (soname '<none>', no PT_TLS, ...) on a good .so.
  LLVM_NM ?= /opt/homebrew/opt/llvm/bin/llvm-nm
  LLVM_READELF ?= /opt/homebrew/opt/llvm/bin/llvm-readelf
  MMD = /opt/homebrew/bin/mmd
  MCOPY = /opt/homebrew/bin/mcopy
  MKFS_FAT = /opt/homebrew/sbin/mkfs.fat
  # Homebrew's prefix leads PATH for recipes.  Two things need it: `bash` (Apple
  # ships 3.2; the vendor build scripts use bash-4 features -- mapfile in
  # third_party/x11/build-server.sh, empty-array expansion under `set -u` in
  # build.sh -- and die on 3.2) and anything else the scripts call unqualified.
  export PATH := /opt/homebrew/bin:$(PATH)
  # The X server build compiles a keymap from xkeyboard-config, which lives
  # under the Homebrew prefix on macOS, not /usr/share/X11/xkb.  Default it
  # here so `make run` works without the manual export the README documents.
  export XKB_CONFIG_ROOT ?= /opt/homebrew/share/X11/xkb
  EDK2_X86_64 = /opt/homebrew/share/qemu/edk2-x86_64-code.fd
  EDK2_AARCH64 = /opt/homebrew/share/qemu/edk2-aarch64-code.fd
  QEMU_DISPLAY = cocoa
else
  CC = clang
  CXX = clang
  LD = ld.lld
  OBJCOPY = llvm-objcopy
  AR = ar
  LLVM_NM ?= llvm-nm
  LLVM_READELF ?= llvm-readelf
  MMD = mmd
  MCOPY = mcopy
  MKFS_FAT = mkfs.fat
  EDK2_X86_64 = $(HOME)/.local/share/OVMF/OVMF_CODE_4M.fd
  EDK2_AARCH64 = $(HOME)/.local/share/AAVMF/AAVMF_CODE.fd
  QEMU_DISPLAY = gtk
endif

# Mode selection (desktop or test)
ifneq ($(filter lo_test_run lo_test_build,$(MAKECMDGOALS)),)
  MODE ?= lo_test
endif
MODE ?= desktop
ifneq ($(filter usb-image installer_e2e_test,$(MAKECMDGOALS)),)
  DESKTOP := icewm
  BROWSER_SKIP ?= 1
  TOOLS_SKIP ?= 1
  STAGE_TOOLS ?= 0
  MEDIA_SKIP ?= 1
endif
ROOT_FS ?= ext4
# Default core count for `make run` (browser-capable desktop; 4-8 cores is
# the standing requirement — never ship -smp 1 as the default).
# The GUEST side caps at MAX_CPUS 8 (src/include/process.h); higher test
# throughput comes from running several VMs in parallel (this host has 64
# cores — see tools/run_parallel.sh), not from raising this value.
# VM RAM (user-directed from 2026-10-05): x64 6 -> 12 GiB (verified booting);
# ARM 8 -> 16 GiB (root-caused + fixed: the static identity map was extended
# 0..9 -> 0..18 GiB in src/kernel/arch/arm/mmu.c, L1[0..17]; the 12/16 GiB
# 'Booting AArch64 OS...' hang came from Limine loading the kernel image just
# below the TOP of RAM, i.e. ~12.98/16.98 GiB, outside the old <=9 GiB map;
# verified on-device 8/12/16 GiB boot.  The frame pool stays capped at 9 GiB).
QEMU_SMP ?= 8

# GX (docs/graphics-accel.md §3-D5): host graphics-acceleration selection.
#   auto (default): use the GL path — virtio-gpu-gl device + a GL-capable
#     display backend (`gtk,gl=on` on this workstation; host GL via
#     llvmpipe counts as "accelerated") — only when a real interactive
#     display is in play: MODE=desktop AND DISPLAY set AND QEMU_ARGS does
#     not force `-display none` AND QEMU_GPU != soft.  Everything else
#     resolves to soft, so every headless tier (test/unit_tests/desktop_test
#     modes, the run_*.py E2E overrides, CI) keeps its exact current
#     behavior: plain 2D device + `-display none`.
#     ARCH=intel: auto picks GL only when the patched QEMU from
#     tools/qemu-glfix/ is installed (QEMU_GLFIX_DIR), and then runs that
#     binary.  Stock QEMU 10.2.1 has two GL-display bugs that make
#     `gtk,gl=on` unusable here: OVMF's ExitBootServices virtio reset steals
#     GTK's EGL context onto a vCPU thread ("Gdk-WARNING: eglMakeCurrent
#     failed" ~5x/s), and a guest resolution change drops the window back to
#     a blank 2D surface (tools/qemu-glfix/README.md).  Without the patched
#     build, auto stays soft (plain `gtk`, BGA).  QEMU_GPU=gl still opts in.
#   gl:   force the GL path.  NOTE: combining QEMU_GPU=gl with a
#     `-display none` override fails by design — QEMU rejects
#     virtio-gpu-gl-device when the display backend has no OpenGL support
#     enabled (docs/graphics-accel.md §1).
#   soft: force the plain 2D path (virtio-gpu-device + the plain display).
# Screendump caveat (§1): QMP screendump does not work on GL windows, so the
# headless tiers stay on the plain device forever.  `make gpu-check` probes
# this host and prints which mode `auto` will pick.
QEMU_GPU ?= auto
QEMU_GLFIX_DIR ?= $(HOME)/.local/share/hobbyos-tools/qemu-glfix/prefix/bin
QEMU_GLFIX_X64 := $(wildcard $(QEMU_GLFIX_DIR)/qemu-system-x86_64)
OBJ_DIR = obj/$(ARCH)
MODE_FILE = $(OBJ_DIR)/.mode

# Desktop selection (icewm.md §4.5, §10).  DESKTOP selects what the kernel
# launches in the default (MODE=desktop) branch:
#   icewm (default for MODE=desktop, i.e. `make run`): XSESSION.BIN
#                    (src/user/x11sess/), which starts the X server
#                    XHOBBY.BIN + IceWM and falls back to DESKTOP.BIN if the
#                    X session dies.  The disk additionally gets the X
#                    binaries (icewm.md §4.3) and data tree (§4.4) from
#                    $(X11_BUILD_DIR), built by third_party/x11/build.sh
#                    when missing.
#   hobby:           DESKTOP.BIN, the original native HobbyOS desktop.
#                    `make run DESKTOP=hobby [ARCH=arm]`.
# Every other MODE (test, unit_tests, desktop_test, apps_test, ...) defaults
# to hobby: those tiers boot DESKTOP.BIN or no desktop at all, so they never
# need the X stack (and CI never builds it).  The native-desktop QMP
# harnesses (run_*_test.py) pass DESKTOP=hobby explicitly.
# DESKTOP_FILE is the knob's stamp (like MODE_FILE): switching DESKTOP
# rebuilds main.o and disk.img.  DESKTOP=hobby adds no compiler flag and no
# disk file (verified by diffing kernel build lines + mdir listings, M5).
ifeq ($(MODE),desktop)
DESKTOP ?= icewm
else
DESKTOP ?= hobby
endif
DESKTOP_FILE = $(OBJ_DIR)/.desktop
X11_BUILD_DIR ?= third_party/x11/build/$(ARCH)

# --- APT package-management layer in the installed rootfs -------------------
# Every non-FAT rootfs image carries the Debian 13 apt/dpkg userland overlaid
# by tools/pkg/stage_apt_stack.py (stage_apt_stack.py --if-available skips with
# a warning on a host without a Debian 13 rootfs image; APT_STACK=1 makes a
# missing image a hard error, APT_STACK=0 disables the overlay entirely).
# Core packages (kernel, core apps, IceWM/X11) are then built from the staged
# rootfs and registered in /var/lib/dpkg/status so `apt update && apt upgrade`
# upgrades them in place.
APT_STACK ?= auto
APT_REPO_URL ?= http://192.168.0.30/hobbyos
PKG_DEB_ARCH = $(if $(filter intel,$(ARCH)),amd64,arm64)
# Packages built from the staged rootfs and registered as installed in the
# image's dpkg database.  The large optional packages (browser, libreoffice,
# gtk, parole, LLVM toolchain, selfhost source, freedoom data) live in the
# signed archive and can be installed with apt; these core/common programs are
# seeded so apt upgrade updates them in place too.
PKG_INSTALLED ?= hobbyos-base hobbyos-archive-keyring hobbyos-kernel hobbyos-core hobbyos-x11 \
  hobbyos-desktop-apps hobbyos-games hobbyos-gnu-tools hobbyos-build-tools hobbyos-ldso \
  hobbyos-installer hobbyos-fbcon hobbyos-fsck hobbyos-nano hobbyos-net-tools \
  hobbyos-proc-tools hobbyos-x11-apps hobbyos-curses hobbyos-selfhost


# Flat WebProcess binary (WK-5 windowed browser shell).  The browser SOURCE is
# vendored in this repo since 2026-10-07 — third_party/webkit-hobbyos/
# (sha-verified snapshot parts + extract.sh + build.sh; see its README.md).
# Build from source with:   make browser
#   (or:  bash third_party/webkit-hobbyos/build.sh --arch intel --build-deps)
# Source order used by the browser-staged rule (a disk.img prerequisite, so
# `make run` always boots a complete OS): (1) BROWSER_BIN if present
# (explicit override or a local fork/worktree build; defaults below),
# (2) the vendored-source build output
# (third_party/webkit-hobbyos/build/<arch>/browser.bin), (3) the binary
# cache (third_party/webkit-hobbyos/cache/), (4) BUILD it from the vendored
# source — `make browser --build-deps` (cold = hours, warm = minutes; the
# result lands in $(BROWSER_BUILT) and is reused from then on).  Escape
# hatch: BROWSER_SKIP=1 restores the old best-effort behavior (ship
# without the browser).  Defaults point at known-good WINDOWED WebProcess
# builds per arch (the canonical ARM one is the pre-WK-4b renderer verified
# green by WN3; the intel one is WF1B's fresh merged-tree build — the
# canonical intel dir is stale/pre-windowed).  Override on the command
# line with:  make disk.img BROWSER_BIN=/path/to/WebProcess
ifeq ($(ARCH),arm)
BROWSER_BIN ?= $(HOME)/webkit-hobbyos/WebKitBuild/HobbyOS-arm-wk5/bin/WebProcess
else
BROWSER_BIN ?= $(HOME)/webkit-lanes/wf1b/WebKitBuild/HobbyOS-intel/bin/WebProcess
endif
# Vendored-source build output + optional binary cache (browser.md §11, 2026-10-07).
BROWSER_BUILT ?= third_party/webkit-hobbyos/build/$(ARCH)/browser.bin
# Cache files use the flat-image arch naming (browser-arm / browser-x64);
# $(ARCH) is arm|intel, so intel maps to the x64 cache name.
BROWSER_CACHE_ARCH := $(if $(filter intel,$(ARCH)),x64,$(ARCH))
BROWSER_CACHE ?= third_party/webkit-hobbyos/cache/browser-$(BROWSER_CACHE_ARCH).bin.xz
XZ ?= xz

# Build WebProcess from the vendored WebKit fork source (source-first path).
# BUILD_ARGS forwards flags:  make browser BUILD_ARGS='--arch intel --build-deps'
.PHONY: browser
browser:
	bash third_party/webkit-hobbyos/build.sh --arch $(ARCH) $(BUILD_ARGS)

# Build-if-missing command for browser-staged (runs only when NONE of the
# three sources exist).  --build-deps makes an otherwise-bare machine
# self-sufficient (cross-deps are built too; warm re-runs are minutes).
BROWSER_BUILD_CMD ?= $(MAKE) --no-print-directory browser BUILD_ARGS='--build-deps'
BROWSER_SKIP ?= 0

# ---------------------------------------------------------------------------
# `make run` completeness (2026-10-15): disk.img depends on browser-staged
# and tools-staged, so a boot ALWAYS carries a browser and the in-OS build
# toolchain (/TOOLS/{CLANG,LLD,LLVMAR,OBJCOPY}.BIN + RESDIR).  Cached copies
# are reused silently; genuinely-missing ones are BUILT once and cached.
# Escape hatches for special flows: BROWSER_SKIP=1 / TOOLS_SKIP=1 (skip;
# old warn/ship-without behavior), TOOLS_BUILD_CMD=<cmd> to override the
# LLVM dist-staging build (see docs/selfhost/llvm-bootstrap.md §6 for what
# the default script does and its cold-build cost).
# ---------------------------------------------------------------------------

# Resolve the WebProcess source chain into obj/$(ARCH)/browser.bin, building
# the browser first when there is nothing to resolve from.
.PHONY: browser-staged
browser-staged:
	@if [ ! -f "$(BROWSER_BIN)" ] && [ ! -f "$(BROWSER_BUILT)" ] && [ ! -f "$(BROWSER_CACHE)" ]; then \
	  if [ "$(BROWSER_SKIP)" = "1" ]; then \
	    echo "[browser] none of $(BROWSER_BIN) | $(BROWSER_BUILT) | $(BROWSER_CACHE) present; BROWSER_SKIP=1 - disk ships without the browser"; \
	  else \
	    echo "[browser] no cached WebProcess binary; building from the vendored source (cold = hours, warm = minutes; result cached in $(BROWSER_BUILT))..."; \
	    $(BROWSER_BUILD_CMD); \
	  fi; \
	fi; \
	if [ -f "$(BROWSER_BIN)" ]; then \
	  $(OBJCOPY) -O binary "$(BROWSER_BIN)" obj/$(ARCH)/browser.bin && echo "[browser] $(BROWSER_BIN) -> obj/$(ARCH)/browser.bin"; \
	elif [ -f "$(BROWSER_BUILT)" ]; then \
	  mkdir -p obj/$(ARCH) && cp "$(BROWSER_BUILT)" obj/$(ARCH)/browser.bin && echo "[browser] $(BROWSER_BUILT) (vendored-source build) -> obj/$(ARCH)/browser.bin"; \
	elif [ -f "$(BROWSER_CACHE)" ]; then \
	  mkdir -p obj/$(ARCH) && $(XZ) -dc "$(BROWSER_CACHE)" > obj/$(ARCH)/browser.bin && echo "[browser] $(BROWSER_CACHE) (cache) -> obj/$(ARCH)/browser.bin"; \
	elif [ "$(BROWSER_SKIP)" = "1" ]; then \
	  rm -f obj/$(ARCH)/browser.bin; \
	  echo "[browser] BROWSER_SKIP=1 - no browser staged"; \
	else \
	  echo "[browser] ERROR: still no WebProcess binary after the build - the disk would lack the browser"; \
	  exit 1; \
	fi

# Ensure the in-OS LLVM toolchain staging exists (obj/selfhost/dist-staging
# or the persistent third_party/llvm-21.1.8/dist-staging), building it when
# neither is present.  tools/selfhost-stage.sh --tools consumes it for the
# /TOOLS staging step in the disk.img recipe.
TOOLS_BUILD_CMD ?= bash tools/build-llvm-dist-staging.sh
TOOLS_SKIP ?= 0

.PHONY: tools-staged
tools-staged:
	@if [ ! -f obj/selfhost/dist-staging/usr/local/bin/clang-21 ] && \
	    [ ! -f third_party/llvm-21.1.8/dist-staging/usr/local/bin/clang-21 ]; then \
	  if [ "$(TOOLS_SKIP)" = "1" ]; then \
	    echo "[tools] no LLVM dist staging; TOOLS_SKIP=1 - /TOOLS will lack the LLVM toolchain"; \
	  else \
	    echo "[tools] no LLVM dist staging anywhere; building it (one-time; cold = hours; result cached in third_party/llvm-21.1.8/dist-staging; docs/selfhost/llvm-bootstrap.md section 6)..."; \
	    $(TOOLS_BUILD_CMD); \
	    if [ ! -f third_party/llvm-21.1.8/dist-staging/usr/local/bin/clang-21 ]; then \
	      echo "[tools] ERROR: build did not produce third_party/llvm-21.1.8/dist-staging"; \
	      exit 1; \
	    fi; \
	  fi; \
	else \
	  echo "[tools] LLVM dist staging present"; \
	fi

# The browser rule above is the first rule in the file; without an explicit
# default-goal it would make `make` (no args) run the WebKit build.  The
# documented default target is `all` (kernel ELF), as it was before the
# vendored-browser block moved above it (0cc0783).
.DEFAULT_GOAL := all

# Bundled browser font (DejaVu Sans).  The windowed HobbyOSFontManager text
# backend is DEFAULT ON since FS-R2 (retired /USE-FONT; an empty ::/NO-FONT
# marker opts out deterministically) and reads the face as /DEJAVU.TTF on the
# guest disk.  Extraction is rebuildable from the committed, sha-pinned zip
# (see third_party/fonts/README.md).
BROWSER_FONT := third_party/fonts/dejavu-2.37/ttf/DejaVuSans.ttf
$(BROWSER_FONT): third_party/fonts/dejavu-fonts-ttf-2.37.zip third_party/fonts/dejavu-2.37.sha256
	@cd third_party/fonts && tmp=$$(mktemp -d) \
	  && unzip -q dejavu-fonts-ttf-2.37.zip -d $$tmp \
	  && rm -rf dejavu-2.37 \
	  && mv $$tmp/dejavu-fonts-ttf-2.37 dejavu-2.37 \
	  && rmdir $$tmp \
	  && sha256sum -c dejavu-2.37.sha256

# Include path for the X11 support library headers (src/user/x11/include),
# added only to the rules that need it: the library and X11 apps.  Defined
# here so arm, intel and host builds all see it.
X11_INC = -Isrc/user/x11/include

# Determine if the mode has changed and update the tracker file.  C1-thr: the
# console trace knobs (FUTEX_TRACE / SIG_TRACE, below) ride the same stamp,
# so toggling one rebuilds instead of linking objects of the other kind.
MODE_STAMP := $(MODE)$(if $(FUTEX_TRACE),+futex-trace)$(if $(SIG_TRACE),+sig-trace)
CURRENT_MODE := $(shell [ -f $(MODE_FILE) ] && cat $(MODE_FILE) || echo none)
ifneq ($(CURRENT_MODE),$(MODE_STAMP))
$(shell mkdir -p $(OBJ_DIR) && echo $(MODE_STAMP) > $(MODE_FILE))
endif

# Same tracker for the DESKTOP knob (icewm.md §4.5).
ifeq ($(filter hobby icewm,$(DESKTOP)),)
$(error DESKTOP must be 'icewm' (default for make run) or 'hobby', got '$(DESKTOP)')
endif
CURRENT_DESKTOP := $(shell [ -f $(DESKTOP_FILE) ] && cat $(DESKTOP_FILE) || echo none)
ifneq ($(CURRENT_DESKTOP),$(DESKTOP))
$(shell mkdir -p $(OBJ_DIR) && echo $(DESKTOP) > $(DESKTOP_FILE))
endif

ifeq ($(ARCH),intel)
  QEMU = qemu-system-x86_64
  # Intel/AMD 64-bit compiler flags
  # Kernel stays off x87/SIMD: -mno-sse/-mno-mmx keep every kernel TU free of
  # FP/SSE codegen (the FPU state is moved only by arch/x64/fpu.c's inline
  # fxsave64/fxrstor64).  Userland, however, may use the FPU/SSE: the kernel
  # enables CR0.EM/MP/TS + CR4.OSFXSR/OSXMMEXCPT per core and carries each
  # process's 512-byte FXSAVE64 image across context switches (F1.5).
  CFLAGS = -O2 -Wall -Wextra -g -Isrc/include -Isrc/kernel/nv --target=x86_64-none-elf -ffreestanding -mno-red-zone -mno-sse -mno-sse2 -mno-mmx -mno-avx -fstack-protector-strong -mstack-protector-guard=global
  # Hermetic userland include path (P3).  clang's driver for x86_64-none-elf
  # appends the WORKSTATION's glibc dirs (/usr/include) because the target
  # arch matches the host's; the aarch64 target never gets aarch64 host
  # dirs, which is why only intel leaked.  Concretely: libc++'s
  # __mbstate_t.h tests __has_include(<bits/types/mbstate_t.h>), finds
  # glibc's on intel only, and its typedef collides with the sysroot's
  # ('typedef redefinition ... mbstate_t').  -nostdinc + an explicit
  # resource-dir -isystem reproduces the arm (hermetic) search path:
  # compiler freestanding headers reachable, host glibc not.
  # Keep in sync with third_party/libcxx-21.1.8/build-target.sh (STDINC).
  CLANG_RESOURCE_INCLUDE := $(shell $(CC) -print-resource-dir 2>/dev/null)/include
  USER_CFLAGS = -O2 -Wall -Wextra -g -Isrc/user_include -Isrc/user_include/graphics -Isrc/include -Isrc/libc/include --target=x86_64-none-elf -ffreestanding -mno-red-zone -nostdinc -isystem $(CLANG_RESOURCE_INCLUDE)
  # P2.5 (S5 flip): user programs link at USER_IMG_BASE (64 GiB), which the
  # x86_64 small code model cannot address (clang emits 32-bit absolute
  # symbol references: R_X86_64_32S out of range at link).  The large model
  # emits movabs/64-bit forms for every symbol address and links cleanly at
  # any base.  aarch64 needs no equivalent (its codegen is PC-relative and
  # in-image).  Keep in sync with third_party/libcxx-21.1.8/build-target.sh
  # (TARGET_FLAGS intel branch).
  USER_CFLAGS += -mcmodel=large
  ARCH_DIR = src/kernel/arch/x64
  LDFLAGS = -T linker_x64.ld
  # QEMU parameters for x86_64: 8 cores, 6GB RAM, mounting disk.img as NVMe, booting with UEFI
  # GX (§3-D5 + lane G2, merged 9fce7ec): the accelerated path ADDS the
  # modern virtio GPU device, and only on the GL resolution (interactive
  # desktop — see the resolution block below).  Headless tiers keep their
  # exact historical std-VGA lines.  With the device up, `-vga none` makes
  # the virtio scanout console 0, so the GL window AND QMP screendump both
  # target the accelerated scanout (with VGA also present, screendump
  # captures the VGA console instead — lane-G2 finding).  GX_X64_GPU_DEV
  # is empty in every non-GL invocation.  If virtio-gpu-gl-pci ever
  # misbehaves on a host, plain `-device virtio-gpu-pci -vga none` is the
  # lane-G2-verified equivalent (the driver negotiates VIRTIO_F_VERSION_1
  # only, so the gl variant's virgl capability is simply not negotiated).
  # Pointer: vmport=on (q35's default, made explicit) exposes the VMware
  # backdoor "vmmouse" the kernel switches to absolute mode
  # (src/kernel/virtio_input.c), so the GTK window needs no pointer grab and
  # the guest cursor sits exactly under the host pointer; the PS/2 mouse
  # (IntelliMouse, wheel) remains the fallback when vmport is off.

  # virtio-tablet-pci: an ABSOLUTE pointing device.  Without one, QMP
  # input-send-event with abs axes delivers nothing -- the cursor never moves and
  # every synthetic click is silently dropped (measured: hours of "clicks do
  # nothing" on the icewm desktop, while the keyboard path worked fine because
  # keys are not routed through a pointer device).  tools/rw/rw_desktop_drive.py
  # and the GUI gates all drive the desktop through absolute events.
  QEMU_CMD = $(QEMU) -M q35,vmport=on $(X64_CPU_ARGS) -smp $(QEMU_SMP) -m 12288M -pflash $(EDK2_X86_64) -display $(GX_GPU_DISPLAY) -serial stdio -device pcie-root-port,id=pcie.1,bus=pcie.0,slot=1 -drive file=disk.img,format=raw,id=disk0,if=none -device nvme,drive=disk0,serial=1234,bus=pcie.1 -device edu -netdev user,id=net0 -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56 -device virtio-tablet-pci $(GX_X64_GPU_DEV) -action shutdown=poweroff $(CP_DIAG_FWCFG) $(QEMU_ARGS)
else
  # Default to ARM
  QEMU = qemu-system-aarch64
  CFLAGS = -O2 -Wall -Wextra -g -Isrc/include --target=aarch64-none-elf -ffreestanding -mcpu=cortex-a53 -mgeneral-regs-only -fstack-protector-strong -mstack-protector-guard=global
  # F1.5 (FPU): userland is free to use FP/SIMD — CPACR_EL1.FPEN=0b11 is
  # set per core in boot.s and the kernel saves/restores the FPSIMD
  # register file per process (src/kernel/arch/arm/fpu.s).  ONLY this user
  # flag set drops -mgeneral-regs-only; the kernel CFLAGS above keep it
  # (no compiler-emitted SIMD at EL1).
  USER_CFLAGS = -O2 -Wall -Wextra -g -Isrc/user_include -Isrc/user_include/graphics -Isrc/include -Isrc/libc/include --target=aarch64-none-elf -ffreestanding -mcpu=cortex-a53
  ARCH_DIR = src/kernel/arch/arm
  LDFLAGS = -T linker.ld
  # ARM QEMU acceleration: auto-use Apple Silicon Hypervisor.framework (hvf)
  # on macOS arm64 for near-native speed (~130ms direct / ~5s UEFI vs TCG),
  # and keep MTTCG on non-arm64 hosts (e.g. x86_64 Linux CI).  Override with
  # ARM_ACCEL=tcg or ARM_ACCEL=hvf.
  UNAME_M := $(shell uname -m)
  ifeq ($(UNAME_S)-$(UNAME_M),Darwin-arm64)
    ARM_ACCEL ?= hvf
  else
    ARM_ACCEL ?= tcg
  endif
  ifeq ($(ARM_ACCEL),hvf)
    ARM_QEMU_MACHINE = -M virt,gic-version=3,highmem=on -cpu host -accel hvf
  else
    ARM_QEMU_MACHINE = -M virt -cpu cortex-a53 -accel tcg,thread=multi -semihosting
  endif
  # QEMU parameters for ARM: 8 cores, 16GB RAM, booting with UEFI (RAM x2,
  # see the VM RAM comment at the top).
  # GX (§3-D5): GX_GPU_DEV/GX_GPU_DISPLAY resolve after the MODE/QEMU_ARGS
  # block below — gl -> virtio-gpu-gl-device + `gtk,gl=on`, soft (default
  # for every headless tier) -> virtio-gpu-device + the plain display.
  QEMU_CMD = $(QEMU) $(ARM_QEMU_MACHINE) -smp $(QEMU_SMP) -m 16384M -bios $(EDK2_AARCH64) -display $(GX_GPU_DISPLAY) -serial stdio -drive if=none,file=disk.img,format=raw,id=hd0 -device virtio-blk-device,drive=hd0 -device $(GX_GPU_DEV) -device virtio-keyboard-device -device virtio-tablet-device -netdev user,id=net0 -device virtio-net-device,netdev=net0,mac=52:54:00:12:34:56 -action shutdown=poweroff $(QEMU_ARGS)
endif

# cp/ext2 (docs/cp-ext2.md): the optional writable ext2 data disk, x86_64
# only, attached as NVMe namespace 2 of the boot controller when the file
# $(CPDATA) exists (make one with tools/cp/mkcpdata.sh).  No file -> the
# QEMU line is byte-for-byte unchanged.  CPDATA= (empty) never attaches.
CPDATA ?= cpdata.img
ifeq ($(ARCH),intel)
ifneq ($(strip $(CPDATA)),)
ifneq ($(wildcard $(CPDATA)),)
QEMU_CMD += -drive file=$(CPDATA),format=raw,id=cpdata,if=none -device nvme-ns,drive=cpdata,nsid=2
endif
endif
endif

# C4-audio (docs/cp-audio.md): an opt-in virtio-sound device whose output goes
# to a WAV file on the host (never a host audio backend: strix's PipeWire is the
# user's desktop).  Unset -> the QEMU line is byte-for-byte unchanged.
#   CP_AUDIO_WAV=/abs/path/out.wav make ARCH=intel run ...
#   CP_AUDIO_WAV=/abs/path/out.wav make ARCH=arm run ...
CP_AUDIO_WAV ?=
ifneq ($(strip $(CP_AUDIO_WAV)),)
ifeq ($(ARCH),intel)
QEMU_CMD += -audiodev wav,id=cpsnd0,path=$(CP_AUDIO_WAV),out.frequency=48000,out.channels=2,out.format=s16 -device virtio-sound-pci,audiodev=cpsnd0,streams=1
else
QEMU_CMD += -audiodev wav,id=cpsnd0,path=$(CP_AUDIO_WAV),out.frequency=48000,out.channels=2,out.format=s16 -device virtio-sound-device,audiodev=cpsnd0,streams=1
endif
endif

# --- F2.4 (browser.md §6): userland C++ build policy ---------------------
# The minimal C++ runtime (src/libc/src/cxxrt.cpp) and C++ user programs
# build with the SAME per-arch flags as C (USER_CFLAGS) plus the language
# and the two policy switches the runtime is designed for:
#   -fno-exceptions / -fno-rtti  (no unwinder and no typeinfo runtime
#                                 exists; src/libc/include/cxxrt.h #errors
#                                 if either is missing)
#   -std=c++17                   (sized delete, static-init guards,
#                                 Itanium C++ ABI — the F2.4 baseline;
#                                 P3 revisits with libc++)
#   -nostdinc++                  (there is no C++ standard library yet:
#                                 includes must resolve to the sysroot)
# Compiled with $(CXX) (= clang, not clang++ — this workstation has no
# clang++ binary; the driver picks the C++ frontend from the .cpp
# extension).
CXX_USER_FLAGS = $(USER_CFLAGS) -std=c++17 -fno-exceptions -fno-rtti -nostdinc++

# P3 (browser.md §6): the vendored libc++ + libc++abi.  Programs that use
# the standard library compile with the vendored headers (-nostdinc++ keeps
# every other C++ header out) and link $(OBJ_DIR)/libcxx.a ahead of libc.a.
LIBCXX_VENDOR = third_party/libcxx-21.1.8
LIBCXX_ROOT = $(LIBCXX_VENDOR)/src/llvm-project-21.1.8.src
LIBCXX_INCLUDE = $(LIBCXX_ROOT)/libcxx/include
# The vendored include dir must precede the sysroot: libc++'s ctype.h/
# wchar.h/... wrappers are found first and pull the C headers with
# #include_next (the upstream "C++ headers before C headers" rule).
CXX_LIBCXX_USER_FLAGS = -I$(LIBCXX_INCLUDE) $(USER_CFLAGS) -std=c++23 -fno-exceptions -fno-rtti -nostdinc++
# l3-rtti (browser.md §6/L6): RTTI ON for the RTTI acceptance program — the
# exact consumption mode the ICU cross build uses (-fno-exceptions -frtti).
# The archive-wide -fno-rtti policy is unchanged for every other program; the
# per-TU split lives in the vendor build (sources.txt class B).
CXX_RTTI_USER_FLAGS = -I$(LIBCXX_INCLUDE) $(USER_CFLAGS) -std=c++23 -fno-exceptions -frtti -nostdinc++

# GB-206 debug build knob: instrument spinlock_release_irqrestore's return slot.
# GB206_SENS additionally enables the one-shot clobber control.
ifdef GB206_RELSNAP
  CFLAGS += -DGB206_RELSNAP
endif
ifdef GB206_SENS
  CFLAGS += -DGB206_SENS
endif

ifeq ($(MODE),test)
  CFLAGS += -DKERNEL_MODE_TEST
  # Userland sees the same fact: CONSOLE.BIN ships as the boot smoke in
  # test mode and as the interactive console in every other mode.
  USER_CFLAGS += -DKERNEL_MODE_TEST
else ifeq ($(MODE),unit_tests)
  CFLAGS += -DKERNEL_MODE_UNIT_TEST
else ifeq ($(MODE),dyn_test)
  # docs/shared-libs.md §10: boot every converted program (one process each).
  CFLAGS += -DKERNEL_MODE_DYN_TEST -I$(OBJ_DIR)
  USER_CFLAGS += -DKERNEL_MODE_DYN_TEST
else ifeq ($(MODE),so_test)
  # docs/shared-libs.md §5.5: boot ONLY the dynamically linked pilot HDYN.BIN
  # (ET_DYN + PT_INTERP /LDHOBBY.SO -> the interpreter -> LIBC.SO).
  CFLAGS += -DKERNEL_MODE_SO_TEST
  USER_CFLAGS += -DKERNEL_MODE_SO_TEST
else ifeq ($(MODE),desktop_test)
  CFLAGS += -DKERNEL_MODE_DESKTOP_TEST
  USER_CFLAGS += -DDESKTOP_TEST_AUTO_LAUNCH
else ifeq ($(MODE),apps_test)
  CFLAGS += -DKERNEL_MODE_APPS_TEST
else ifeq ($(MODE),pong_test)
  CFLAGS += -DKERNEL_MODE_PONG_TEST
  USER_CFLAGS += -DDESKTOP_TEST_AUTO_LAUNCH
else ifeq ($(MODE),filedialog_test)
  CFLAGS += -DKERNEL_MODE_FILEDIALOG_TEST
  USER_CFLAGS += -DDESKTOP_TEST_AUTO_LAUNCH
else ifeq ($(MODE),jsc)
  # WK-1 M3 (draft 0003): WebKit jsc smoke — single-program boot.  The fork
  # side assembles a minimal boot disk (kernel + JSC.BIN + SMOKE.JS only)
  # and boots it; see the fork's HobbyOS/continuation/README.md for the
  # runner (this tree stays self-contained — nothing here references the
  # fork's build outputs).
  CFLAGS += -DKERNEL_MODE_JSC
else ifeq ($(MODE),bigload)
  # L8 x64-loadfix lane: single-v2-load repro for the 30 MB image kernel
  # page fault under KVM.  Boots ONLY BIG.BIN (a synthetic ~30 MB image)
  # through the v2 loader before the scheduler; used for the KVM repro.
  CFLAGS += -DKERNEL_MODE_BIGLOAD
else ifeq ($(MODE),webproc)
  # WK-3 (draft 0003): headless WebProcess single-program boot.  The fork
  # side assembles the boot disk (kernel + WEBPROC.BIN + FIX01.HTM + probe
  # files) and boots it; see the fork's HobbyOS/continuation/README.md
  # WK-3 section (this tree stays self-contained -- nothing here
  # references the fork's build outputs).
  CFLAGS += -DKERNEL_MODE_WEBPROC
else ifeq ($(MODE),selfhost)
  # Self-hosting (docs/selfhost/acceptance.md §5.2/5.3): single-program
  # boot that launches the in-OS acceptance build driver SELFHOST.BIN
  # WITHOUT the desktop.  fd 1/2 are unset -> the console-fd fallback
  # (fs.c file_write 0002 -> console_write_user) relays the driver's
  # stdout/stderr to the SERIAL console, so every [SELFHOST] phase=
  # marker lands in the serial capture with zero keystroke fragility.
  # The driver script path is passed as argv[1] (main.c KERNEL_MODE_SELFHOST
  # branch); the driver's own default is /SRC/SELFHOST.RUN.
  CFLAGS += -DKERNEL_MODE_SELFHOST
else ifeq ($(MODE),lo_test)
  CFLAGS += -DKERNEL_MODE_LO_TEST
  USER_CFLAGS += -DKERNEL_MODE_LO_TEST
else ifeq ($(MODE),soak)
  # P8.2 (browser.md §6): the soak — the standard test wave plus TORTURE.BIN
  # running its bounded soak loop (28-minute cap; main.c's KERNEL_SOAK_WAVE
  # branch passes the "soak" argument).  Bound the whole run externally:
  #   timeout 2100 make soak
  CFLAGS += -DKERNEL_MODE_TEST -DKERNEL_SOAK_WAVE
  USER_CFLAGS += -DKERNEL_MODE_TEST
else
  CFLAGS += -DKERNEL_MODE_DESKTOP
endif

# L75: the block-stress probe.  RW_BLK_STRESS=1 compiles the kernel-side
# stressor (random small reads + writes through the NVMe driver, driven from
# the 5 s sampler) so a window can be run with the probe alongside the game
# without a second user process: "2 x 1800 s with the block-stress probe
# running".  Off by default, so ordinary runs are unchanged.
ifeq ($(RW_BLK_STRESS),1)
  CFLAGS += -DRW_BLK_STRESS=1
endif
# L75: the one-off alias reproducer (never in a shipped build).  Writes a 4 KiB
# zero page into the physical page the pool would hand out and reads the
# controller registers back; see virtio_blk_init.
ifeq ($(RW_ALIAS_PROBE),1)
  CFLAGS += -DRW_ALIAS_PROBE=1
endif

# DESKTOP=icewm (icewm.md §4.5): main.c's default desktop branch launches
# XSESSION.BIN.  Only src/kernel/main.c reads this macro, so only main.o
# carries the stamp dependency (see the DESKTOP_FILE rule by XSESSION_BIN).
ifeq ($(DESKTOP),icewm)
  CFLAGS += -DKERNEL_DESKTOP_ICEWM
endif

# W4-kernel (selfhost): in-OS MKFSFAT TCG-timing probe (Mission B).  Set
# W4_MKFS_PROBE=1 to build the unit tier with the [W4-PROBE] ftruncate
# timings (fat16_test.c test_fat16_extend_timing_probe) so a probe run
# reuses the normal unit harness; off by default so stock unit runs stay
# quick.  Keep the define OUT of USER_CFLAGS: it is kernel-test-only.
ifneq ($(W4_MKFS_PROBE),)
  CFLAGS += -DW4_MKFS_TIMING_PROBE
endif

# GB-199 falsifier: GB199_NO_AUXV=1 skips the Linux startup stack for an entered
# interpreter, so the same jump faults at a named address instead of starting
# ld.so.  A gate flag, never a shipped configuration.
ifeq ($(GB199_NO_AUXV),1)
  CFLAGS += -DGB199_NO_AUXV
endif
# GB-207: PANIC_IPI_TEST=1 builds the opt-in two-CPU panic-injection vehicle
# (test-only IPI vector 0x83 on top of GB-204's claim).  Never in a default
# kernel; the default wave and its timing are untouched when the flag is off.
ifeq ($(PANIC_IPI_TEST),1)
  CFLAGS += -DPANIC_IPI_TEST
endif
# GB-207 pre-fix contrast only: builds the same vehicle with no claim, i.e.
# the ef09aa9a behaviour, so the detector can be shown to fail (two records).
ifeq ($(GB207_PREFIX_NO_CLAIM),1)
  CFLAGS += -DGB207_PREFIX_NO_CLAIM
endif

# Kernel release string reported by uname(2) (see src/kernel/linux_uname.c).
# A rebuilt kernel package passes KERNEL_RELEASE=... so an upgrade gate can
# prove which /boot image actually booted; the stamp dependency recompiles
# linux_uname.o whenever the string changes (make does not track CFLAGS).
KERNEL_RELEASE ?= 6.1-hobbyos
CFLAGS += -DHB_UNAME_RELEASE=\"$(KERNEL_RELEASE)\"
KERNEL_RELEASE_STAMP = $(OBJ_DIR)/.kernel_release
$(shell mkdir -p $(OBJ_DIR); printf '%s\n' '$(KERNEL_RELEASE)' > '$(KERNEL_RELEASE_STAMP).tmp'; cmp -s '$(KERNEL_RELEASE_STAMP).tmp' '$(KERNEL_RELEASE_STAMP)' 2>/dev/null || mv -f '$(KERNEL_RELEASE_STAMP).tmp' '$(KERNEL_RELEASE_STAMP)'; rm -f '$(KERNEL_RELEASE_STAMP).tmp')
$(OBJ_DIR)/linux_uname.o: $(KERNEL_RELEASE_STAMP)

ifneq ($(MODE),desktop)
  QEMU_ARGS += -display none
endif

# KVM acceleration is the default for ARCH=intel on hosts that have
# /dev/kvm (the swarm farm VMs expose nested SVM).  Without it a TCG intel
# wave is tens of minutes; with -enable-kvm it is minutes, and the ELF-compat
# track (intel-only by design, gaming.md §2.1) depends on fast intel cycles.
# The mode follows /dev/kvm's presence — an environmental fact, so the same
# host always runs the same mode (reproducibility holds), and a host can
# force the slow path for an A/B with SKIP_KVM=1.  macOS has no /dev/kvm, so
# this block is a no-op there; ARM is unaffected (no aarch64 KVM on x86 host).
# Tier wrappers (tools/t3_tier.sh, run_unit_tests_intel.sh) may already pass
# -enable-kvm in QEMU_ARGS; the findstring guard keeps it from duplicating.
ifeq ($(ARCH),intel)
  KVM_DEV := $(shell test -e /dev/kvm && echo 1 || echo 0)
  ifeq ($(KVM_DEV),1)
    ifneq ($(SKIP_KVM),1)
      ifeq ($(findstring -enable-kvm,$(QEMU_ARGS)),)
        QEMU_ARGS += -enable-kvm
      endif
    endif
  endif
endif

# cp P1 (docs/cyberpunk.md AD-4): the guest CPU model under KVM.  With no
# -cpu, QEMU gives a KVM guest its `qemu64` model, which has no XSAVE and no
# AVX, so the kernel's XSAVE path (src/kernel/arch/x64/fpu.c) could never run
# and AVX code would #UD.  So whenever the final QEMU_ARGS asks for KVM and
# names no -cpu of its own, the x64 QEMU_CMD adds $(X64_KVM_CPU) (default
# `-cpu host`).  Recursive (=) on purpose: it is evaluated when QEMU_CMD is
# expanded, so it sees QEMU_ARGS whether it came from this file or from a
# wrapper's command line (t3_tier.sh, run_unit_tests_intel.sh).  An explicit
# -cpu always wins -- `-cpu qemu64` is how the FXSAVE fallback is tested --
# and TCG runs are untouched.  AVX-512 needs no masking here: the kernel's
# XCR0 never enables its state, so user code that checks XGETBV (glibc, Wine,
# MSVC's runtime) never selects it; pass X64_KVM_CPU='-cpu host,-avx512f' to
# hide it from CPUID as well.
X64_KVM_CPU ?= -cpu host
X64_CPU_ARGS = $(if $(findstring -cpu ,$(QEMU_ARGS) ),,$(if $(findstring -enable-kvm,$(QEMU_ARGS)),$(X64_KVM_CPU)))

# --- GX (docs/graphics-accel.md §3-D5): resolve QEMU_GPU to the concrete
# display/device pair referenced by the per-arch QEMU_CMD lines above.
# This block must run AFTER the `-display none` append: non-desktop modes
# (and any QEMU_ARGS=-display-none override) resolve to soft, keeping every
# headless/CI path on the plain 2D device + `none` exactly as before.
ifeq ($(QEMU_GPU),auto)
  ifeq ($(MODE),desktop)
    ifneq ($(DISPLAY),)
      ifeq ($(findstring -display none,$(QEMU_ARGS)),)
        ifneq ($(ARCH),intel)
          GX_GPU_GL := 1
        else ifneq ($(QEMU_GLFIX_X64),)
          GX_GPU_GL := 1
        endif
      endif
    endif
  endif
else ifeq ($(QEMU_GPU),gl)
  GX_GPU_GL := 1
endif

ifeq ($(GX_GPU_GL),1)
  # `$(QEMU_DISPLAY),gl=on` resolves to the §1-proven `gtk,gl=on` on Linux;
  # the macOS branch derives `cocoa,gl=on` (legacy path, untested — fall
  # back with QEMU_GPU=soft if that backend rejects it).
  GX_GPU_DISPLAY := $(QEMU_DISPLAY),gl=on
  GX_GPU_DEV := virtio-gpu-gl-device
else
  GX_GPU_DISPLAY := $(QEMU_DISPLAY)
  GX_GPU_DEV := virtio-gpu-device
endif

# x64 accelerated-path device (see the x64 QEMU_CMD comment): additive and
# GL-only, paired with `-vga none`.  Empty in every non-GL invocation, so
# test/unit/soak/desktop_test waves keep their exact historical qemu lines.
ifeq ($(GX_GPU_GL),1)
  GX_X64_GPU_DEV := -device virtio-gpu-gl-pci -vga none
  ifeq ($(ARCH),intel)
    ifneq ($(QEMU_GLFIX_X64),)
      QEMU := $(QEMU_GLFIX_X64)
    endif
  endif
else
  GX_X64_GPU_DEV :=
endif
# Per-arch note appended by `make gpu-check` so x64 invocations don't print
# the ARM device names.
GX_X64_NOTE_GL :=
GX_X64_NOTE_SOFT :=
ifeq ($(ARCH),intel)
  GX_X64_NOTE_GL := (x64: $(GX_X64_GPU_DEV))
  GX_X64_NOTE_SOFT := (x64: no GPU device -- std VGA)
endif

# Diagnostic: x86 DR0 data-write watchpoint on one user word
# (src/kernel/rw_watch.c + src/include/rw_watch.h).  Empty = the module
# compiles to nothing and the trap hooks are no-ops, so a normal build is
# unchanged.  A diagnostic boot names the address it wants trapped:
#     make RW_WATCH_ADDR=0x10C00964A0 ... disk.img
# The append lives here, after every CFLAGS assignment above, because a plain
# `CFLAGS +=` earlier in this file is overwritten by the per-arch `CFLAGS =`.
ifneq ($(RW_WATCH_ADDR),)
  CFLAGS += -DRW_WATCH_ADDR=$(RW_WATCH_ADDR)
endif
# Counterfactual probe for the same module: forge a successful acquisition of
# an uninitialized mutex (zero the word + force ZF) to answer "is THIS the
# blocker".  Diagnostic only; never a shipping behaviour.
ifneq ($(RW_WATCH_FIXUP),)
  CFLAGS += -DRW_WATCH_FIXUP=1
endif
# Diagnostics (C6-venus, P8 stop 11), both off by default:
#   CP_FAULT_PTRS=1  fatal user-fault dump also prints [SPTR]/[SCODE]/[SFLD]/
#                    [SOBJ]/[SMAP]: what each register points at, code bytes
#                    at the PC and before the return address, live blob maps;
#   CP_XCMP=1        every read of an NFS /r6/config/*.xml is compared with a
#                    fresh uncached read of the same range ([XCMP] rows).
ifneq ($(CP_FAULT_PTRS),)
  CFLAGS += -DCP_FAULT_PTRS=1
endif
ifneq ($(CP_XCMP),)
  CFLAGS += -DCP_XCMP=1
endif
# Diagnostic: one compact serial row per memory syscall (mmap/munmap/mremap/
# mprotect/madvise/brk/msync/mincore/memfd), with the caller's six arguments and
# the return value.  Empty = no row, no code growth.  Used to name the strategy
# an allocator uses to carve its arena (L24):
#     make RW_TRACE_MEM=1 ... disk.img
ifneq ($(RW_TRACE_MEM),)
  CFLAGS += -DRW_TRACE_MEM=1
endif
# Diagnostic: the last 24 compat syscalls of every thread with their arguments
# and return values ([SCH] rows, printed by the fault path).  Answers "did a
# syscall hand the program the bogus value it just dereferenced".  Empty = no
# ring, no code, no BSS growth.
#     make RW_SC_RING=1 ... disk.img
ifneq ($(RW_SC_RING),)
  CFLAGS += -DRW_SC_RING=1
endif
# Diagnostic: the set/wake timeline for every futex key a process's MAIN thread
# parks on ([FUTXW] WAIT/WAKE/KEY rows in src/kernel/linux_compat_thr.c).  It
# answers "did the setter reach the futex, and did the wake find a waiter".
#     make RW_FUTXW=1 ... disk.img
ifneq ($(RW_FUTXW),)
  CFLAGS += -DRW_FUTXW=1
endif
# Diagnostic: the per-key wait/wake ledger ([CWV]) -- parks vs dequeue events
# per (as,uaddr), last park/wake sequence numbers, and an 8-event ring per key,
# printed at a stall.  Answers "was a wake issued after the last park, and did
# it find the waiter", which the per-thread [FUTEX] q counters cannot.
#     make RW_CWV=1 ... disk.img
ifneq ($(RW_CWV),)
  CFLAGS += -DRW_CWV=1
endif
# Diagnostic: one spurious futex wake on every queued waiter, every 8 s from
# t=30 s (rule 24b).  If the game's stall is a lost wake, this un-sticks it and
# the loader continues; if it is not, nothing changes.  Diagnostic only.
#     make RW_WAKEALL=1 ... disk.img
ifneq ($(RW_WAKEALL),)
  CFLAGS += -DRW_WAKEALL=1
endif
# Diagnostic: print the first 48 futex operations ([FUTEX] ##n rows) and the
# first 8 idle-CPU kicks ([IPI] rows) on the console.  Off by default: they are
# emitted from inside the futex/wake syscalls of the program under test, so
# they interleave with its own console output (docs/cp-thr.md §5).  The
# futex flight-recorder ring and the hang dump are unaffected.
#     make FUTEX_TRACE=1 ... disk.img
ifneq ($(FUTEX_TRACE),)
  CFLAGS += -DFUTEX_TRACE_CONSOLE=1
endif
# Diagnostic: the per-signal rows on the send / park-interrupt / frame-plant /
# sigreturn path ([SIGIN], [SIG] send, [TGTK], [FWK], [SFP], [SIGD], [RT],
# [TEXIT], ...).  Off by default: each is a synchronous UART record, and the
# ~2 KB one signal printed WAS its delivery latency (src/include/sig_trace.h).
#     make SIG_TRACE=1 ... disk.img
ifneq ($(SIG_TRACE),)
  CFLAGS += -DSIG_TRACE_CONSOLE=1
endif

# Target and objects
TARGET = hobbyos.elf
SRC_DIR = src/kernel

# Find all .c and .s files in both src/kernel and the architecture directory
# C0-console (docs/cp-console.md §3): the diagnostic rows the console holds
# back by default ([PUB], [MR] s=, [FUTEX], [ALIVE-SET] slot=, [RESUME-*],
# [BLKD] cc=, [PECOW], [ANONF]).  Boot knob, no rebuild:  CP_DIAG=all (or a
# list: CP_DIAG=pub,futex) on any `make ... run` adds the QEMU fw_cfg file
# opt/hobbyos/diag; the cp harnesses pass CP_DIAG through the same way.
# Build knob: CP_DIAG_DEFAULT=all bakes the default into the kernel.
cp_diag_comma := ,
CP_DIAG_FWCFG = $(if $(CP_DIAG),-fw_cfg name=opt/hobbyos/diag$(cp_diag_comma)string=$(CP_DIAG))
ifneq ($(CP_DIAG_DEFAULT),)
  CFLAGS += -DCP_DIAG_DEFAULT='"$(CP_DIAG_DEFAULT)"'
endif

C_SRCS = $(wildcard $(SRC_DIR)/*.c) $(wildcard $(ARCH_DIR)/*.c)
ASM_SRCS = $(wildcard $(SRC_DIR)/*.s) $(wildcard $(ARCH_DIR)/*.s)

ifeq ($(ARCH),intel)
  NV_SRCS = $(wildcard $(SRC_DIR)/nv/*.c)
  NV_OBJS = $(patsubst $(SRC_DIR)/nv/%.c, $(OBJ_DIR)/nv_%.o, $(NV_SRCS))
else
  NV_SRCS =
  NV_OBJS =
endif

# Object files corresponding to the source files
C_OBJS = $(patsubst $(SRC_DIR)/%.c, $(OBJ_DIR)/%.o, $(wildcard $(SRC_DIR)/*.c)) \
         $(patsubst $(ARCH_DIR)/%.c, $(OBJ_DIR)/%.o, $(wildcard $(ARCH_DIR)/*.c))
ASM_OBJS = $(patsubst $(SRC_DIR)/%.s, $(OBJ_DIR)/%.o, $(wildcard $(SRC_DIR)/*.s)) \
           $(patsubst $(ARCH_DIR)/%.s, $(OBJ_DIR)/%.o, $(wildcard $(ARCH_DIR)/*.s))
OBJS = $(ASM_OBJS) $(C_OBJS) $(NV_OBJS)

USER_LIBC = src/user/libc.c
# All user-visible headers (a change to any of these must rebuild user objects)
# src/include/errno.h + syscall.h feed every userland TU that touches errno
# or the syscall ABI (and every lane edits them), so they belong in the
# userland header dependency set; without them, a header ABI change links
# against stale objects.
USER_HDRS = src/user_include/*.h src/user_include/graphics/*.h src/libc/include/*.h src/include/syscall.h src/include/errno.h
MEM_TEST_BIN = $(OBJ_DIR)/memtest.bin
FILE_IO_BIN = $(OBJ_DIR)/fileio_test.bin
CONSOLE_BIN = $(OBJ_DIR)/console.bin
SPAWN_TEST_BIN = $(OBJ_DIR)/spawntest.bin
FORK_TEST_BIN = $(OBJ_DIR)/fork_test.bin
HEAP_TEST_BIN = $(OBJ_DIR)/heap_test.bin
GRAPHICS_TEST_BIN = $(OBJ_DIR)/graphics.bin
WSRF_T_BIN = $(OBJ_DIR)/wsurf_test.bin
SMP_TEST_BIN = $(OBJ_DIR)/smp_test.bin
SCHED_TEST_BIN = $(OBJ_DIR)/sched_test.bin

PIPETEST_BIN = $(OBJ_DIR)/pipetest.bin
NETTEST_BIN = $(OBJ_DIR)/nettest.bin
# l8-netfix: on-device TX/console + RX-NUL repro and regression app
# (src/user/netfix_test.c).  Booted in MODE=webproc as WEBPROC.BIN by the
# lane harness; stays on disk.img for the wave as NETFIX.BIN (inert unless
# a loader entry selects it).
NETFIX_BIN = $(OBJ_DIR)/netfix.bin
TIMEOUT_BIN = $(OBJ_DIR)/timeout.bin
NFSTEST_BIN = $(OBJ_DIR)/nfstest.bin
DESKTOP_BIN = $(OBJ_DIR)/desktop.bin
EDITOR_BIN = $(OBJ_DIR)/editor.bin
EDITOR_T_BIN = $(OBJ_DIR)/EDITOR_T.BIN
APPS_T_BIN = $(OBJ_DIR)/APPS_T.BIN
PONG_T_BIN = $(OBJ_DIR)/PONG_T.BIN
STRESS_TEST_BIN = $(OBJ_DIR)/stress.bin
# F1.5 (browser.md): floating-point bring-up test.  FPU_T.BIN is 8.3-safe
# (the FAT16 reader only resolves 8-char base names, see the run-tests
# skill's pitfall #1).
FPU_T_BIN = $(OBJ_DIR)/fpu_test.bin
# GX (docs/graphics-accel.md): framebuffer present benchmark — full-flush
# vs damage-rect latency; the GFXBENCH lines are the GX lanes' raw
# before/after evidence.
GFXBENCH_BIN = $(OBJ_DIR)/gfxbench.bin
# P3.2 (browser.md): sysroot transcendental acceptance.  MATH_T.BIN links
# crt0 + libc.a like HELLO/THRD_T, so it proves the public sin/cos/.../
# expf symbols resolve from the archive on-device (the same symbols the
# ICU link probe wanted); 8.3-safe name.
MATH_T_BIN = $(OBJ_DIR)/math_test.bin
# P1 (docs/browser/p1-threads-design.md section 7): kernel threads +
# futex-lite + libpthread acceptance.  THRD_T and TLS_T link crt0 + libc.a
# (pthread.c is archived there) so they exercise the crt0 TLS bootstrap.
THRD_T_BIN = $(OBJ_DIR)/thrd_test.bin
TLS_T_BIN = $(OBJ_DIR)/tls_test.bin
SYSSTAT_T_BIN = $(OBJ_DIR)/sysstat_test.bin
# F2.2/F2.3: DNS resolver acceptance over the real network stack.
DNSTST_BIN = $(OBJ_DIR)/dns_test.bin
# F2.4 (browser.md): minimal C++ runtime acceptance.  CXXSMOKE.BIN is
# 8.3-safe (8-char base name) and built as C++ per CXX_USER_FLAGS above.
CXXSMOKE_BIN = $(OBJ_DIR)/cxx_smoke.bin
# P3 (browser.md §6): libc++ acceptance (8.3-safe).
CXX_T_BIN = $(OBJ_DIR)/cxx_t.bin
# l3-rtti (browser.md §6/L6): libc++abi RTTI acceptance (8.3-safe
# RTTI_T.BIN).  Compiled -frtti; links libcxx.a's class-B RTTI closure.
CXX_RTTI_T_BIN = $(OBJ_DIR)/rtti_t.bin
# P4 (docs/browser/p4-ipc-design.md section 8): AF_UNIX socketpair/poll/
# SCM_RIGHTS acceptance (8.3-safe IPC_T.BIN).
IPC_T_BIN = $(OBJ_DIR)/ipc_test.bin
# P2.2 (S2, docs/browser/p2-vm-design.md section 8): v2 (AS_V2) userland
# acceptance.  MMTEST.BIN is 8.3-safe, linked with linker_v2.ld at
# USER_IMG_BASE and loaded by loader v2 (no crt0, like MEMTEST).
MMTEST_T_BIN = $(OBJ_DIR)/mmtest.bin
# Portable page-file / swap + SMP fork user-space stress test (AS_V2, 8.3-safe).
OOMSWAP_BIN = $(OBJ_DIR)/oomswap.bin
# P8.1 (browser.md §6): "POSIX torture" acceptance — 64-thread
# mutex/condvar churn, socketpair SCM_RIGHTS fd-pass loops, mmap/fault/
# free storms, exec/wait cycles, poll on many fds, memory high-water.
# TORTURE.BIN is 8.3-safe; MODE=soak (P8.2) feeds it the soak argument.
TORTURE_T_BIN = $(OBJ_DIR)/torture_test.bin
# L8 x64-loadfix lane (repro): a synthetic ~30 MB flat image (30,167,040
# bytes = 7365 x 4 KiB pages, just over the M4 JSC.BIN size) generated at
# build time.  BIG.BIN never executes; the v2 loader must be able to read
# + map it on x64 KVM without a kernel page fault.
BIG_BIN = $(OBJ_DIR)/big.bin
$(BIG_BIN):
	mkdir -p $(dir $@)
	python3 -c "import sys; sys.stdout.buffer.write(b'HO_BIGLOAD_30MB\n' * 1885440)" > $@
	@test -s $@ && echo "built $(BIG_BIN): $$(wc -c < $@) bytes"
# l3-icu-wire (browser L6): ICU 78.3 target acceptance.  ICUSMK.BIN is
# 8.3-safe and links the target ICU archive set data-FREE (libicuuc.a only:
# u_strlen + UTF iteration + ASCII u_tolower + u_errorName + u_getVersion;
# see docs/browser/icu-usage-note.md).  The archive is produced on demand
# by third_party/icu-78.3/build-target.sh (self-healing fetch -> host tools
# -> target configure/make -> link probe -> MANIFEST).
ICU_SMOKE_BIN = $(OBJ_DIR)/icusmk.bin
ERRNO_TEST_BIN = $(OBJ_DIR)/errtest.bin
# Phase F1 (browser.md): socket/select acceptance + deterministic select
# checks + SYS_GETRANDOM entropy (see main.c's KERNEL_MODE_TEST wave).
SOCK2TST_BIN = $(OBJ_DIR)/SOCK2TST.BIN
POLLTST_BIN = $(OBJ_DIR)/POLLTST.BIN
RANDTST_BIN = $(OBJ_DIR)/RANDTST.BIN
# blk-cache (docs/blk-cache.md): in-OS integration/benchmark test for the
# block-level read cache — integrity, hit accounting (sysinfo 9),
# concurrent readers+writer, warm/cold timing, memory pressure.
BLKTEST_BIN = $(OBJ_DIR)/BLKTEST.BIN
HELLO_BIN = $(OBJ_DIR)/hello.bin
DOOML_BIN = $(OBJ_DIR)/dooml.bin

SH_BIN = $(OBJ_DIR)/sh.bin
LS_BIN = $(OBJ_DIR)/ls.bin
CAT_BIN = $(OBJ_DIR)/cat.bin
GREP_BIN = $(OBJ_DIR)/grep.bin
# GNU grep 2.5.4 port: four core sources + the vendored lib subset they pull
# in (src/user/grep/config.h is the port's generated config header).
GREP_CORE_NAMES = grep search dfa kwset
GREP_GNULIB_NAMES = alloca closeout error exclude fnmatch hard-locale isdir obstack quotearg regex savedir stpcpy xmalloc xstrtol xstrtoumax
GREP_OBJS = $(addprefix $(OBJ_DIR)/grep_,$(addsuffix .o,$(GREP_CORE_NAMES))) $(addprefix $(OBJ_DIR)/grepg_,$(addsuffix .o,$(GREP_GNULIB_NAMES)))
LESS_BIN = $(OBJ_DIR)/less.bin
TAIL_BIN = $(OBJ_DIR)/tail.bin
HEAD_BIN = $(OBJ_DIR)/head.bin
SHELL_TEST_BIN = $(OBJ_DIR)/shtest.bin

PS_BIN = $(OBJ_DIR)/ps.bin
FREE_BIN = $(OBJ_DIR)/free.bin
UPTIME_BIN = $(OBJ_DIR)/uptime.bin
KILL_BIN = $(OBJ_DIR)/kill.bin
BASENAME_BIN = $(OBJ_DIR)/basename.bin
DIRNAME_BIN = $(OBJ_DIR)/dirname.bin
SEQ_BIN = $(OBJ_DIR)/seq.bin
EXPR_BIN = $(OBJ_DIR)/expr.bin
TESTGNU_BIN = $(OBJ_DIR)/testgnu.bin
CP_BIN = $(OBJ_DIR)/cp.bin
RM_BIN = $(OBJ_DIR)/rm.bin
# [inos-build-kernel] in-OS ustar extractor: /BUILD_KERNEL.SH unpacks the
# ::/SRC.TAR source payload with /TOOLS/TAR.BIN (src/user/tar.c).
TAR_BIN = $(OBJ_DIR)/tar.bin
MV_BIN = $(OBJ_DIR)/mv.bin
TOUCH_BIN = $(OBJ_DIR)/touch.bin
WC_BIN = $(OBJ_DIR)/wc.bin
SED_BIN = $(OBJ_DIR)/sed.bin
# GNU sed 4.8 port: seven core sources + the vendored gnulib subset they
# pull in (src/user/sed/config.h is the port's generated config header).
SED_CORE_NAMES = sed compile debug execute mbcs regexp utils
SED_GNULIB_NAMES = acl-errno-valid acl-internal basename-lgpl c-ctype c-strcasecmp c-strncasecmp close-stream closeout copy-acl dfa dirname-lgpl exitfail get-permissions localcharset localeinfo obstack progname qcopy-acl qset-acl quotearg set-acl set-permissions strverscmp version-etc version-etc-fsf xalloc-die xmalloc
SED_OBJS = $(addprefix $(OBJ_DIR)/sed_,$(addsuffix .o,$(SED_CORE_NAMES))) $(addprefix $(OBJ_DIR)/sedg_,$(addsuffix .o,$(SED_GNULIB_NAMES)))
# GNU nano 8.7 port: the editor's own sources (byte-identical to upstream
# except two HobbyOS-marked touch points), now built against the real
# ncursesw port (stage curses) instead of the old local shim.  The shim
# (src/user/nano/hb_curses.h + hb_curses.c) remains only for host tests.
NANO_SRC_NAMES = browser chars color cut files global help history move nano prompt rcfile search text utils winio
NANO_OBJS = $(addprefix $(OBJ_DIR)/nano_,$(addsuffix .o,$(NANO_SRC_NAMES)))
NANO_BIN = $(OBJ_DIR)/nano.bin
# Compact NES emulator (GB-035): HobbyOS shell (main.c) + pure-C core (nes.c).
NES_BIN = $(OBJ_DIR)/nes.bin
# GNU make 4.4.1 port: the upstream transcription in src/user/make/
# (byte-identical except the hand-pinned src/user/make/config.h +
# src/user/make/hb_stubs.c glue; see docs/selfhost/buildtools-audit.md S3
# and docs/gnu-ports.md).  MAKE_SRC_NAMES = the ported src/*.c core +
# the bundled glob/fnmatch + the glue.
MAKE_SRC_NAMES = ar arscan commands default dir expand file function getopt getopt1 guile hash implicit job load loadapi main misc output posixos read remake remote-stub rule shuffle signame strcache variable version vpath glob fnmatch hb_stubs
MAKE_OBJS = $(addprefix $(OBJ_DIR)/make_,$(addsuffix .o,$(MAKE_SRC_NAMES)))
MAKE_BIN = $(OBJ_DIR)/make.bin

# Selfhost W2 (mtools port, lane w2-mtools): GNU mtools 4.0.49 transcribed
# subset for the mcopy/mdel/mmd build-tools (L4 buildtools-audit §4).  The
# engine objects are the shared FAT/image closure both commands link; the
# per-tool main lives in mtools_port.c (upstream's single multicall main in
# mtools.c is deliberately NOT transcribed — it dispatches on argv[0] and
# references every tool, which does not fit HobbyOS's one-.BIN model).
MTOOLS_ENGINE_NAMES = buffer charsetConv codepages config copyfile device devices dirCache directory direntry dos2unix fat fat_free file file_name force_io hash init lba llong lockdev mainloop match mcopy mdel misc missFuncs mk_direntry mmd offset old_dos open_image partition patchlevel plain_io privileges remap signal stream streamcache strtonum swap tty unix2dos unixdir vfat
MTOOLS_ENGINE_OBJS = $(addprefix $(OBJ_DIR)/mtools_,$(addsuffix .o,$(MTOOLS_ENGINE_NAMES)))
MCOPY_BIN = $(OBJ_DIR)/mcopy.bin
MDEL_BIN = $(OBJ_DIR)/mdel.bin
MMD_BIN = $(OBJ_DIR)/mmd.bin

# GNU dosfstools 4.2 mkfs.fat port: four transcribed core sources plus the
# port's first-party blkdev/termios glue.  src/user/mkfs/config.h pins the
# HAVE_* feature set (docs/selfhost/buildtools-audit.md §5) and is force-
# included on every object so the upstream sources stay byte-identical.
MKFSFAT_SRC_NAMES = mkfs.fat common charconv device_info hb_blkdev
MKFSFAT_OBJS = $(addprefix $(OBJ_DIR)/mkfs_,$(addsuffix .o,$(MKFSFAT_SRC_NAMES)))
MKFSFAT_BIN = $(OBJ_DIR)/mkfsfat.bin
HEDGNU_BIN = $(OBJ_DIR)/hedgnu.bin
WCTEST_BIN = $(OBJ_DIR)/wc_test.bin
REGTEST_BIN = $(OBJ_DIR)/regex_test.bin
SEDTEST_BIN = $(OBJ_DIR)/sed_test.bin
GREPTEST_BIN = $(OBJ_DIR)/grep_test.bin
PIPEPROBE_BIN = $(OBJ_DIR)/pipeprobe.bin
SUBPRB_BIN = $(OBJ_DIR)/subprobe.bin
HEDTEST_BIN = $(OBJ_DIR)/head_test.bin
TAILGN_BIN = $(OBJ_DIR)/tailgnu.bin
CUT_BIN = $(OBJ_DIR)/cut.bin
CUTTEST_BIN = $(OBJ_DIR)/cut_test.bin
TR_BIN = $(OBJ_DIR)/tr.bin
TRTEST_BIN = $(OBJ_DIR)/tr_test.bin
PASTE_BIN = $(OBJ_DIR)/paste.bin
PASTE_T_BIN = $(OBJ_DIR)/paste_test.bin
FOLD_BIN = $(OBJ_DIR)/fold.bin
FOLDTEST_BIN = $(OBJ_DIR)/fold_test.bin
NL_BIN = $(OBJ_DIR)/nl.bin
NLTEST_BIN = $(OBJ_DIR)/nl_test.bin
COMM_BIN = $(OBJ_DIR)/comm.bin
COMMTEST_BIN = $(OBJ_DIR)/comm_test.bin
TSORT_BIN = $(OBJ_DIR)/tsort.bin
TSORT_T_BIN = $(OBJ_DIR)/tsort_test.bin
EXPAND_BIN = $(OBJ_DIR)/expand.bin
EXPAND_T_BIN = $(OBJ_DIR)/expand_test.bin
UNEXPAND_BIN = $(OBJ_DIR)/unexpand.bin
UNEXPAND_T_BIN = $(OBJ_DIR)/unexpand_test.bin
CKSUM_BIN = $(OBJ_DIR)/cksum.bin
CKSUM_T_BIN = $(OBJ_DIR)/cksum_test.bin
FATBIG_T_BIN = $(OBJ_DIR)/fatbig_test.bin
STAGE4K_T_BIN = $(OBJ_DIR)/stage4k_test.bin
LFN_T_BIN = $(OBJ_DIR)/lfn_test.bin
EXT2ROOT_BIN = $(OBJ_DIR)/ext2_root_test.bin
FSCKEXT4_BIN = $(OBJ_DIR)/fsck_ext4.bin
MD5SUM_BIN = $(OBJ_DIR)/md5sum.bin
MD5SUM_T_BIN = $(OBJ_DIR)/md5sum_test.bin
TAC_BIN = $(OBJ_DIR)/tac.bin
TACTEST_BIN = $(OBJ_DIR)/tac_test.bin
CMP_BIN = $(OBJ_DIR)/cmp.bin
CMPTEST_BIN = $(OBJ_DIR)/cmp_test.bin
TAILTEST_BIN = $(OBJ_DIR)/tail_test.bin
PROCCHLD_BIN = $(OBJ_DIR)/proc_child.bin
PROCTEST_BIN = $(OBJ_DIR)/proc_test.bin
# P5 (S3/S5): the signal-delivery/SIGRETURN/spawn_ex acceptance test and
# the spawn_ex child probe it spawns (BIN names: SIG_T.BIN, SPAWNEX.BIN).
SIGTEST_BIN = $(OBJ_DIR)/sig_test.bin
SPAWNEXCHILD_BIN = $(OBJ_DIR)/spawnex_child.bin
LKSTEST_BIN = $(OBJ_DIR)/lseek_test.bin
SORT_BIN = $(OBJ_DIR)/sort.bin
UNIQ_BIN = $(OBJ_DIR)/uniq.bin
PING_BIN = $(OBJ_DIR)/ping.bin
NC_BIN = $(OBJ_DIR)/nc.bin
IFCONFIG_BIN = $(OBJ_DIR)/ifconfig.bin
MONITOR_BIN = $(OBJ_DIR)/monitor.bin
MONITOR_TEST_BIN = $(OBJ_DIR)/monitort.bin
SHELL_TEST2_BIN = $(OBJ_DIR)/shtest2.bin
MKDIR_BIN = $(OBJ_DIR)/mkdir.bin
SHELL_TEST3_BIN = $(OBJ_DIR)/shtest3.bin
PONG_BIN = $(OBJ_DIR)/pong.bin
MILLIPEDE_BIN = $(OBJ_DIR)/millipede.bin
DOOM_BIN = $(OBJ_DIR)/doom.bin
# The IWAD the disk gets: ./doom1.wad if you fetched it, else the verified copy
# that tools/linux-doom/build-doom10.sh delivers.  Without one, EVERY Doom on the
# disk (native DOOM.BIN and the Linux ELF) starts and dies in W_InitFiles --
# measured as "selected doom in the applications menu and it does not work".
# The Linux-ELF Doom (id's linuxdoom-1.10 built for x86_64 Linux by
# tools/linux-doom/build-doom10.sh; see docs/doom-elf/REPORT.md).
DOOM_ELF_SRC = $(firstword $(wildcard obj/doom-linux/doom10.elf) \
                $(wildcard $(HOME)/hobbyos-doom/artifacts/doom10.elf))
DOOM_IWAD_SRC = $(firstword $(wildcard doom1.wad) \
                 $(wildcard obj/doom-linux/DOOM1.WAD) \
                 $(wildcard $(HOME)/hobbyos-doom/artifacts/DOOM1.WAD))
STARDUST_BIN = $(OBJ_DIR)/stardust.bin

# --- New desktop applications (10 GUI apps) ---
FILES_BIN = $(OBJ_DIR)/files.bin
CALC_BIN = $(OBJ_DIR)/calc.bin
XCALC_BIN = $(OBJ_DIR)/xcalc.bin
ANTFARM_BIN = $(OBJ_DIR)/antfarm.bin
XEYES_BIN = $(OBJ_DIR)/xeyes.bin
XNIBBLER_BIN = $(OBJ_DIR)/xnibbler.bin
CLOCK_BIN = $(OBJ_DIR)/clock.bin
SYSMON_BIN = $(OBJ_DIR)/sysmon.bin
HEX_BIN = $(OBJ_DIR)/hex.bin
TASKS_BIN = $(OBJ_DIR)/tasks.bin
FIND_BIN = $(OBJ_DIR)/find.bin
DIFF_BIN = $(OBJ_DIR)/diff.bin
NOTES_BIN = $(OBJ_DIR)/notes.bin
UNIT_BIN = $(OBJ_DIR)/unit.bin
DESKTOP_APP_NAMES = files calc clock hex tasks find diff notes unit
DESKTOP_APP_BINS = $(FILES_BIN) $(CALC_BIN) $(CLOCK_BIN) $(SYSMON_BIN) $(HEX_BIN) $(TASKS_BIN) $(FIND_BIN) $(DIFF_BIN) $(NOTES_BIN) $(UNIT_BIN)
# Common link objects for GUI applications (libc + allocator + toolkit + dialogs)
GUI_APP_OBJS = $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o $(OBJ_DIR)/user_gui.o $(OBJ_DIR)/user_dialog.o $(OBJ_DIR)/user_filedialog.o

# Default rule: build the target
all: $(TARGET)

# The final linking step
# Combine the objects to create the ELF binary.  The kernel ELF lives in the
# repo root under the shared name hobbyos.elf for BOTH arches, so a build
# switch (arm -> intel or back) would leave a stale cross-arch ELF that the
# disk.img recipe then objcopy's onto the wrong disk ("limine: invalid kernel
# image magic" at boot).  FORCE_ARCH makes this rule always run; the stamp
# check removes the stale ELF first, then we relink for the current ARCH.
.PHONY: FORCE_ARCH
FORCE_ARCH:
# .EXTRA_PREREQS (GNU make >= 4.3) keeps FORCE_ARCH out of `$^` (a plain
# prerequisite would be fed to ld.lld as an input file -- same trap as the
# linker-script dependency).
$(TARGET): .EXTRA_PREREQS = FORCE_ARCH
$(TARGET): $(OBJS)
	@if [ "$$(cat .arch-stamp 2>/dev/null)" != "$(ARCH)" ]; then rm -f $@; printf '%s' "$(ARCH)" > .arch-stamp; fi
	$(LD) $(LDFLAGS) -o $@ $^
ifeq ($(ARCH),intel)
	$(OBJCOPY) -I elf64-x86-64 -O elf32-i386 $@
endif

# Rule to compile .c files into .o files
$(OBJ_DIR)/%.o: $(SRC_DIR)/%.c src/include/*.h $(wildcard $(SRC_DIR)/nv/*.h) $(MODE_FILE)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

# C23 (-std=gnu23) enables `constexpr` constant declarations in the NVIDIA
# driver headers (`nv_drm.h`, `nv_priv.h`, `nv_core.h`, `nv_internal.h`) and
# translation units. Kernel files that include `nv_drm.h` or `nv_priv.h` on
# either architecture also compile with `-std=gnu23`.
$(OBJ_DIR)/fs.o $(OBJ_DIR)/linux_compat_fd.o $(OBJ_DIR)/linux_compat_sysfs_drm.o $(OBJ_DIR)/vm.o $(OBJ_DIR)/main.o: CFLAGS += -std=gnu23

ifeq ($(ARCH),intel)
$(OBJ_DIR)/nv_%.o: $(SRC_DIR)/nv/%.c $(wildcard $(SRC_DIR)/nv/*.h) src/include/*.h $(MODE_FILE)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(CFLAGS) -std=gnu23 -fno-strict-aliasing -I$(SRC_DIR)/nv -c $< -o $@
endif

# Generated constant: the on-image size of the UNEXPAND_T.BIN fixture.
# fat16_test asserts this size to prove a long 8.3-truncating name resolves to
# the REAL test binary and not to the shorter UNEXPAND.BIN.  The size moves
# with the toolchain and the architecture, so it is generated from the actual
# artifact at build time — the hardcoded constant rotted this way three times
# (each userland change that shifted the binary turned one or both arches red).
UNEXPAND_SIZE_HDR = $(OBJ_DIR)/unexpand_size_gen.h
$(UNEXPAND_SIZE_HDR): $(UNEXPAND_T_BIN)
	@mkdir -p $(OBJ_DIR)
	@printf '#define UNEXPAND_T_BIN_SIZE %s\n' "$$(wc -c < $< | tr -d ' ')" > $@
$(OBJ_DIR)/fat16_test.o: $(UNEXPAND_SIZE_HDR)
$(OBJ_DIR)/fat16_test.o: CFLAGS += -I$(OBJ_DIR)

# Rule to compile .s files into .o files
$(OBJ_DIR)/%.o: $(SRC_DIR)/%.s src/include/*.h
	@mkdir -p $(OBJ_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

# Rule to compile .c files from arch into .o files
$(OBJ_DIR)/%.o: $(ARCH_DIR)/%.c src/include/*.h src/include/arch/*.h $(MODE_FILE)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

# Rule to compile .s files from arch into .o files
$(OBJ_DIR)/%.o: $(ARCH_DIR)/%.s src/include/*.h src/include/arch/*.h
	@mkdir -p $(OBJ_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

# --- F1.5 (FPU): the deliberate -mgeneral-regs-only exception -----------
# arch/arm/fpu.s is the ONE kernel translation unit allowed to touch the
# FP/SIMD register file: saving/restoring q0-q31 + FPCR + FPSR is not
# expressible without it, and clang's assembler rejects those instructions
# outright when the restriction is in effect ("instruction requires:
# fp-armv8").  The file is lowercase .s, so the ASM_OBJS wildcard compiles
# and links it into the kernel like boot.s/setjmp.s; this explicit target
# (which GNU make prefers over the pattern rule above) is the ONLY build
# path that drops the flag — and it drops it for hand-written assembly
# only, so no kernel C codegen gains FP/SIMD access.
ifeq ($(ARCH),arm)
$(OBJ_DIR)/fpu.o: $(ARCH_DIR)/fpu.s src/include/*.h src/include/arch/*.h
	@mkdir -p $(OBJ_DIR)
	$(CC) $(filter-out -mgeneral-regs-only,$(CFLAGS)) -c $< -o $@
endif

# Rule to compile user objects
$(OBJ_DIR)/user_%.o: src/user/%.c src/user_include/*.h src/user_include/graphics/*.h src/include/*.h
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/mem_test.o: src/user/mem_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR) 
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/file_io_test.o: src/user/file_io_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR) 
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/console.o: src/user/console.c $(USER_LIBC) $(USER_HDRS) $(MODE_FILE)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/fork_test.o: src/user/fork_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/spawn_test.o: src/user/spawn_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/heap_test.o: src/user/heap_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/graphics_test.o: src/user/graphics_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/smp_test.o: src/user/smp_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/sched_test.o: src/user/sched_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/user_pipe_test.o: src/user/pipe_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/stress_test.o: src/user/stress_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

# F1.5: floating-point bring-up test (src/user/fpu_test.c) — built like the
# other *_test binaries; USER_CFLAGS no longer restrict user FP/SIMD on
# either arch (ARM drops -mgeneral-regs-only; intel drops the -mno-sse
# family), so float/double ops compile to real FP instructions.
$(OBJ_DIR)/fpu_test.o: src/user/fpu_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

# GX (docs/graphics-accel.md): the framebuffer present benchmark.
$(OBJ_DIR)/gfxbench.o: src/user/gfxbench.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

# GB-045: pure burst-per-flush stats shared by GFXBENCH and its host test.
$(OBJ_DIR)/gfx_stats.o: src/user/gfx_stats.c src/user/gfx_stats.h $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

# P3.2: transcendental acceptance (crt0 + libc.a, the sysroot link path the
# ICU probe uses).  USER_CFLAGS allows FP in user code since F1.5.
# NOTE: user_math_test.o (not math_test.o) -- src/kernel/math_test.c owns
# obj/<arch>/math_test.o via the kernel wildcard, and one path, one recipe.
$(OBJ_DIR)/user_math_test.o: src/user/math_test.c $(OBJ_DIR)/libc.a $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(MATH_T_BIN): $(OBJ_DIR)/user_math_test.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/math_test.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/math_test.elf $(MATH_T_BIN)

# Phase F1 user acceptance programs (browser.md).
$(OBJ_DIR)/sock2_test.o: src/user/sock2_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/poll_test.o: src/user/poll_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/rand_test.o: src/user/rand_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/blktest.o: src/user/blktest.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/user_graphics.o: src/user/graphics/graphics.c $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/user_window.o: src/user/graphics/window.c $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

# X11 support library (src/user/x11/): shared by XCALC.BIN and future
# X11 apps.  The library's own headers live under src/user/x11/include.
$(OBJ_DIR)/x11_%.o: src/user/x11/%.c src/user/x11/*.h src/user/x11/include/X11/*.h $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(X11_INC) -c $< -o $@

$(OBJ_DIR)/desktop.o: src/user/desktop.c $(USER_LIBC) src/user_include/*.h src/user_include/graphics/*.h
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/games_scan.o: src/user/games_scan.c $(USER_LIBC) src/user_include/*.h
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/editor.o: src/user/editor.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/user_dialog.o: src/user/dialog.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/user_filedialog.o: src/user/filedialog.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/user_editor_test.o: src/user/editor_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/user_net_test.o: src/user/net_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

# F2.2/F2.3 resolver + DNSTST: OBJECT-ONLY rules (no .bin/disk.img/main.c
# wiring yet).  DNSTST.BIN is wired at integration once the net lane's
# syscalls + sysinfo(4).dns land; src/user/dns_test.c's header comment
# carries the exact steps.
$(OBJ_DIR)/user_resolv.o: src/user/resolv.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/user_dns_test.o: src/user/dns_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/user_desktop_test_wrapper.o: src/user/desktop.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -Dmain=desktop_main -DDESKTOP_TEST_WRAPPER -c $< -o $@

$(MEM_TEST_BIN): $(OBJ_DIR)/mem_test.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/memtest.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/memtest.elf $(MEM_TEST_BIN)

$(FILE_IO_BIN): $(OBJ_DIR)/file_io_test.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/fileio_test.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/fileio_test.elf $(FILE_IO_BIN)

$(CONSOLE_BIN): $(OBJ_DIR)/console.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/console.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/console.elf $(CONSOLE_BIN)

$(FORK_TEST_BIN): $(OBJ_DIR)/fork_test.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/fork_test.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/fork_test.elf $(FORK_TEST_BIN)

$(HEAP_TEST_BIN): $(OBJ_DIR)/heap_test.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o $(OBJ_DIR)/libc_mman.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/heap_test.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/heap_test.elf $(HEAP_TEST_BIN)

$(SPAWN_TEST_BIN): $(OBJ_DIR)/spawn_test.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/spawn_test.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/spawn_test.elf $(SPAWN_TEST_BIN)

$(GRAPHICS_TEST_BIN): $(OBJ_DIR)/graphics_test.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_graphics.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/graphics_test.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/graphics_test.elf $(GRAPHICS_TEST_BIN)

# rp-w (docs/browser/render-pipeline.md Design 1): the wsurf window-surface
# render-confinement tests.  src/user/wsurf_test.c shares one source between
# the host build (-DHOST_TEST) and this device bin; it needs only libc (for
# print/exit) + the wsurf object -- no real framebuffer, it tests the layer
# against a private canary buffer.
$(OBJ_DIR)/wsurf_test.o: src/user/wsurf_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/user_wsurf.o: src/user/graphics/wsurf.c $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(WSRF_T_BIN): $(OBJ_DIR)/wsurf_test.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_wsurf.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/wsurf_test.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/wsurf_test.elf $(WSRF_T_BIN)

$(SMP_TEST_BIN): $(OBJ_DIR)/smp_test.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/smp_test.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/smp_test.elf $(SMP_TEST_BIN)

$(SCHED_TEST_BIN): $(OBJ_DIR)/sched_test.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/sched_test.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/sched_test.elf $(SCHED_TEST_BIN)

$(PIPETEST_BIN): $(OBJ_DIR)/user_pipe_test.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/pipe_test.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/pipe_test.elf $(PIPETEST_BIN)

$(STRESS_TEST_BIN): $(OBJ_DIR)/stress_test.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/stress.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/stress.elf $(STRESS_TEST_BIN)

$(FPU_T_BIN): $(OBJ_DIR)/fpu_test.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/fpu_test.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/fpu_test.elf $(FPU_T_BIN)

$(GFXBENCH_BIN): $(OBJ_DIR)/gfxbench.o $(OBJ_DIR)/gfx_stats.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/gfxbench.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/gfxbench.elf $(GFXBENCH_BIN)

$(SOCK2TST_BIN): $(OBJ_DIR)/sock2_test.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/sock2_test.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/sock2_test.elf $(SOCK2TST_BIN)

$(POLLTST_BIN): $(OBJ_DIR)/poll_test.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/poll_test.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/poll_test.elf $(POLLTST_BIN)

# GB-086: negative control variant of the POLLTST select-timeout check, built
# with -DPOLLTST_BROKEN_SELECT (the 100ms timeout select is replaced by a
# zero-timeout select that returns immediately, ~0ms).  The >=85ms elapsed
# check MUST therefore FAIL — this proves the gate cannot be painted green by a
# broken select.  wabi: measured in-guest, ARM T3_SMP=1 → elapsed_ms=0, FAIL.
# The DOS name is POLLBRK.BIN (8.3-legal; POLLTSTBRK.BIN is 11 chars and FAT
# truncates it to a 0-byte POLLTSTB.BIN on disk.img — see GB-086-V RED).
POLLTSTBRK_BIN = $(OBJ_DIR)/POLLBRK.BIN
$(OBJ_DIR)/poll_test_brk.o: src/user/poll_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -DPOLLTST_BROKEN_SELECT -c src/user/poll_test.c -o $@
$(POLLTSTBRK_BIN): $(OBJ_DIR)/poll_test_brk.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/poll_test_brk.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/poll_test_brk.elf $(POLLTSTBRK_BIN)

$(RANDTST_BIN): $(OBJ_DIR)/rand_test.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/rand_test.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/rand_test.elf $(RANDTST_BIN)

$(BLKTEST_BIN): $(OBJ_DIR)/blktest.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/blktest.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/blktest.elf $(BLKTEST_BIN)

$(DNSTST_BIN): $(OBJ_DIR)/user_dns_test.o $(OBJ_DIR)/user_resolv.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/dns_test.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/dns_test.elf $(DNSTST_BIN)

# l8-netfix repro app (TX/console + RX-NUL); see src/user/netfix_test.c.
$(OBJ_DIR)/user_netfix_test.o: src/user/netfix_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(NETFIX_BIN): $(OBJ_DIR)/user_netfix_test.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/netfix_test.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/netfix_test.elf $(NETFIX_BIN)

# --- F2.4 (browser.md §6): minimal C++ runtime + smoke -------------------
# cxxrt.cpp is the runtime (operator new/delete, __cxa_guard_*, __cxa_atexit
# /__cxa_finalize, __cxa_pure_virtual, __dso_handle); it is archived into
# libc.a below, so crt0-style C++ programs pick it up on demand.  The smoke
# test proves the whole path (crt0 walks .init_array, static ctors run,
# guards fire, delete goes through the runtime) on both arches.
$(OBJ_DIR)/cxxrt.o: src/libc/src/cxxrt.cpp src/libc/include/cxxrt.h $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CXX) $(CXX_USER_FLAGS) -c $< -o $@

$(OBJ_DIR)/cxx_smoke.o: src/user/cxx_smoke.cpp $(USER_LIBC) $(USER_HDRS) src/libc/include/cxxrt.h
	@mkdir -p $(OBJ_DIR)
	$(CXX) $(CXX_USER_FLAGS) -c $< -o $@

$(CXXSMOKE_BIN): $(OBJ_DIR)/cxx_smoke.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/cxx_smoke.elf $(OBJ_DIR)/cxx_smoke.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/cxx_smoke.elf $(CXXSMOKE_BIN)

# --- P3 (browser.md §6): libc++ acceptance -------------------------------
# cxx_t.cpp uses <vector> <string> <map> <unordered_map> <algorithm>
# <memory> <atomic> <thread> <mutex> <condition_variable> <chrono>
# <sstream> from the vendored libc++, threads/mutex/cond from libc.a's
# pthread.c, and prints "name : PASS" lines per check.
# These TUs compile against the vendored headers, so their prerequisite is a
# real file of the fetched tree (not the bare .fetched-ok marker): a deleted
# tree under an up-to-date marker would otherwise pass make's timestamp check
# and the compile would hit the missing <algorithm>/<typeinfo> headers.  The
# $(LIBCXX_INCLUDE)/% guard below shares the marker-invalidation recipe with
# the source-pattern guards further down.
$(OBJ_DIR)/cxx_t.o: src/user/cxx_t.cpp $(USER_LIBC) $(USER_HDRS) $(LIBCXX_INCLUDE)/algorithm $(LIBCXX_VENDOR)/sources.txt
	@mkdir -p $(OBJ_DIR)
	$(CXX) $(CXX_LIBCXX_USER_FLAGS) -c $< -o $@

$(CXX_T_BIN): $(OBJ_DIR)/cxx_t.o $(OBJ_DIR)/libcxx.a $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/cxx_t.elf $(OBJ_DIR)/cxx_t.o $(OBJ_DIR)/libcxx.a $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/cxx_t.elf $(CXX_T_BIN)

# l3-rtti (browser.md §6/L6): RTTI acceptance for the libc++abi cast
# machinery.  The program compiles -frtti (the ICU consumption mode) and
# links libcxx.a, whose class-B objects define the four symbols the ICU link
# probe reported (__dynamic_cast + the __*_class_type_info vtables).  See
# src/user/cxx_rtti_t.cpp for the battery; RTTI_T.BIN is 8.3-safe.
$(OBJ_DIR)/cxx_rtti_t.o: src/user/cxx_rtti_t.cpp $(USER_LIBC) $(USER_HDRS) $(LIBCXX_INCLUDE)/typeinfo $(LIBCXX_VENDOR)/sources.txt
	@mkdir -p $(OBJ_DIR)
	$(CXX) $(CXX_RTTI_USER_FLAGS) -c $< -o $@

$(CXX_RTTI_T_BIN): $(OBJ_DIR)/cxx_rtti_t.o $(OBJ_DIR)/libcxx.a $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/rtti_t.elf $(OBJ_DIR)/cxx_rtti_t.o $(OBJ_DIR)/libcxx.a $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/rtti_t.elf $(CXX_RTTI_T_BIN)

# The vendored libc++ + libc++abi static archive (one per arch).  Built by
# third_party/libcxx-21.1.8/build-target.sh from sources.txt with the
# committed __config_site; the extracted upstream tree is fetched by
# fetch.sh (Skia vendor recipe) and is gitignored.
$(OBJ_DIR)/libcxx.a: $(LIBCXX_VENDOR)/build-target.sh $(LIBCXX_VENDOR)/sources.txt $(LIBCXX_VENDOR)/config/__config_site
	@mkdir -p $(OBJ_DIR)
	bash $(LIBCXX_VENDOR)/build-target.sh --arch $(ARCH) --objdir $(OBJ_DIR)/libcxx --out $@

# --- l3-icu-wire (browser L6): ICU 78.3 target archives + smoke ----------
# build-target.sh is the single entry point (fetch -> host tools -> target
# configure/make -> nm spot-check -> link probe -> MANIFEST).  It self-heals
# every gitignored piece (tarball, extracted src/, host buildroot, objdir),
# so the committed scripts are the ONLY prerequisites a fresh checkout
# needs; MANIFEST.txt is the evidence file (probe status + archive hashes).
# Additive by design: this lane touches no other build step.
ICU_DIR = third_party/icu-78.3
ICU_MANIFEST = $(OBJ_DIR)/icu/MANIFEST.txt
# configure's link tests need a driver that emits ELF.  On macOS clang hands
# every x86_64-none-elf link to /usr/bin/gcc (Apple's clang shim), which drives
# the Mach-O linker and dies on the ELF flags; the repo's cc-x86-none-elf.sh
# compiles with clang and links with ld.lld directly, which is the same recipe
# the rest of the userland build uses.  Linux keeps $(CC)/$(CXX) untouched.
ICU_CC = $(if $(filter macos,$(OS)),$(CURDIR)/tools/cc-x86-none-elf.sh,$(CC))
ICU_CXX = $(if $(filter macos,$(OS)),$(CURDIR)/tools/cc-x86-none-elf.sh,$(CXX))

$(ICU_MANIFEST): $(ICU_DIR)/build-target.sh $(ICU_DIR)/fetch.sh $(ICU_DIR)/build-host.sh $(ICU_DIR)/config/mh-unknown $(ICU_DIR)/data-filter-en.json $(ICU_DIR)/probe/icu_target_probe.cpp
	@mkdir -p $(OBJ_DIR)/icu
	CC="$(ICU_CC)" CXX="$(ICU_CXX)" bash $(ICU_DIR)/build-target.sh --arch $(ARCH)

# Guard against a hand-deleted archive under an up-to-date MANIFEST: the
# script re-stages the archives and rewrites the manifest (~1s warm).
$(OBJ_DIR)/icu/libicuuc.a: $(ICU_MANIFEST)
	@test -f $@ || CC="$(ICU_CC)" CXX="$(ICU_CXX)" bash $(ICU_DIR)/build-target.sh --arch $(ARCH)

# The smoke TU compiles against the extracted ICU headers (gitignored,
# created by the manifest rule) with the house user flags;
# -ffunction-sections + the link's --gc-sections keep the image far below
# the 1 MB user-image loader cap (program_loader.c MAX_PROGRAM_SIZE).
# The TU's prerequisite is a real header of the fetched tree, not the bare
# MANIFEST evidence file: a hand-deleted src/ tree under an up-to-date
# MANIFEST would otherwise skip the rebuild and the compile would hit the
# missing <unicode/utypes.h>.  The guard invalidates the MANIFEST so
# build-target.sh self-heals (fetch -> extract -> reconfigure -> rewrite).
$(ICU_DIR)/src/source/common/unicode/utypes.h: $(ICU_MANIFEST)
	@test -f $@ || { rm -f $(ICU_MANIFEST); CC="$(ICU_CC)" CXX="$(ICU_CXX)" bash $(ICU_DIR)/build-target.sh --arch $(ARCH); test -f $@; }

$(OBJ_DIR)/icu_smoke.o: src/user/icu_smoke.c $(USER_LIBC) $(USER_HDRS) $(ICU_MANIFEST) $(ICU_DIR)/src/source/common/unicode/utypes.h
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -ffunction-sections -I$(ICU_DIR)/src/source/common -I$(ICU_DIR)/src/source/i18n -c $< -o $@

$(ICU_SMOKE_BIN): $(OBJ_DIR)/icu_smoke.o $(OBJ_DIR)/crt0.o $(OBJ_DIR)/icu/libicuuc.a $(OBJ_DIR)/libcxx.a $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start --gc-sections -o $(OBJ_DIR)/icusmk.elf $(OBJ_DIR)/icu_smoke.o $(OBJ_DIR)/crt0.o $(OBJ_DIR)/icu/libicuuc.a $(OBJ_DIR)/libcxx.a $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/icusmk.elf $(ICU_SMOKE_BIN)

$(ERRNO_TEST_BIN): $(OBJ_DIR)/user_errno_test.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/errno_test.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/errno_test.elf $(ERRNO_TEST_BIN)

# --- libc sysroot (Phase 0, posix.md §2.3) ------------------------------
# crt0.o provides the main(argc, argv) entry convention; libc.a is the
# archive new POSIX-style ports link against (crt0 + libc + malloc).
$(OBJ_DIR)/crt0.o: src/libc/crt0.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

# Phase 1: src/libc/src/*.c are archived into libc.a (pattern rule, both
# arches since OBJ_DIR varies). Private headers (src/libc/src/*.h) are
# included in the dependencies so internal changes rebuild the objects.
$(OBJ_DIR)/libc_%.o: src/libc/src/%.c $(USER_HDRS) src/libc/src/*.h
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

# math.c's double-double kernels (Dekker/Veltkamp two_product, the
# compensated division, the Cody-Waite reduction residuals) are only
# exact under strictly-rounded operations: a fused multiply-add in any of
# those expressions breaks the error term.  Scope the flag to this one
# object rather than changing USER_CFLAGS for every libc TU.
$(OBJ_DIR)/libc_math.o: src/libc/src/math.c $(USER_HDRS) src/libc/src/*.h
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -ffp-contract=off -c $< -o $@

# The P3.2 gap-fills use long double (strtold/strtof's widening casts, the
# %Lf scanner path): on aarch64 clang lowers those to the binary128
# compiler-rt builtins.  libc.a carries exactly the three that its members
# reference so plain C programs (basename, sed, ...) link; libcxx.a carries
# the full set for the C++ side.  x86_64 lowers long double to x87 and the
# objects are simply unreferenced there.  Sources come from the pinned
# vendor tree (fetch.sh self-heals if it is missing).
LIBC_BUILTIN_SRCS = extenddftf2.c trunctfdf2.c trunctfsf2.c
LIBC_BUILTIN_OBJS = $(addprefix $(OBJ_DIR)/builtins/,$(LIBC_BUILTIN_SRCS:.c=.o))
$(LIBCXX_VENDOR)/.fetched-ok: $(LIBCXX_VENDOR)/fetch.sh $(LIBCXX_VENDOR)/anchors.sha256
	@bash $(LIBCXX_VENDOR)/fetch.sh

# Header guard (mirror of the source guards below): any TU that includes
# vendored libc++ headers depends on a concrete file of the fetched tree.
# The marker is only trusted once a real extracted header exists under it, so
# a hand-deleted tree (which would otherwise leave .fetched-ok stale and make
# skip the fetch) is restored here instead of failing the later #include.
$(LIBCXX_INCLUDE)/%: $(LIBCXX_VENDOR)/.fetched-ok
	@test -f $@ || { rm -f $(LIBCXX_VENDOR)/.fetched-ok; bash $(LIBCXX_VENDOR)/fetch.sh; test -f $@; }

# The header pattern builds the TUs' prerequisites; like the source patterns
# below, keep the extracted headers in place across builds.
.SECONDARY: $(LIBCXX_INCLUDE)/algorithm $(LIBCXX_INCLUDE)/typeinfo

# On a fresh checkout the source does not exist yet.  make only accepts a
# pattern rule as "makeable" when it has a recipe (an empty-recipe pattern is
# rejected during the implicit-rule search, before fetch.sh could run -- it
# reports "No rule to make target 'obj/<arch>/builtins/<x>.o', needed by
# libc.a").  So the source pattern carries a guard recipe.  The marker is
# invalidated first: fetch.sh early-exits when the marker + tree verify, so a
# tree that is merely missing one file would otherwise never be restored (and
# the recipe would succeed silently without creating it).  The trailing
# test -f turns that into a loud failure.
$(LIBCXX_ROOT)/compiler-rt/lib/builtins/%.c: $(LIBCXX_VENDOR)/.fetched-ok
	@test -f $@ || { rm -f $(LIBCXX_VENDOR)/.fetched-ok; bash $(LIBCXX_VENDOR)/fetch.sh; test -f $@; }

# The fetched sources are built via the pattern above, so make classifies them
# as intermediate files and deletes them after use; .SECONDARY keeps them in
# place so a later rebuild does not re-extract the tree.
.SECONDARY: $(addprefix $(LIBCXX_ROOT)/compiler-rt/lib/builtins/,$(LIBC_BUILTIN_SRCS))

# Same guard for the libcxxabi sources the HOST RTTI test compiles
# (obj/host_rtti_*.o below): on a fresh checkout the file does not exist yet,
# so the pattern rule must carry a recipe, invalidate the marker BEFORE
# fetching and fail loudly (see the note above).  .SECONDARY again keeps the
# fetched sources in place across builds.
$(LIBCXX_ROOT)/libcxxabi/src/%.cpp: $(LIBCXX_VENDOR)/.fetched-ok
	@test -f $@ || { rm -f $(LIBCXX_VENDOR)/.fetched-ok; bash $(LIBCXX_VENDOR)/fetch.sh; test -f $@; }

RTTI_HOST_VENDOR_SRCS = libcxxabi/src/private_typeinfo.cpp libcxxabi/src/stdlib_typeinfo.cpp libcxxabi/src/stdlib_exception.cpp
.SECONDARY: $(addprefix $(LIBCXX_ROOT)/,$(RTTI_HOST_VENDOR_SRCS))

$(OBJ_DIR)/builtins/%.o: $(LIBCXX_ROOT)/compiler-rt/lib/builtins/%.c $(LIBCXX_VENDOR)/.fetched-ok
	@mkdir -p $(OBJ_DIR)/builtins
	$(CC) $(USER_CFLAGS) -c $< -o $@

# icewm.md M2 (lane xlibs-core): <arpa/inet.h>/<netdb.h>,
# uname/gethostname, POSIX select (hb_select_posix) for the X11 client stack.  A separate prerequisite-only
# rule: the recipe's $^ picks these up without touching the line below.
LIBC_X11_OBJS = $(OBJ_DIR)/libc_inet.o $(OBJ_DIR)/libc_utsname.o $(OBJ_DIR)/libc_select_posix.o
$(OBJ_DIR)/libc.a: $(LIBC_X11_OBJS)

# icewm.md M2 (lane xlibs-ext): rmdir() over SYS_RMDIR (fontconfig) and the
# frexp/ldexp/scalbn families (libpng via freetype/Xft).  Same
# prerequisite-only pattern as LIBC_X11_OBJS above.
LIBC_X11EXT_OBJS = $(OBJ_DIR)/libc_fsext.o $(OBJ_DIR)/libc_math_ext.o
$(OBJ_DIR)/libc.a: $(LIBC_X11EXT_OBJS)
# ...plus the rest of compiler-rt's binary128 soft-float set: on aarch64
# `long double` is IEEE quad, so any long double arithmetic in ported C
# (fontconfig's fcfreetype.c: twips / 20.0L) needs __divtf3/__floatunsitf...
# LIBC_BUILTIN_SRCS (above) already carries the conversions libc++ needed.
LIBC_X11EXT_BUILTIN_SRCS = addtf3.c subtf3.c multf3.c divtf3.c comparetf2.c extendsftf2.c \
  floatsitf.c floatunsitf.c floatditf.c floatunditf.c fixtfsi.c fixtfdi.c fixunstfsi.c fixunstfdi.c
LIBC_X11EXT_BUILTIN_OBJS = $(addprefix $(OBJ_DIR)/builtins/,$(LIBC_X11EXT_BUILTIN_SRCS:.c=.o))
$(OBJ_DIR)/libc.a: $(LIBC_X11EXT_BUILTIN_OBJS)
.SECONDARY: $(addprefix $(LIBCXX_ROOT)/compiler-rt/lib/builtins/,$(LIBC_X11EXT_BUILTIN_SRCS))

$(OBJ_DIR)/libc.a: $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o $(OBJ_DIR)/crt0.o $(OBJ_DIR)/cxxrt.o $(OBJ_DIR)/libc_pthread.o $(OBJ_DIR)/libc_string.o $(OBJ_DIR)/libc_ctype.o $(OBJ_DIR)/libc_stdlib.o $(OBJ_DIR)/libc_stdio.o $(OBJ_DIR)/libc_file.o $(OBJ_DIR)/libc_getopt.o $(OBJ_DIR)/libc_error.o $(OBJ_DIR)/libc_stat.o $(OBJ_DIR)/libc_signal.o $(OBJ_DIR)/libc_mman.o $(OBJ_DIR)/libc_regex.o $(OBJ_DIR)/libc_langinfo.o $(OBJ_DIR)/libc_wchar.o $(OBJ_DIR)/libc_wctype.o $(OBJ_DIR)/libc_locale.o $(OBJ_DIR)/libc_selinux.o $(OBJ_DIR)/libc_dirent.o $(OBJ_DIR)/libc_time.o $(OBJ_DIR)/libc_time_math.o $(OBJ_DIR)/libc_libgen.o $(OBJ_DIR)/libc_realpath.o $(OBJ_DIR)/libc_xlocale.o $(OBJ_DIR)/libc_strtod.o $(OBJ_DIR)/libc_strftime.o $(OBJ_DIR)/libc_math.o $(OBJ_DIR)/libc_pwd.o $(OBJ_DIR)/libc_setjmp.o $(OBJ_DIR)/libc_dlfcn.o $(OBJ_DIR)/libc_resource.o $(OBJ_DIR)/libc_statvfs.o $(OBJ_DIR)/libc_syscall.o $(OBJ_DIR)/libc_ioctl.o $(OBJ_DIR)/libc_socket.o $(OBJ_DIR)/libc_termios.o $(OBJ_DIR)/libc_semaphore.o $(OBJ_DIR)/libc_pathconf.o $(OBJ_DIR)/libc_pread.o $(OBJ_DIR)/libc_spawn.o $(OBJ_DIR)/libc_flock.o $(OBJ_DIR)/libc_tempnam.o $(OBJ_DIR)/libc_execl.o $(OBJ_DIR)/libc_privilege.o $(OBJ_DIR)/libc_stack_chk.o $(OBJ_DIR)/libc_iconv.o $(OBJ_DIR)/libc_libintl.o $(OBJ_DIR)/libc_nameser.o $(OBJ_DIR)/libc_fnmatch.o $(OBJ_DIR)/libc_netif.o $(OBJ_DIR)/libc_rt_compat.o $(OBJ_DIR)/libc_sysvipc.o $(OBJ_DIR)/libc_mathf.o $(OBJ_DIR)/libc_err.o $(LIBC_BUILTIN_OBJS)
	$(AR) rcs $@.$$$$ $^ && mv -f $@.$$$$ $@
# ^ Publishes the archive ATOMICALLY (build to a pid-suffixed temp, then rename).
#   `ar rcs $@ $^` updates in place, which is only safe while nobody reads the
#   archive.  Cold parallel builds break that assumption: third_party/icu-78.3/
#   build-target.sh:201 runs a NESTED `make obj/$(ARCH)/libc.a` when the archive
#   does not exist yet, so the outer `make -jN` and that inner make write the
#   same file at once and every concurrent ld.lld reports
#     "obj/intel/libc.a: Archive::children failed: truncated or malformed
#      archive (offset to next archive member past the end ...)"
#   (measured on linuxci, 48-core -j32 cold build, 2026-11-10).  With rename, a
#   reader sees either the previous complete archive or the new complete one.
#   Same number of archive builds, no ordering assumption on ICU's recursion.

# --- HELLO demo (Phase 0 gate): a main(argc, argv) program built against
# crt0.o + libc.a, proving the sysroot link path end to end. -e _start is
# redundant with linker.ld's ENTRY(_start) but pins the archive pull. ---
$(HELLO_BIN): $(OBJ_DIR)/hello.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/hello.elf $(OBJ_DIR)/hello.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/hello.elf $(HELLO_BIN)

# DOOML.BIN: point the Linux-ELF Doom at the server's depth-8 screen (:0.1) and
# hand over to it.  See src/user/doomlaunch.c for why the screen exists.
$(DOOML_BIN): $(OBJ_DIR)/doomlaunch.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/doomlaunch.elf $(OBJ_DIR)/doomlaunch.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/doomlaunch.elf $(DOOML_BIN)

$(OBJ_DIR)/doomlaunch.o: src/user/doomlaunch.c $(USER_LIBC) $(USER_HDRS) src/libc/crt0.c
	$(CC) $(USER_CFLAGS) -c src/user/doomlaunch.c -o $(OBJ_DIR)/doomlaunch.o

$(OBJ_DIR)/hello.o: src/user/hello.c $(USER_LIBC) $(USER_HDRS) src/libc/crt0.c
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

# --- SELFHOST driver (self-hosting wave-2 harness, acceptance.md §5): the
# in-OS acceptance build driver.  Sources live in src/user/selfhost/; links
# crt0 + libc.a like the hello demo.  Installed on the boot disk root as
# SELFHOST.BIN (see the disk.img recipe). ---
SELFHOST_BIN = $(OBJ_DIR)/selfhost.bin
$(OBJ_DIR)/selfhost.o: src/user/selfhost/selfhost.c $(USER_LIBC) $(USER_HDRS) src/libc/crt0.c
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@
$(SELFHOST_BIN): $(OBJ_DIR)/selfhost.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/selfhost.elf $(OBJ_DIR)/selfhost.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/selfhost.elf $(SELFHOST_BIN)

# Fresh coreutils-parity utilities: basename, dirname, seq, expr, test.
# These are hand-written POSIX programs (not vendored GNU sources); they
# link crt0 + libc.a like the hello smoke test.
define parity_bin
$(1)_BIN = $$(OBJ_DIR)/$(2).bin
$$(OBJ_DIR)/$(2).o: src/user/$(2).c $$(USER_LIBC) $$(USER_HDRS) src/libc/crt0.c
	@mkdir -p $$(OBJ_DIR)
	$$(CC) $$(USER_CFLAGS) -c $$< -o $$@
$$(OBJ_DIR)/$(2).bin: $$(OBJ_DIR)/$(2).o $$(OBJ_DIR)/libc.a
	$$(LD) -T src/user/linker.ld -e _start -o $$(OBJ_DIR)/$(2).elf $$(OBJ_DIR)/$(2).o $$(OBJ_DIR)/libc.a
	$$(OBJCOPY) -O binary $$(OBJ_DIR)/$(2).elf $$@
endef
$(eval $(call parity_bin,BASENAME,basename))
$(eval $(call parity_bin,DIRNAME,dirname))
$(eval $(call parity_bin,SEQ,seq))
$(eval $(call parity_bin,EXPR,expr))
$(eval $(call parity_bin,TESTGNU,testgnu))

# P1: threads + TLS acceptance (crt0 + libc.a; late wave positions).  The
# crt0 dependency keeps the TLS bootstrap rebuild honest.
$(OBJ_DIR)/thrd_test.o: src/user/thrd_test.c $(USER_LIBC) $(USER_HDRS) src/libc/crt0.c
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@
$(THRD_T_BIN): $(OBJ_DIR)/thrd_test.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/thrd_test.elf $(OBJ_DIR)/thrd_test.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/thrd_test.elf $(THRD_T_BIN)
$(OBJ_DIR)/tls_test.o: src/user/tls_test.c $(USER_LIBC) $(USER_HDRS) src/libc/crt0.c
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@
$(TLS_T_BIN): $(OBJ_DIR)/tls_test.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/tls_test.elf $(OBJ_DIR)/tls_test.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/tls_test.elf $(TLS_T_BIN)
$(OBJ_DIR)/sysstat_test.o: src/user/sysstat_test.c $(USER_LIBC) $(USER_HDRS) src/include/sysstat.h src/libc/crt0.c
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@
$(SYSSTAT_T_BIN): $(OBJ_DIR)/sysstat_test.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/sysstat_test.elf $(OBJ_DIR)/sysstat_test.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/sysstat_test.elf $(SYSSTAT_T_BIN)
$(SYSSTAT_T_BIN): .EXTRA_PREREQS += src/user/linker.ld
disk.img: $(SYSSTAT_T_BIN)

# L8 WK-1 (WebKit JSC shell libc/OS prerequisites): same crt0 + libc.a link
# as THRD_T/TLS_T.  WK1C_T.BIN asserts the clocks (SYS_GETTIME row 87),
# getentropy, sched_yield, sched_get_priority_min/max, isatty and the
# pthread stack-bounds exposure (pthread_getattr_np over SYS_GETSTACK
# row 88).
WK1C_T_BIN = $(OBJ_DIR)/WK1C_T.BIN
$(OBJ_DIR)/wk1c_test.o: src/user/wk1c_test.c $(USER_LIBC) $(USER_HDRS) src/libc/crt0.c
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@
$(WK1C_T_BIN): $(OBJ_DIR)/wk1c_test.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/wk1c_test.elf $(OBJ_DIR)/wk1c_test.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/wk1c_test.elf $(WK1C_T_BIN)

# P4: AF_UNIX IPC acceptance (crt0 + libc.a like THRD_T; forks children, so
# it runs late in the wave).
$(OBJ_DIR)/ipc_test.o: src/user/ipc_test.c $(USER_LIBC) $(USER_HDRS) src/libc/crt0.c
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@
$(IPC_T_BIN): $(OBJ_DIR)/ipc_test.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/ipc_test.elf $(OBJ_DIR)/ipc_test.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/ipc_test.elf $(IPC_T_BIN)

# P2.2 (S2): v2 userland acceptance.  Deliberately linked at USER_IMG_BASE
# with linker_v2.ld (no crt0, no libc objects): the kernel's loader v2 maps
# this flat .bin into fresh 4 KiB frames in the AS_V2 IMAGE region.  The
# libc.a path is avoided on purpose — its TLS bootstrap's __tls_align
# absolute-symbol idiom is unreachable by PC-relative relocations from a
# 64 GiB image (a TLS-rework item, out of S2 scope).
#
# x64 needs -mcmodel=large for a 64 GiB image: the default small model
# emits R_X86_64_32 absolute relocations for .rodata, which cannot
# encode an address above 4 GiB (the v1 layout at 0x44000000 could).
ifeq ($(ARCH),intel)
MMTEST_USER_CFLAGS = $(USER_CFLAGS) -mcmodel=large
else
MMTEST_USER_CFLAGS = $(USER_CFLAGS)
endif
$(OBJ_DIR)/mmtest.o: src/user/mmtest.c
	@mkdir -p $(OBJ_DIR)
	$(CC) $(MMTEST_USER_CFLAGS) -c $< -o $@
$(MMTEST_T_BIN): $(OBJ_DIR)/mmtest.o
	$(LD) -T src/user/linker_v2.ld -e _start -o $(OBJ_DIR)/mmtest.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/mmtest.elf $(MMTEST_T_BIN)

$(OBJ_DIR)/oom_swap_test.o: src/user/oom_swap_test.c
	@mkdir -p $(OBJ_DIR)
	$(CC) $(MMTEST_USER_CFLAGS) -c $< -o $@
$(OOMSWAP_BIN): $(OBJ_DIR)/oom_swap_test.o
	$(LD) -T src/user/linker_v2.ld -e _start -o $(OBJ_DIR)/oomswap.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/oomswap.elf $(OOMSWAP_BIN)

# P8.1 (browser.md §6): POSIX torture acceptance (crt0 + libc.a like
# THRD_T/IPC_T).  Runs LAST in the wave: it threads 64-wide and forks, so
# the earlier suites should have drained first.
$(OBJ_DIR)/torture_test.o: src/user/torture_test.c $(USER_LIBC) $(USER_HDRS) src/libc/crt0.c
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@
$(TORTURE_T_BIN): $(OBJ_DIR)/torture_test.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/torture_test.elf $(OBJ_DIR)/torture_test.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/torture_test.elf $(TORTURE_T_BIN)

$(NETTEST_BIN): $(OBJ_DIR)/user_net_test.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/net_test.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/net_test.elf $(NETTEST_BIN)

$(OBJ_DIR)/user_net_timeout_test.o: src/user/net_timeout_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(TIMEOUT_BIN): $(OBJ_DIR)/user_net_timeout_test.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/net_timeout_test.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/net_timeout_test.elf $(TIMEOUT_BIN)

$(OBJ_DIR)/user_nfs_test.o: src/user/nfs_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(NFSTEST_BIN): $(OBJ_DIR)/user_nfs_test.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/nfs_test.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/nfs_test.elf $(NFSTEST_BIN)

$(DESKTOP_BIN): $(OBJ_DIR)/desktop.o $(OBJ_DIR)/games_scan.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o $(OBJ_DIR)/user_graphics.o $(OBJ_DIR)/user_window.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/desktop_test.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/desktop_test.elf $(DESKTOP_BIN)

$(EDITOR_BIN): $(OBJ_DIR)/editor.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o $(OBJ_DIR)/user_dialog.o $(OBJ_DIR)/user_filedialog.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/editor.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/editor.elf $(EDITOR_BIN)

$(EDITOR_T_BIN): $(OBJ_DIR)/user_editor_test.o $(OBJ_DIR)/user_desktop_test_wrapper.o $(OBJ_DIR)/games_scan.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o $(OBJ_DIR)/user_graphics.o $(OBJ_DIR)/user_window.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/editor_test.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/editor_test.elf $(EDITOR_T_BIN)

$(OBJ_DIR)/user_apps_test.o: src/user/apps_test.c $(USER_HDRS) $(USER_LIBC)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -DPAINT_STATS -c $< -o $@

# Same graphics library, built with the test-only paint counter the APPS_T
# harness reads (see graphics.c).  Production binaries link user_graphics.o.
$(OBJ_DIR)/user_graphics_stats.o: src/user/graphics/graphics.c $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -DPAINT_STATS -c $< -o $@

$(APPS_T_BIN): $(OBJ_DIR)/user_apps_test.o $(OBJ_DIR)/user_desktop_test_wrapper.o $(OBJ_DIR)/games_scan.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o $(OBJ_DIR)/user_graphics_stats.o $(OBJ_DIR)/user_window.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/apps_test.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/apps_test.elf $(APPS_T_BIN)

FILEDIALOG_ARROW_T_BIN = $(OBJ_DIR)/FILEDIAL.BIN
$(OBJ_DIR)/user_filedialog_arrow_test.o: src/user/filedialog_arrow_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@
$(FILEDIALOG_ARROW_T_BIN): $(OBJ_DIR)/user_filedialog_arrow_test.o $(OBJ_DIR)/user_desktop_test_wrapper.o $(OBJ_DIR)/games_scan.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o $(OBJ_DIR)/user_graphics.o $(OBJ_DIR)/user_window.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/filedialog_arrow_test.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/filedialog_arrow_test.elf $(FILEDIALOG_ARROW_T_BIN)

DIALOG_TEST_BIN = $(OBJ_DIR)/DIALOG_T.BIN
$(DIALOG_TEST_BIN): $(OBJ_DIR)/user_dialog_test.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o $(OBJ_DIR)/user_dialog.o $(OBJ_DIR)/user_filedialog.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/dialog_test.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/dialog_test.elf $(DIALOG_TEST_BIN)

$(OBJ_DIR)/user_pong_test.o: src/user/pong_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -DPONG_TEST_WRAPPER -c $< -o $@

$(PONG_T_BIN): $(OBJ_DIR)/user_pong_test.o $(OBJ_DIR)/user_desktop_test_wrapper.o $(OBJ_DIR)/games_scan.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o $(OBJ_DIR)/user_graphics.o $(OBJ_DIR)/user_window.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/pong_test.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/pong_test.elf $(PONG_T_BIN)

$(OBJ_DIR)/sh.o: src/user/sh.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/ls.o: src/user/ls.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/cat.o: src/user/cat.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/less.o: src/user/less.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/tail.o: src/user/tail.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/head.o: src/user/head.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/sh_aux.o: src/user/sh_aux.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(SH_BIN): $(OBJ_DIR)/sh.o $(OBJ_DIR)/sh_aux.o $(OBJ_DIR)/crt0.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/sh.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/sh.elf $(SH_BIN)

$(LS_BIN): $(OBJ_DIR)/ls.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/ls.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/ls.elf $(LS_BIN)

$(CAT_BIN): $(OBJ_DIR)/cat.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/cat.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/cat.elf $(CAT_BIN)

$(LESS_BIN): $(OBJ_DIR)/less.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/less.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/less.elf $(LESS_BIN)

$(TAIL_BIN): $(OBJ_DIR)/tail.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/tail.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/tail.elf $(TAIL_BIN)

$(HEAD_BIN): $(OBJ_DIR)/head.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/head.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/head.elf $(HEAD_BIN)

$(OBJ_DIR)/shell_test.o: src/user/shell_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(SHELL_TEST_BIN): $(OBJ_DIR)/shell_test.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/shtest.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/shtest.elf $(SHELL_TEST_BIN)

$(OBJ_DIR)/ps.o: src/user/ps.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(PS_BIN): $(OBJ_DIR)/ps.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/ps.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/ps.elf $(PS_BIN)

$(OBJ_DIR)/free.o: src/user/free.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(FREE_BIN): $(OBJ_DIR)/free.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/free.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/free.elf $(FREE_BIN)

$(OBJ_DIR)/uptime.o: src/user/uptime.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(UPTIME_BIN): $(OBJ_DIR)/uptime.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/uptime.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/uptime.elf $(UPTIME_BIN)

$(OBJ_DIR)/kill.o: src/user/kill.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(KILL_BIN): $(OBJ_DIR)/kill.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/kill.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/kill.elf $(KILL_BIN)

$(OBJ_DIR)/cp.o: src/user/cp.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(CP_BIN): $(OBJ_DIR)/cp.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/cp.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/cp.elf $(CP_BIN)

$(OBJ_DIR)/rm.o: src/user/rm.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(RM_BIN): $(OBJ_DIR)/rm.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/rm.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/rm.elf $(RM_BIN)

# [inos-build-kernel] TAR.BIN — the in-OS source-tar extractor.  Port-style
# (main(argc, argv) via the crt0 inside libc.a), like the textutils ports;
# the same source is also the host test's subject (src/host/tar_test.c).
$(OBJ_DIR)/tar.o: src/user/tar.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(TAR_BIN): $(OBJ_DIR)/tar.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/tar.elf $(OBJ_DIR)/tar.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/tar.elf $(TAR_BIN)

$(OBJ_DIR)/mv.o: src/user/mv.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(MV_BIN): $(OBJ_DIR)/mv.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/mv.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/mv.elf $(MV_BIN)

$(OBJ_DIR)/touch.o: src/user/touch.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(TOUCH_BIN): $(OBJ_DIR)/touch.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/touch.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/touch.elf $(TOUCH_BIN)

$(OBJ_DIR)/wc.o: src/user/wc.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

# wc links against the Phase-2 sysroot assembly (crt0 + libc.a): stdio,
# getopt_long, error, stat stubs all resolve from the archive.
$(WC_BIN): $(OBJ_DIR)/wc.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/wc.elf $(OBJ_DIR)/wc.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/wc.elf $(WC_BIN)

$(OBJ_DIR)/head_gnu.o: src/user/head_gnu.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

# The GNU head port links against the Phase-2/3 sysroot assembly, named
# HEDGNU.BIN so it does not collide with the shell's legacy HEAD.BIN.
$(HEDGNU_BIN): $(OBJ_DIR)/head_gnu.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/hedgnu.elf $(OBJ_DIR)/head_gnu.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/hedgnu.elf $(HEDGNU_BIN)

$(OBJ_DIR)/cut_gnu.o: src/user/cut_gnu.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

# The GNU cut port links against the Phase-2/3 sysroot assembly (crt0 +
# libc.a: stdio, getopt_long, error all resolve from the archive).
$(CUT_BIN): $(OBJ_DIR)/cut_gnu.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/cut.elf $(OBJ_DIR)/cut_gnu.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/cut.elf $(CUT_BIN)

# The textutils batch-1 ports (tr, paste, fold, nl) link the same way.
define TU21_PORT_RULE
$(OBJ_DIR)/$(1)_gnu.o: src/user/$(1)_gnu.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $$< -o $$@

$(2): $(OBJ_DIR)/$(1)_gnu.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/$(1).elf $(OBJ_DIR)/$(1)_gnu.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/$(1).elf $(2)
endef

$(eval $(call TU21_PORT_RULE,tr,$(TR_BIN)))
$(eval $(call TU21_PORT_RULE,paste,$(PASTE_BIN)))
$(eval $(call TU21_PORT_RULE,fold,$(FOLD_BIN)))
$(eval $(call TU21_PORT_RULE,nl,$(NL_BIN)))
$(eval $(call TU21_PORT_RULE,comm,$(COMM_BIN)))
$(eval $(call TU21_PORT_RULE,tsort,$(TSORT_BIN)))
$(eval $(call TU21_PORT_RULE,expand,$(EXPAND_BIN)))
$(eval $(call TU21_PORT_RULE,unexpand,$(UNEXPAND_BIN)))
$(eval $(call TU21_PORT_RULE,cksum,$(CKSUM_BIN)))
$(eval $(call TU21_PORT_RULE,md5sum,$(MD5SUM_BIN)))
$(eval $(call TU21_PORT_RULE,tac,$(TAC_BIN)))
$(eval $(call TU21_PORT_RULE,cmp,$(CMP_BIN)))

# --- ncurses port (CURSES.BIN) -----------------------------------------
# The toolkit is built by the X11 stack's `curses` stage
# (third_party/x11/build-curses.sh): static libncursesw/libtinfow for the
# HobbyOS sysroot plus the compiled hbterm terminfo entry in the stage's
# disk tree.  The demo is the port's acceptance program; it is staged on
# DESKTOP=icewm disks, where the X11 stack (and therefore the stage) lives.
CURSES_PREFIX ?= $(X11_BUILD_DIR)/prefix
CURSES_BIN = $(OBJ_DIR)/curses.bin
CURSES_STAMP = $(CURSES_PREFIX)/.stamps/curses-stage

$(CURSES_STAMP):
	bash third_party/x11/build.sh --arch $(ARCH) --stage curses -j $(or $(X11_JOBS),8)
	@touch $@

$(OBJ_DIR)/curses_demo.o: src/user/curses_demo.c $(USER_LIBC) $(USER_HDRS) | $(CURSES_STAMP)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -I$(CURSES_PREFIX)/include -I$(CURSES_PREFIX)/include/ncursesw -c $< -o $@

$(CURSES_BIN): $(OBJ_DIR)/curses_demo.o $(OBJ_DIR)/libc.a $(CURSES_STAMP)
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/curses.elf \
	  --start-group $(OBJ_DIR)/curses_demo.o \
	  $(CURSES_PREFIX)/lib/libncursesw.a $(CURSES_PREFIX)/lib/libtinfow.a \
	  $(OBJ_DIR)/libc.a --end-group
	$(OBJCOPY) -O binary $(OBJ_DIR)/curses.elf $(CURSES_BIN)

# --- GTK 3 port (GTK.BIN) -----------------------------------------------
# Built by the X11 stack's `gtk` stage (third_party/x11/build-gtk.sh):
# static libgtk-3/libgdk-3 plus their dependency archives.  The demo is the
# port's acceptance program: gtk_init under the IceWM session, a drawn
# window, a button, and a self-timeout so QEMU runs always end.
GTK_PREFIX ?= $(X11_BUILD_DIR)/prefix
GTK_BIN = $(OBJ_DIR)/gtk.bin
GTK_STAMP = $(GTK_PREFIX)/.stamps/gtk3
GTK_PC_DIRS = $(GTK_PREFIX)/lib/pkgconfig:$(GTK_PREFIX)/share/pkgconfig
GTK_CFLAGS = $(shell PKG_CONFIG_LIBDIR=$(GTK_PC_DIRS) PKG_CONFIG_PATH= pkg-config --cflags gtk+-3.0 2>/dev/null)
GTK_LIBS = $(shell PKG_CONFIG_LIBDIR=$(GTK_PC_DIRS) PKG_CONFIG_PATH= pkg-config --static --libs gtk+-3.0 2>/dev/null | sed -e 's/-pthread//g' -e 's/-ldl//g' -e 's/-lm//g')

$(GTK_STAMP):
	bash third_party/x11/build.sh --arch $(ARCH) --stage gtk -j $(or $(X11_JOBS),8)
	@touch $@

$(OBJ_DIR)/gtk_demo.o: src/user/gtk_demo.c $(USER_HDRS) | $(GTK_STAMP)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(GTK_CFLAGS) -c $< -o $@

$(GTK_BIN): $(OBJ_DIR)/gtk_demo.o $(OBJ_DIR)/libc.a $(GTK_STAMP)
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/gtk.elf \
	  --start-group $(OBJ_DIR)/gtk_demo.o $(OBJ_DIR)/libc.a $(GTK_LIBS) --end-group
	$(OBJCOPY) -O binary $(OBJ_DIR)/gtk.elf $(GTK_BIN)

# --- FFmpeg codec closure for GStreamer/Parole (static, codec/demuxer-only) ---
FFMPEG_BUILD_DIR = third_party/ffmpeg/build/$(ARCH)
FFMPEG_LIBAVCODEC = $(FFMPEG_BUILD_DIR)/prefix/lib/libavcodec.a

$(FFMPEG_LIBAVCODEC): third_party/ffmpeg/build.sh \
	third_party/ffmpeg/patches/ffmpeg/0001-hobbyos.patch \
	third_party/ffmpeg/dl/ffmpeg-6.1.2.tar.xz
	bash third_party/ffmpeg/build.sh --arch $(ARCH) -j $(or $(X11_JOBS),8)

# --- GStreamer 1.24.10 (static core + plugins, no dlopen) ----------------
# Parole links the archives it needs directly; gst_init_static_plugins() is
# provided by third_party/parole.  The closure is built from the four
# upstream tarballs in third_party/gstreamer/dl.
GSTREAMER_BUILD_DIR = third_party/gstreamer/build/$(ARCH)
GSTREAMER_PREFIX = $(GSTREAMER_BUILD_DIR)/prefix
GSTREAMER_CORE = $(GSTREAMER_PREFIX)/lib/libgstreamer-1.0.a
GSTREAMER_DEINTERLACE = $(GSTREAMER_PREFIX)/lib/gstreamer-1.0/libgstdeinterlace.a
GSTREAMER_LIBAV = $(GSTREAMER_PREFIX)/lib/gstreamer-1.0/libgstlibav.a

$(GSTREAMER_CORE): third_party/gstreamer/build.sh \
	third_party/gstreamer/patches/gstreamer/0001-hobbyos.patch \
	third_party/gstreamer/dl/gstreamer-1.24.10.tar.xz \
	third_party/gstreamer/dl/gst-plugins-base-1.24.10.tar.xz \
	third_party/gstreamer/dl/gst-plugins-good-1.24.10.tar.xz \
	third_party/gstreamer/dl/gst-libav-1.24.10.tar.xz \
	$(FFMPEG_LIBAVCODEC) | x11-staged
	bash third_party/gstreamer/build.sh --arch $(ARCH) -j $(or $(X11_JOBS),8)

# A partially-populated prefix (e.g. an interrupted build) must not make a
# later make think the plugin archives are usable just because the core .a is
# present.  Re-run the idempotent recipe for either plugin if it is missing.
$(GSTREAMER_DEINTERLACE) $(GSTREAMER_LIBAV): $(GSTREAMER_CORE)
	@test -f $@ || bash third_party/gstreamer/build.sh --arch $(ARCH) -j $(or $(X11_JOBS),8)

# --- Parole 4.18.1 (GTK3 + GStreamer; static app) ------------------------
PAROLE_BUILD_DIR = third_party/parole/build/$(ARCH)
PAROLE_BIN = $(OBJ_DIR)/parole.bin

$(PAROLE_BUILD_DIR)/PAROLE.BIN: third_party/parole/build.sh \
	third_party/parole/patches/parole/0001-hobbyos.patch \
	third_party/parole/dl/parole-4.18.1.tar.bz2 \
	third_party/parole/compat/xfce-compat.c \
	$(wildcard third_party/parole/compat/include/*/*.h) \
	$(GSTREAMER_DEINTERLACE) $(GSTREAMER_LIBAV) $(GTK_STAMP) | x11-staged
	bash third_party/parole/build.sh --arch $(ARCH) -j $(or $(X11_JOBS),8)

$(PAROLE_BIN): $(PAROLE_BUILD_DIR)/PAROLE.BIN
	@mkdir -p $(OBJ_DIR)
	cp $< $@

# --- VLC 3.0.21 (static module bank; no dlopen) --------------------------
# third_party/vlc/build.sh applies the HobbyOS patch set, links the selected
# module archives (including avcodec/avformat) into bin/vlc through
# static_modules.c, and emits a flat VLC.BIN.  The static XCB vout renders
# into the IceWM vout window; avcodec/avformat come from the FFmpeg closure.
VLC_BUILD_DIR = third_party/vlc/build/$(ARCH)
VLC_BIN = $(OBJ_DIR)/vlc.bin

$(VLC_BUILD_DIR)/VLC.BIN: third_party/vlc/build.sh third_party/vlc/static_modules.c \
	third_party/vlc/patches/vlc/0001-hobbyos.patch third_party/vlc/dl/vlc-3.0.21.tar.xz \
	$(CURSES_STAMP) $(FFMPEG_LIBAVCODEC) | x11-staged
	bash third_party/vlc/build.sh --arch $(ARCH) -j $(or $(X11_JOBS),8)

$(VLC_BIN): $(VLC_BUILD_DIR)/VLC.BIN
	@mkdir -p $(OBJ_DIR)
	cp $< $@

# --- GNU nano 8.7 (multi-object port; objects named nano_*) -------------
# -DHAVE_CONFIG_H + -Isrc/user/nano make the port's pinned config.h the one
# weirdness: nano's definitions.h includes <config.h> only when told to.
$(OBJ_DIR)/nano_%.o: src/user/nano/%.c src/user/nano/config.h src/user/nano/revision.h src/user/nano/*.h $(USER_HDRS) | $(CURSES_STAMP)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -I$(CURSES_PREFIX)/include/ncursesw -I$(CURSES_PREFIX)/include -Isrc/user/nano -DHAVE_CONFIG_H -c $< -o $@

$(NANO_BIN): $(NANO_OBJS) $(OBJ_DIR)/libc.a $(CURSES_STAMP)
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/nano.elf \
	  --start-group $(NANO_OBJS) $(CURSES_PREFIX)/lib/libncursesw.a \
	  $(CURSES_PREFIX)/lib/libtinfow.a $(OBJ_DIR)/libc.a --end-group
	$(OBJCOPY) -O binary $(OBJ_DIR)/nano.elf $(NANO_BIN)

# --- NES emulator (GB-035) ---------------------------------------------
$(OBJ_DIR)/nescore.o: src/user/nes/nes.c src/user/nes/nes.h $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -Isrc/user/nes -c $< -o $@
$(OBJ_DIR)/nesmain.o: src/user/nes/main.c src/user/nes/nes.h src/user/nes/homebrew_rom.h $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -Isrc/user/nes -c $< -o $@
$(NES_BIN): $(OBJ_DIR)/nesmain.o $(OBJ_DIR)/nescore.o $(OBJ_DIR)/user_graphics.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/nes.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/nes.elf $(NES_BIN)

# --- GNU sed 4.8 (multi-object GNU port; objects named sed_/sedg_) ------
$(OBJ_DIR)/sed_%.o: src/user/sed/%.c src/user/sed/config.h src/user/sed/*.h src/user/sed/gnulib/*.h $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -Isrc/user/sed -Isrc/user/sed/gnulib -c $< -o $@

$(OBJ_DIR)/sedg_%.o: src/user/sed/gnulib/%.c src/user/sed/config.h src/user/sed/*.h src/user/sed/gnulib/*.h $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -Isrc/user/sed -Isrc/user/sed/gnulib -c $< -o $@

$(SED_BIN): $(SED_OBJS) $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/sed.elf $(SED_OBJS) $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/sed.elf $(SED_BIN)

# --- GNU make 4.4.1 (multi-object port; objects named make_*) -----------
# -DHAVE_CONFIG_H mirrors the configure build (config.h is only pulled by
# the sources that #ifdef HAVE_CONFIG_H first, e.g. lib/glob.c).
$(OBJ_DIR)/make_%.o: src/user/make/%.c src/user/make/config.h src/user/make/*.h $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -DHAVE_CONFIG_H -Isrc/user/make -c $< -o $@

$(MAKE_BIN): $(MAKE_OBJS) $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/make.elf $(MAKE_OBJS) $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/make.elf $(MAKE_BIN)

# --- GNU mtools 4.0.49 (multi-object port; objects named mtools_*) -------
# Shared FAT/image engine, transcribed byte-identical from upstream except
# config.h (the pinned port config; HobbyOS glue gated by HOBBYOS_TARGET).
# -DSYSCONFDIR=\"/etc\" mirrors upstream's build-time define; no mtools.conf
# exists in the OS root, so read_config() parses nothing and -i/-c drive the
# recipes exactly as the acceptance requires.
$(OBJ_DIR)/mtools_%.o: src/user/mtools/%.c src/user/mtools/config.h src/user/mtools/*.h $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -Isrc/user/mtools -DHAVE_CONFIG_H -DHOBBYOS_TARGET -DSYSCONFDIR=\"/etc\" -c $< -o $@

# One tiny main() per tool (mtools_port.c, compiled with the tool selected)
# replaces upstream's multicall mtools.c; each .BIN links the shared engine.
# Port-main objects use the mtoolsm_ prefix so they cannot collide with the
# engine objects above (mcopy.o would otherwise map to mtools_mcopy.o twice).
define MTOOLS_PORT_RULE
$(OBJ_DIR)/mtoolsm_$(1).o: src/user/mtools/mtools_port.c src/user/mtools/config.h src/user/mtools/*.h $(USER_HDRS)
	@mkdir -p $$(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -Isrc/user/mtools -DHAVE_CONFIG_H -DHOBBYOS_TARGET -DMTOOLS_TOOL_$(1) -DSYSCONFDIR=\"/etc\" -c $$< -o $$@

$(OBJ_DIR)/$(1).bin: $(OBJ_DIR)/mtoolsm_$(1).o $(MTOOLS_ENGINE_OBJS) $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/$(1).elf $(OBJ_DIR)/mtoolsm_$(1).o $(MTOOLS_ENGINE_OBJS) $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/$(1).elf $$@
endef
$(eval $(call MTOOLS_PORT_RULE,mcopy))
$(eval $(call MTOOLS_PORT_RULE,mdel))
$(eval $(call MTOOLS_PORT_RULE,mmd))

# --- GNU dosfstools 4.2 mkfs.fat (MKFSFAT.BIN; -C is ftruncate-only) -----
# Objects named mkfs_<src>; config.h is -include'd so the transcribed
# sources stay byte-identical to third_party/dosfstools-4.2/src/.  The
# -Wno-* flags mirror upstream's own src/Makefile.am AM_CFLAGS.
$(OBJ_DIR)/mkfs_%.o: src/user/mkfs/%.c src/user/mkfs/config.h src/user/mkfs/*.h $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -Isrc/user/mkfs -include src/user/mkfs/config.h \
	      -Wno-sign-compare -Wno-missing-field-initializers -c $< -o $@

$(MKFSFAT_BIN): $(MKFSFAT_OBJS) $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/mkfsfat.elf $(MKFSFAT_OBJS) $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/mkfsfat.elf $(MKFSFAT_BIN)

$(OBJ_DIR)/wc_test.o: src/user/wc_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(WCTEST_BIN): $(OBJ_DIR)/wc_test.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/wc_test.elf $(OBJ_DIR)/wc_test.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/wc_test.elf $(WCTEST_BIN)

$(OBJ_DIR)/cut_test.o: src/user/cut_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(CUTTEST_BIN): $(OBJ_DIR)/cut_test.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/cut_test.elf $(OBJ_DIR)/cut_test.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/cut_test.elf $(CUTTEST_BIN)

# In-OS acceptance tests for the batch-1 ports.
define TU21_TEST_RULE
$(OBJ_DIR)/$(1)_test.o: src/user/$(1)_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $$< -o $$@

$(2): $(OBJ_DIR)/$(1)_test.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/$(1)_test.elf $(OBJ_DIR)/$(1)_test.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/$(1)_test.elf $(2)
endef

$(eval $(call TU21_TEST_RULE,tr,$(TRTEST_BIN)))
$(eval $(call TU21_TEST_RULE,paste,$(PASTE_T_BIN)))
$(eval $(call TU21_TEST_RULE,fold,$(FOLDTEST_BIN)))
$(eval $(call TU21_TEST_RULE,nl,$(NLTEST_BIN)))
$(eval $(call TU21_TEST_RULE,comm,$(COMMTEST_BIN)))
$(eval $(call TU21_TEST_RULE,tsort,$(TSORT_T_BIN)))
$(eval $(call TU21_TEST_RULE,expand,$(EXPAND_T_BIN)))
$(eval $(call TU21_TEST_RULE,unexpand,$(UNEXPAND_T_BIN)))
$(eval $(call TU21_TEST_RULE,fatbig,$(FATBIG_T_BIN)))
$(eval $(call TU21_TEST_RULE,stage4k,$(STAGE4K_T_BIN)))
$(eval $(call TU21_TEST_RULE,lfn,$(LFN_T_BIN)))
$(eval $(call TU21_TEST_RULE,ext2_root,$(EXT2ROOT_BIN)))

FSCKEXT4_KSRCS = ext2 crc32c jbd2 ext4_fsck part
FSCKEXT4_KOBJS = $(addprefix $(OBJ_DIR)/fsck_u_,$(addsuffix .o,$(FSCKEXT4_KSRCS)))
$(OBJ_DIR)/fsck_u_%.o: src/kernel/%.c src/include/*.h $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(OBJ_DIR)/fsck_ext4.o: src/user/fsck_ext4.c src/include/*.h $(USER_LIBC) $(USER_HDRS) src/libc/crt0.c
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(FSCKEXT4_BIN): $(OBJ_DIR)/fsck_ext4.o $(FSCKEXT4_KOBJS) $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/fsck_ext4.elf $(OBJ_DIR)/fsck_ext4.o $(FSCKEXT4_KOBJS) $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/fsck_ext4.elf $(FSCKEXT4_BIN)

INSTALL_BIN = $(OBJ_DIR)/install.bin
FBCON_BIN = $(OBJ_DIR)/fbcon.bin
INSTALL_SRCS = main.c wizard.c tui.c install_engine.c gpt_writer.c fs_format.c
INSTALL_OBJS = $(addprefix $(OBJ_DIR)/inst_,$(INSTALL_SRCS:.c=.o))

$(OBJ_DIR)/inst_%.o: src/user/installer/%.c $(wildcard src/user/installer/*.h) src/include/*.h $(USER_LIBC) $(USER_HDRS) | $(CURSES_STAMP)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -Isrc/user/installer -I$(CURSES_PREFIX)/include -I$(CURSES_PREFIX)/include/ncursesw -c $< -o $@

$(INSTALL_BIN): $(INSTALL_OBJS) $(FSCKEXT4_KOBJS) $(OBJ_DIR)/libc.a $(CURSES_STAMP)
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/install.elf \
	  --start-group $(INSTALL_OBJS) $(FSCKEXT4_KOBJS) \
	  $(CURSES_PREFIX)/lib/libncursesw.a $(CURSES_PREFIX)/lib/libtinfow.a \
	  $(OBJ_DIR)/libc.a --end-group
	$(OBJCOPY) -O binary $(OBJ_DIR)/install.elf $(INSTALL_BIN)

$(OBJ_DIR)/fbcon_host.o: src/user/installer/fbcon_host.c src/user/installer/fbcon_host.h $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -Isrc/user/installer -c $< -o $@

$(FBCON_BIN): $(OBJ_DIR)/fbcon_host.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/fbcon.elf $(OBJ_DIR)/fbcon_host.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/fbcon.elf $(FBCON_BIN)
$(eval $(call TU21_TEST_RULE,cksum,$(CKSUM_T_BIN)))
$(eval $(call TU21_TEST_RULE,md5sum,$(MD5SUM_T_BIN)))
$(eval $(call TU21_TEST_RULE,tac,$(TACTEST_BIN)))
$(eval $(call TU21_TEST_RULE,cmp,$(CMPTEST_BIN)))

$(OBJ_DIR)/regex_test.o: src/user/regex_test.c src/user/regex_test_cases.h $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

# In-OS acceptance test for the sysroot GNU regex.  Its expectation table
# (src/user/regex_test_cases.h) is re-verified against glibc by the host
# suite, so a pass on both sides means GNU-identical behavior.
$(REGTEST_BIN): $(OBJ_DIR)/regex_test.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/regex_test.elf $(OBJ_DIR)/regex_test.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/regex_test.elf $(REGTEST_BIN)

$(OBJ_DIR)/sed_test.o: src/user/sed_test.c src/user/sed_test_cases.h $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

# In-OS acceptance test for the ported GNU sed: golden cases generated by
# tools/gen_sed_tests.py from native GNU sed 4.8 (the same sources the port
# vendors), checked for byte-exact stdout, exit status, and file effects.
# --- GNU grep 2.5.4 (multi-object GNU port; objects named grep_/grepg_) --
# The port's own headers (-I first) must win over src/libc/include: grep
# 2.5.4 matches with the regex.c it ships, not the sysroot's.
$(OBJ_DIR)/grep_%.o: src/user/grep/%.c src/user/grep/config.h src/user/grep/*.h src/user/grep/gnulib/*.h $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) -Isrc/user/grep -Isrc/user/grep/gnulib $(USER_CFLAGS) -DHAVE_CONFIG_H -c $< -o $@

$(OBJ_DIR)/grepg_%.o: src/user/grep/gnulib/%.c src/user/grep/config.h src/user/grep/*.h src/user/grep/gnulib/*.h $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) -Isrc/user/grep -Isrc/user/grep/gnulib $(USER_CFLAGS) -DHAVE_CONFIG_H -c $< -o $@

$(GREP_BIN): $(GREP_OBJS) $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/grep.elf $(GREP_OBJS) $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/grep.elf $(GREP_BIN)

$(SEDTEST_BIN): $(OBJ_DIR)/sed_test.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/sed_test.elf $(OBJ_DIR)/sed_test.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/sed_test.elf $(SEDTEST_BIN)

# In-OS acceptance test for the ported GNU grep: golden cases generated by
# tools/gen_grep_tests.py from native GNU grep 2.5.4 (the same sources the
# port vendors); GREP.BIN itself is built by the rules below.
$(OBJ_DIR)/grep_test.o: src/user/grep_test.c src/user/grep_test_cases.h $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(GREPTEST_BIN): $(OBJ_DIR)/grep_test.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/grep_test.elf $(OBJ_DIR)/grep_test.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/grep_test.elf $(GREPTEST_BIN)

$(OBJ_DIR)/pipeprobe.o: src/user/pipeprobe.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@
$(OBJ_DIR)/subprobe.o: src/user/subprobe.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(SUBPRB_BIN): $(OBJ_DIR)/subprobe.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/subprobe.elf $(OBJ_DIR)/subprobe.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/subprobe.elf $(SUBPRB_BIN)

$(PIPEPROBE_BIN): $(OBJ_DIR)/pipeprobe.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/pipeprobe.elf $(OBJ_DIR)/pipeprobe.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/pipeprobe.elf $(PIPEPROBE_BIN)

$(OBJ_DIR)/head_test.o: src/user/head_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@
$(HEDTEST_BIN): $(OBJ_DIR)/head_test.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/head_test.elf $(OBJ_DIR)/head_test.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/head_test.elf $(HEDTEST_BIN)

$(OBJ_DIR)/tail_gnu.o: src/user/tail_gnu.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

# The GNU tail port links against the Phase-2/3 sysroot assembly, named
# TAILGN.BIN to stay clear of the shell's legacy TAIL.BIN.
$(TAILGN_BIN): $(OBJ_DIR)/tail_gnu.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/tail_gnu.elf $(OBJ_DIR)/tail_gnu.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/tail_gnu.elf $(TAILGN_BIN)

$(OBJ_DIR)/tail_test.o: src/user/tail_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@
$(TAILTEST_BIN): $(OBJ_DIR)/tail_test.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/tail_test.elf $(OBJ_DIR)/tail_test.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/tail_test.elf $(TAILTEST_BIN)

# Phase 3 (processes): PROCCHLD.BIN is the exec target, PROCTEST.BIN the
# fork/exec/waitpid acceptance test.
$(OBJ_DIR)/proc_child.o: src/user/proc_child.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@
$(PROCCHLD_BIN): $(OBJ_DIR)/proc_child.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/proc_child.elf $(OBJ_DIR)/proc_child.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/proc_child.elf $(PROCCHLD_BIN)

$(OBJ_DIR)/proc_test.o: src/user/proc_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@
$(PROCTEST_BIN): $(OBJ_DIR)/proc_test.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/proc_test.elf $(OBJ_DIR)/proc_test.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/proc_test.elf $(PROCTEST_BIN)

# P5 (S3/S5, docs/browser/p5-exec-signals-design.md): signal delivery +
# SIGRETURN acceptance, and the spawn_ex child probe.
$(OBJ_DIR)/spawnex_child.o: src/user/spawnex_child.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@
$(SPAWNEXCHILD_BIN): $(OBJ_DIR)/spawnex_child.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/spawnex_child.elf $(OBJ_DIR)/spawnex_child.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/spawnex_child.elf $(SPAWNEXCHILD_BIN)

$(OBJ_DIR)/sig_test.o: src/user/sig_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@
$(SIGTEST_BIN): $(OBJ_DIR)/sig_test.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/sig_test.elf $(OBJ_DIR)/sig_test.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/sig_test.elf $(SIGTEST_BIN)

$(OBJ_DIR)/lseek_test.o: src/user/lseek_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@
$(LKSTEST_BIN): $(OBJ_DIR)/lseek_test.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/lseek_test.elf $(OBJ_DIR)/lseek_test.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/lseek_test.elf $(LKSTEST_BIN)

$(OBJ_DIR)/sort.o: src/user/sort.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(SORT_BIN): $(OBJ_DIR)/sort.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/sort.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/sort.elf $(SORT_BIN)

$(OBJ_DIR)/uniq.o: src/user/uniq.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(UNIQ_BIN): $(OBJ_DIR)/uniq.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/uniq.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/uniq.elf $(UNIQ_BIN)

$(OBJ_DIR)/ping.o: src/user/ping.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(PING_BIN): $(OBJ_DIR)/ping.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/ping.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/ping.elf $(PING_BIN)

$(OBJ_DIR)/nc.o: src/user/nc.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(NC_BIN): $(OBJ_DIR)/nc.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/nc.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/nc.elf $(NC_BIN)

$(OBJ_DIR)/ifconfig.o: src/user/ifconfig.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(IFCONFIG_BIN): $(OBJ_DIR)/ifconfig.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/ifconfig.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/ifconfig.elf $(IFCONFIG_BIN)

$(OBJ_DIR)/monitor.o: src/user/monitor.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(MONITOR_BIN): $(OBJ_DIR)/monitor.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/monitor.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/monitor.elf $(MONITOR_BIN)

$(OBJ_DIR)/monitor_test.o: src/user/monitor_test.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(MONITOR_TEST_BIN): $(OBJ_DIR)/monitor_test.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/monitor_test.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/monitor_test.elf $(MONITOR_TEST_BIN)

$(OBJ_DIR)/shell_test2.o: src/user/shell_test2.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(SHELL_TEST2_BIN): $(OBJ_DIR)/shell_test2.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/shtest2.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/shtest2.elf $(SHELL_TEST2_BIN)

$(OBJ_DIR)/mkdir.o: src/user/mkdir.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(MKDIR_BIN): $(OBJ_DIR)/mkdir.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/mkdir.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/mkdir.elf $(MKDIR_BIN)

$(OBJ_DIR)/shell_test3.o: src/user/shell_test3.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(SHELL_TEST3_BIN): $(OBJ_DIR)/shell_test3.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/shtest3.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/shtest3.elf $(SHELL_TEST3_BIN)

$(OBJ_DIR)/pong.o: src/user/pong.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(PONG_BIN): $(OBJ_DIR)/pong.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o $(OBJ_DIR)/user_graphics.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/pong.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/pong.elf $(PONG_BIN)

$(OBJ_DIR)/millipede.o: src/user/millipede.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(MILLIPEDE_BIN): $(OBJ_DIR)/millipede.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o $(OBJ_DIR)/user_graphics.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/millipede.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/millipede.elf $(MILLIPEDE_BIN)

# --- DOOM (doomgeneric) — S0 native-track game port -------------------
# Full-screen software raycaster as a user-space process on the HobbyOS ABI.
# Engine = vendored doomgeneric (third_party/doomgeneric, GPLv2+); backend =
# src/user/doom/doomgeneric_hobbyos.c (VirtIO GPU + input).  Linked against
# the userland libc.a so stdio/printf/malloc resolve.  Installed on disk.img
# as DOOM.BIN (launcher slot 12, right after PONG/MILLIPED).  Needs a
# license-clean IWAD at runtime (see tools/fetch_doom_wad.sh + provenance).
DOOM_CFLAGS = $(USER_CFLAGS) -DDOOMGENERIC_RESX=640 -DDOOMGENERIC_RESY=400 \
  -D_DEFAULT_SOURCE -include unistd.h -Isrc/user/doom -Ithird_party/doomgeneric
# Engine sources = the upstream doomgeneric SRC_DOOM set (self-contained; the
# platform backends and optional Allegro/OPL ports are deliberately excluded).
DOOM_ENGINE_SRC = third_party/doomgeneric/am_map.c third_party/doomgeneric/doomdef.c \
  third_party/doomgeneric/doomstat.c third_party/doomgeneric/dstrings.c \
  third_party/doomgeneric/d_event.c third_party/doomgeneric/d_items.c \
  third_party/doomgeneric/d_iwad.c third_party/doomgeneric/d_loop.c \
  third_party/doomgeneric/d_main.c third_party/doomgeneric/d_mode.c \
  third_party/doomgeneric/d_net.c third_party/doomgeneric/f_finale.c \
  third_party/doomgeneric/f_wipe.c third_party/doomgeneric/g_game.c \
  third_party/doomgeneric/hu_lib.c third_party/doomgeneric/hu_stuff.c \
  third_party/doomgeneric/info.c third_party/doomgeneric/i_cdmus.c \
  third_party/doomgeneric/i_endoom.c third_party/doomgeneric/i_joystick.c \
  third_party/doomgeneric/i_scale.c third_party/doomgeneric/i_sound.c \
  third_party/doomgeneric/i_system.c third_party/doomgeneric/i_timer.c \
  third_party/doomgeneric/memio.c third_party/doomgeneric/m_argv.c \
  third_party/doomgeneric/m_bbox.c third_party/doomgeneric/m_cheat.c \
  third_party/doomgeneric/m_config.c third_party/doomgeneric/m_controls.c \
  third_party/doomgeneric/m_fixed.c third_party/doomgeneric/m_menu.c \
  third_party/doomgeneric/m_misc.c third_party/doomgeneric/m_random.c \
  third_party/doomgeneric/p_ceilng.c third_party/doomgeneric/p_doors.c \
  third_party/doomgeneric/p_enemy.c third_party/doomgeneric/p_floor.c \
  third_party/doomgeneric/p_inter.c third_party/doomgeneric/p_lights.c \
  third_party/doomgeneric/p_map.c third_party/doomgeneric/p_maputl.c \
  third_party/doomgeneric/p_mobj.c third_party/doomgeneric/p_plats.c \
  third_party/doomgeneric/p_pspr.c third_party/doomgeneric/p_saveg.c \
  third_party/doomgeneric/p_setup.c third_party/doomgeneric/p_sight.c \
  third_party/doomgeneric/p_spec.c third_party/doomgeneric/p_switch.c \
  third_party/doomgeneric/p_telept.c third_party/doomgeneric/p_tick.c \
  third_party/doomgeneric/p_user.c third_party/doomgeneric/r_bsp.c \
  third_party/doomgeneric/r_data.c third_party/doomgeneric/r_draw.c \
  third_party/doomgeneric/r_main.c third_party/doomgeneric/r_plane.c \
  third_party/doomgeneric/r_segs.c third_party/doomgeneric/r_sky.c \
  third_party/doomgeneric/r_things.c third_party/doomgeneric/sha1.c \
  third_party/doomgeneric/sounds.c third_party/doomgeneric/statdump.c \
  third_party/doomgeneric/st_lib.c third_party/doomgeneric/st_stuff.c \
  third_party/doomgeneric/s_sound.c third_party/doomgeneric/tables.c \
  third_party/doomgeneric/v_video.c third_party/doomgeneric/wi_stuff.c \
  third_party/doomgeneric/w_checksum.c third_party/doomgeneric/w_file.c \
  third_party/doomgeneric/w_main.c third_party/doomgeneric/w_wad.c \
  third_party/doomgeneric/z_zone.c third_party/doomgeneric/w_file_stdc.c \
  third_party/doomgeneric/i_input.c third_party/doomgeneric/i_video.c \
  third_party/doomgeneric/doomgeneric.c third_party/doomgeneric/dummy.c
DOOM_ENGINE_OBJ = $(patsubst third_party/doomgeneric/%.c,$(OBJ_DIR)/doom_engine/%.o,$(DOOM_ENGINE_SRC))
$(OBJ_DIR)/doom_engine/%.o: third_party/doomgeneric/%.c $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)/doom_engine
	$(CC) $(DOOM_CFLAGS) -c $< -o $@
$(OBJ_DIR)/doom.o: src/user/doom/doom.c $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(DOOM_CFLAGS) -c $< -o $@
$(OBJ_DIR)/doom_hobbyos.o: src/user/doom/doomgeneric_hobbyos.c $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(DOOM_CFLAGS) -c $< -o $@
$(DOOM_BIN): $(OBJ_DIR)/doom.o $(OBJ_DIR)/doom_hobbyos.o $(DOOM_ENGINE_OBJ) $(OBJ_DIR)/user_graphics.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/doom.elf \
	  $(OBJ_DIR)/doom.o $(OBJ_DIR)/doom_hobbyos.o $(DOOM_ENGINE_OBJ) \
	  $(OBJ_DIR)/user_graphics.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/doom.elf $(DOOM_BIN)
# --- STARDUST (GB-038, original arcade dodge game) ---
$(OBJ_DIR)/stardust.o: src/user/stardust.c $(USER_LIBC) $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(STARDUST_BIN): $(OBJ_DIR)/stardust.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o $(OBJ_DIR)/user_graphics.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/stardust.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/stardust.elf $(STARDUST_BIN)

STARDUST_TEST = stardust_test_host
$(STARDUST_TEST): obj/host_stardust_test.o obj/host_user_graphics_graphics.o obj/host_compat.o
	$(HOST_CC) -o $@ $^

# --- New desktop applications: compile + link (see DESKTOP_APP_NAMES) ---
# Each app links the GUI toolkit and dialog libraries in addition to the
# standard libc + malloc. Binary lands on disk as /<NAME>.BIN (8.3).
define DESKTOP_APP_RULE
$(OBJ_DIR)/$(1).o: src/user/$(1).c $(USER_HDRS) $(USER_LIBC)
	@mkdir -p $$(OBJ_DIR)
	$$(CC) $$(USER_CFLAGS) -c $$< -o $$@

$(OBJ_DIR)/$(1).bin: $(OBJ_DIR)/$(1).o $$(GUI_APP_OBJS)
	$$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/$(1).elf $$^
	$$(OBJCOPY) -O binary $(OBJ_DIR)/$(1).elf $(OBJ_DIR)/$(1).bin
endef

$(foreach app,$(DESKTOP_APP_NAMES),$(eval $(call DESKTOP_APP_RULE,$(app))))

# --- SysMon: graphical Task Manager (pixel-mode window + wsurf) ---------
$(OBJ_DIR)/sysmon.o: src/user/sysmon.c src/include/sysstat.h $(USER_HDRS) $(USER_LIBC)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(SYSMON_BIN): $(OBJ_DIR)/sysmon.o $(OBJ_DIR)/user_libc.o $(OBJ_DIR)/user_malloc.o $(OBJ_DIR)/libc_string.o $(OBJ_DIR)/user_wsurf.o
	$(LD) -T src/user/linker.ld -o $(OBJ_DIR)/sysmon.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/sysmon.elf $(SYSMON_BIN)

# --- xcalc: the X11 support library's reference application -------------
# Links the library (x11_xlib_*.o, see the rule above) instead of the GUI
# toolkit; binary lands on disk as /XCALC.BIN (8.3).
X11_LIB_OBJS = $(OBJ_DIR)/x11_xlib_display.o $(OBJ_DIR)/x11_xlib_window.o $(OBJ_DIR)/x11_xlib_draw.o $(OBJ_DIR)/x11_xlib_event.o

$(OBJ_DIR)/xcalc_main.o: src/user/x11/apps/xcalc/main.c src/user/x11/*.h src/user/x11/include/X11/*.h $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(X11_INC) -c $< -o $@

$(XCALC_BIN): $(OBJ_DIR)/xcalc_main.o $(X11_LIB_OBJS) $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/xcalc.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/xcalc.elf $(XCALC_BIN)

# --- antfarm: the X11 support library's second application --------------
# The xantfarm port (simulation, timers, XBM tiles and clip masks);
# binary lands on disk as /ANTFARM.BIN (8.3).
$(OBJ_DIR)/antfarm_main.o: src/user/x11/apps/antfarm/main.c src/user/x11/*.h src/user/x11/include/X11/*.h $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(X11_INC) -c $< -o $@

$(ANTFARM_BIN): $(OBJ_DIR)/antfarm_main.o $(X11_LIB_OBJS) $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/antfarm.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/antfarm.elf $(ANTFARM_BIN)

# --- xeyes: the X11 support library's third application -----------------
# The xeyes port (ellipse fills, pointer-paced pupil tracking); binary
# lands on disk as /XEYES.BIN (8.3).
$(OBJ_DIR)/xeyes_main.o: src/user/x11/apps/xeyes/main.c src/user/x11/*.h src/user/x11/include/X11/*.h $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(X11_INC) -c $< -o $@

$(XEYES_BIN): $(OBJ_DIR)/xeyes_main.o $(X11_LIB_OBJS) $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/xeyes.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/xeyes.elf $(XEYES_BIN)

# --- xnibbler: the X11 support library's fourth application -------------
# The original nibbler/Snake arcade game (clean-room implementation of the
# 1982-1990s X11 genre classic); board logic host-tested, entry point forks
# + pipes into xnibbler_main.  Linked against the X11 lib like the others.
$(OBJ_DIR)/xnibbler_main.o: src/user/x11/apps/xnibbler/main.c src/user/x11/*.h src/user/x11/include/X11/*.h $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(X11_INC) -c $< -o $@
$(XNIBBLER_BIN): $(OBJ_DIR)/xnibbler_main.o $(X11_LIB_OBJS) $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start -o $(OBJ_DIR)/xnibbler.elf $^
	$(OBJCOPY) -O binary $(OBJ_DIR)/xnibbler.elf $(XNIBBLER_BIN)

# --- P6.2 (browser.md §6): SQLite target port ---------------------------
# The pinned amalgamation (3.49.2.0) built for both arches with
# SQLITE_OS_OTHER=1 — src/user/sqlite_os.c is the whole OS port: one VFS
# ("hobby") over the libc file API + mutex methods over libpthread, so
# SQLITE_THREADSAFE=1 is real on this box.  WAL is compiled out initially
# (SQLITE_OMIT_WAL); sections are garbage-collected to keep SQLTEST.BIN
# well under the 1 MB program cap.  The extracted tree is gitignored and
# rebuilt from the checksummed zip on demand.
SQLITE_DIR = third_party/sqlite-amalgamation-3490200
SQLITE_DEFS = -DSQLITE_THREADSAFE=1 -DSQLITE_OS_OTHER=1 \
              -DSQLITE_OMIT_WAL -DSQLITE_OMIT_LOAD_EXTENSION \
              -DSQLITE_DEFAULT_MEMSTATUS=0 -DSQLITE_DEFAULT_CACHE_SIZE=512
SQLTEST_BIN = $(OBJ_DIR)/sqltest.bin
# GX fix (2026-10-04): relink every user binary when the linker script
# changes.  make cannot see the script through the $(LD) recipe, so a
# changed src/user/linker.ld silently left every existing .bin stale
# (observed: the x64 large-model .lbss fix did not propagate).
# .EXTRA_PREREQS (GNU make >= 4.3) keeps it out of $^ -- a plain
# prerequisite would be passed to ld.lld AS AN INPUT FILE by the
# recipes' $^.  Names undefined in this config expand to nothing.
$(FSCKEXT4_BIN) $(INSTALL_BIN) $(FBCON_BIN): .EXTRA_PREREQS += src/user/linker.ld
$(MEM_TEST_BIN) $(FILE_IO_BIN) $(CONSOLE_BIN) $(SPAWN_TEST_BIN) $(FORK_TEST_BIN) $(HEAP_TEST_BIN) $(GRAPHICS_TEST_BIN) $(WSRF_T_BIN) $(SMP_TEST_BIN) $(SCHED_TEST_BIN) $(PIPETEST_BIN) $(NETTEST_BIN) $(NETFIX_BIN) $(TIMEOUT_BIN) $(NFSTEST_BIN) $(DESKTOP_BIN) $(EDITOR_BIN) $(EDITOR_T_BIN) $(APPS_T_BIN) $(PONG_T_BIN) $(STRESS_TEST_BIN) $(FPU_T_BIN) $(GFXBENCH_BIN) $(MATH_T_BIN) $(THRD_T_BIN) $(TLS_T_BIN) $(DNSTST_BIN) $(CXXSMOKE_BIN) $(CXX_T_BIN) $(CXX_RTTI_T_BIN) $(IPC_T_BIN) $(MMTEST_T_BIN) $(TORTURE_T_BIN) $(BIG_BIN) $(ICU_SMOKE_BIN) $(ERRNO_TEST_BIN) $(SOCK2TST_BIN) $(POLLTST_BIN) $(POLLTSTBRK_BIN) $(BLKTEST_BIN) $(RANDTST_BIN) $(HELLO_BIN) $(SH_BIN) $(LS_BIN) $(CAT_BIN) $(GREP_BIN) $(LESS_BIN) $(TAIL_BIN) $(HEAD_BIN) $(SHELL_TEST_BIN) $(PS_BIN) $(FREE_BIN) $(UPTIME_BIN) $(KILL_BIN) $(BASENAME_BIN) $(DIRNAME_BIN) $(SEQ_BIN) $(EXPR_BIN) $(TESTGNU_BIN) $(CP_BIN) $(RM_BIN) $(MV_BIN) $(TOUCH_BIN) $(WC_BIN) $(SED_BIN) $(NANO_BIN) $(HEDGNU_BIN) $(WCTEST_BIN) $(REGTEST_BIN) $(SEDTEST_BIN) $(GREPTEST_BIN) $(PIPEPROBE_BIN) $(SUBPRB_BIN) $(HEDTEST_BIN) $(TAILGN_BIN) $(CUT_BIN) $(CUTTEST_BIN) $(TR_BIN) $(TRTEST_BIN) $(PASTE_BIN) $(PASTE_T_BIN) $(FOLD_BIN) $(FOLDTEST_BIN) $(NL_BIN) $(NLTEST_BIN) $(COMM_BIN) $(COMMTEST_BIN) $(TSORT_BIN) $(TSORT_T_BIN) $(EXPAND_BIN) $(EXPAND_T_BIN) $(UNEXPAND_BIN) $(UNEXPAND_T_BIN) $(CKSUM_BIN) $(CKSUM_T_BIN) $(FATBIG_T_BIN) $(STAGE4K_T_BIN) $(LFN_T_BIN) $(EXT2ROOT_BIN) $(MD5SUM_BIN) $(MD5SUM_T_BIN) $(TAC_BIN) $(TACTEST_BIN) $(CMP_BIN) $(CMPTEST_BIN) $(TAILTEST_BIN) $(PROCCHLD_BIN) $(PROCTEST_BIN) $(SIGTEST_BIN) $(SPAWNEXCHILD_BIN) $(LKSTEST_BIN) $(SORT_BIN) $(UNIQ_BIN) $(PING_BIN) $(NC_BIN) $(IFCONFIG_BIN) $(MONITOR_BIN) $(MONITOR_TEST_BIN) $(SHELL_TEST2_BIN) $(MKDIR_BIN) $(SHELL_TEST3_BIN) $(PONG_BIN) $(MILLIPEDE_BIN) $(DOOM_BIN) $(FILES_BIN) $(CALC_BIN) $(XCALC_BIN) $(ANTFARM_BIN) $(XEYES_BIN) $(XNIBBLER_BIN) $(CLOCK_BIN) $(SYSMON_BIN) $(HEX_BIN) $(TASKS_BIN) $(FIND_BIN) $(DIFF_BIN) $(NOTES_BIN) $(UNIT_BIN) $(WK1C_T_BIN) $(FILEDIALOG_ARROW_T_BIN) $(DIALOG_TEST_BIN) $(SQLTEST_BIN): .EXTRA_PREREQS += src/user/linker.ld
$(MEM_TEST_BIN) $(FILE_IO_BIN) $(CONSOLE_BIN) $(SPAWN_TEST_BIN) $(FORK_TEST_BIN) $(HEAP_TEST_BIN) $(GRAPHICS_TEST_BIN) $(WSRF_T_BIN) $(SMP_TEST_BIN) $(SCHED_TEST_BIN) $(PIPETEST_BIN) $(NETTEST_BIN) $(NETFIX_BIN) $(TIMEOUT_BIN) $(NFSTEST_BIN) $(DESKTOP_BIN) $(EDITOR_BIN) $(EDITOR_T_BIN) $(APPS_T_BIN) $(PONG_T_BIN) $(STRESS_TEST_BIN) $(FPU_T_BIN) $(GFXBENCH_BIN) $(MATH_T_BIN) $(THRD_T_BIN) $(TLS_T_BIN) $(DNSTST_BIN) $(CXXSMOKE_BIN) $(CXX_T_BIN) $(CXX_RTTI_T_BIN) $(IPC_T_BIN) $(MMTEST_T_BIN) $(TORTURE_T_BIN) $(BIG_BIN) $(ICU_SMOKE_BIN) $(ERRNO_TEST_BIN) $(SOCK2TST_BIN) $(POLLTST_BIN) $(POLLTSTBRK_BIN) $(BLKTEST_BIN) $(RANDTST_BIN) $(HELLO_BIN) $(SH_BIN) $(LS_BIN) $(CAT_BIN) $(GREP_BIN) $(LESS_BIN) $(TAIL_BIN) $(HEAD_BIN) $(SHELL_TEST_BIN) $(PS_BIN) $(FREE_BIN) $(UPTIME_BIN) $(KILL_BIN) $(BASENAME_BIN) $(DIRNAME_BIN) $(SEQ_BIN) $(EXPR_BIN) $(TESTGNU_BIN) $(CP_BIN) $(RM_BIN) $(MV_BIN) $(TOUCH_BIN) $(WC_BIN) $(SED_BIN) $(NANO_BIN) $(HEDGNU_BIN) $(WCTEST_BIN) $(REGTEST_BIN) $(SEDTEST_BIN) $(GREPTEST_BIN) $(PIPEPROBE_BIN) $(SUBPRB_BIN) $(HEDTEST_BIN) $(TAILGN_BIN) $(CUT_BIN) $(CUTTEST_BIN) $(TR_BIN) $(TRTEST_BIN) $(PASTE_BIN) $(PASTE_T_BIN) $(FOLD_BIN) $(FOLDTEST_BIN) $(NL_BIN) $(NLTEST_BIN) $(COMM_BIN) $(COMMTEST_BIN) $(TSORT_BIN) $(TSORT_T_BIN) $(EXPAND_BIN) $(EXPAND_T_BIN) $(UNEXPAND_BIN) $(UNEXPAND_T_BIN) $(CKSUM_BIN) $(CKSUM_T_BIN) $(FATBIG_T_BIN) $(STAGE4K_T_BIN) $(LFN_T_BIN) $(EXT2ROOT_BIN) $(MD5SUM_BIN) $(MD5SUM_T_BIN) $(TAC_BIN) $(TACTEST_BIN) $(CMP_BIN) $(CMPTEST_BIN) $(TAILTEST_BIN) $(PROCCHLD_BIN) $(PROCTEST_BIN) $(SIGTEST_BIN) $(SPAWNEXCHILD_BIN) $(LKSTEST_BIN) $(SORT_BIN) $(UNIQ_BIN) $(PING_BIN) $(NC_BIN) $(IFCONFIG_BIN) $(MONITOR_BIN) $(MONITOR_TEST_BIN) $(SHELL_TEST2_BIN) $(MKDIR_BIN) $(SHELL_TEST3_BIN) $(PONG_BIN) $(MILLIPEDE_BIN) $(STARDUST_BIN) $(FILES_BIN) $(CALC_BIN) $(XCALC_BIN) $(ANTFARM_BIN) $(XEYES_BIN) $(XNIBBLER_BIN) $(CLOCK_BIN) $(SYSMON_BIN) $(HEX_BIN) $(TASKS_BIN) $(FIND_BIN) $(DIFF_BIN) $(NOTES_BIN) $(UNIT_BIN) $(WK1C_T_BIN) $(FILEDIALOG_ARROW_T_BIN) $(DIALOG_TEST_BIN) $(SQLTEST_BIN): .EXTRA_PREREQS += src/user/linker.ld


$(SQLITE_DIR)/sqlite3.c:
	cd third_party && sha256sum -c sqlite-amalgamation-3490200.zip.sums && \
	  unzip -oq sqlite-amalgamation-3490200.zip -d .

# Side effect of the extraction above: sqlite3.h lands next to sqlite3.c.
# Declared so a pristine tree resolves the header (make would otherwise stop
# with "No rule to make target ...sqlite3.h" on the first disk.img build).
$(SQLITE_DIR)/sqlite3.h: $(SQLITE_DIR)/sqlite3.c

$(OBJ_DIR)/sqlite3.o: $(SQLITE_DIR)/sqlite3.c
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -Os -ffunction-sections -fdata-sections \
	  -Wno-unused-parameter $(SQLITE_DEFS) -I$(SQLITE_DIR) \
	  -c $< -o $@

$(OBJ_DIR)/sqlite_os.o: src/user/sqlite_os.c $(USER_HDRS) $(SQLITE_DIR)/sqlite3.h
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(SQLITE_DEFS) -I$(SQLITE_DIR) -c $< -o $@

$(OBJ_DIR)/sqlite_test.o: src/user/sqlite_test.c $(USER_HDRS) $(SQLITE_DIR)/sqlite3.h
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(SQLITE_DEFS) -I$(SQLITE_DIR) -c $< -o $@

$(SQLTEST_BIN): $(OBJ_DIR)/sqlite_test.o $(OBJ_DIR)/sqlite_os.o $(OBJ_DIR)/sqlite3.o $(OBJ_DIR)/libc.a
	$(LD) -T src/user/linker.ld -e _start --gc-sections -o $(OBJ_DIR)/sqltest.elf $(OBJ_DIR)/sqlite_test.o $(OBJ_DIR)/sqlite_os.o $(OBJ_DIR)/sqlite3.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/sqltest.elf $(SQLTEST_BIN)

# =============================================================================
# LibreOffice Application Suite & In-Guest E2E Test Suite (LO_TEST.BIN)
# =============================================================================

LO_TEST_BIN = $(OBJ_DIR)/lo_test.bin
LO_TEST_SRC = src/user/libreoffice/test/lo_test.c
LO_TEST_OBJ = $(OBJ_DIR)/lo_test.o

LO_X11_DIR ?= third_party/x11/build/$(ARCH)
LO_HDRS = $(wildcard src/user/libreoffice/include/*.h)

LO_INCLUDES = -Isrc/user/libreoffice/include \
              -I$(LO_X11_DIR)/prefix/include \
              -I$(LO_X11_DIR)/prefix/include/freetype2 \
              -Ithird_party/sqlite-amalgamation-3490200 \
              -Isrc/user/x11/include \
              -Isrc/user_include \
              -Isrc/libc/include \
              -Isrc/include

LO_CORE_OBJS ?= $(OBJ_DIR)/lo_zip.o \
                $(OBJ_DIR)/lo_xml.o \
                $(OBJ_DIR)/lo_vcl.o \
                $(OBJ_DIR)/lo_ui.o \
                $(OBJ_DIR)/lo_writer.o \
                $(OBJ_DIR)/lo_calc.o \
                $(OBJ_DIR)/lo_impress.o \
                $(OBJ_DIR)/lo_draw.o \
                $(OBJ_DIR)/lo_math.o \
                $(OBJ_DIR)/lo_base.o \
                $(OBJ_DIR)/lo_soffice.o

LO_OBJ_DEPS = $(OBJ_DIR)/sqlite_os.o \
              $(OBJ_DIR)/sqlite3.o \
              $(OBJ_DIR)/libcxx.a \
              $(OBJ_DIR)/libc.a

LO_X11_LIBS = $(LO_X11_DIR)/prefix/lib/libexpat.a \
              $(LO_X11_DIR)/prefix/lib/libfreetype.a \
              $(LO_X11_DIR)/prefix/lib/libpng16.a \
              $(LO_X11_DIR)/prefix/lib/libz.a \
              $(LO_X11_DIR)/prefix/lib/libX11.a \
              $(LO_X11_DIR)/prefix/lib/libxcb.a \
              $(LO_X11_DIR)/prefix/lib/libXau.a

LO_LIBS = $(LO_OBJ_DEPS) $(LO_X11_LIBS)

# Ensure X11 client & FreeType2 static libraries exist before compiling/linking
# LibreOffice (also serialized after x11-staged when using the same build dir).
.PHONY: lo-x11-libs
lo-x11-libs: $(OBJ_DIR)/libc.a $(OBJ_DIR)/crt0.o $(OBJ_DIR)/libcxx.a
ifeq ($(X11_BUILD_DIR),$(LO_X11_DIR))
ifneq ($(filter icewm,$(DESKTOP))$(filter lo_test,$(MODE)),)
lo-x11-libs: x11-staged
endif
endif
	@if [ -f "$(LO_X11_DIR)/prefix/lib/libX11.a" ] && \
	    [ -f "$(LO_X11_DIR)/prefix/lib/libfreetype.a" ] && \
	    [ -f "$(LO_X11_DIR)/prefix/lib/libexpat.a" ] && \
	    [ -f "$(LO_X11_DIR)/prefix/lib/libpng16.a" ] && \
	    [ -f "$(LO_X11_DIR)/prefix/lib/libz.a" ]; then \
	  exit 0; \
	fi; \
	echo "[libreoffice] building X11 & FreeType2 prerequisites (third_party/x11/build.sh --arch $(ARCH) --stage all)"; \
	bash third_party/x11/build.sh --arch $(ARCH) --stage all -j $(or $(X11_JOBS),8)

LO_COMP_DEPS = $(USER_HDRS) $(LO_HDRS) $(SQLITE_DIR)/sqlite3.h | lo-x11-libs

$(OBJ_DIR)/lo_zip.o: src/user/libreoffice/core/lo_zip.c $(LO_COMP_DEPS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(LO_INCLUDES) -c $< -o $@

$(OBJ_DIR)/lo_xml.o: src/user/libreoffice/core/lo_xml.c $(LO_COMP_DEPS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(LO_INCLUDES) -c $< -o $@

$(OBJ_DIR)/lo_vcl.o: src/user/libreoffice/core/lo_vcl.c $(LO_COMP_DEPS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(LO_INCLUDES) -c $< -o $@

$(OBJ_DIR)/lo_ui.o: src/user/libreoffice/core/lo_ui.c $(LO_COMP_DEPS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(LO_INCLUDES) -c $< -o $@

$(OBJ_DIR)/liblocore.a: $(OBJ_DIR)/lo_zip.o $(OBJ_DIR)/lo_xml.o $(OBJ_DIR)/lo_vcl.o $(OBJ_DIR)/lo_ui.o
	@mkdir -p $(OBJ_DIR)
	$(AR) rcs $@.$$$$ $^ && mv -f $@.$$$$ $@

$(OBJ_DIR)/lo_writer.o: src/user/libreoffice/writer/lo_writer.c $(LO_COMP_DEPS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(LO_INCLUDES) -c $< -o $@

$(OBJ_DIR)/lo_calc.o: src/user/libreoffice/calc/lo_calc.c $(LO_COMP_DEPS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(LO_INCLUDES) -c $< -o $@

$(OBJ_DIR)/lo_impress.o: src/user/libreoffice/impress/lo_impress.c $(LO_COMP_DEPS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(LO_INCLUDES) -c $< -o $@

$(OBJ_DIR)/lo_draw.o: src/user/libreoffice/draw/lo_draw.c $(LO_COMP_DEPS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(LO_INCLUDES) -c $< -o $@

$(OBJ_DIR)/lo_math.o: src/user/libreoffice/math/lo_math.c $(LO_COMP_DEPS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(LO_INCLUDES) -c $< -o $@

$(OBJ_DIR)/lo_base.o: src/user/libreoffice/base/lo_base.c $(LO_COMP_DEPS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(LO_INCLUDES) -c $< -o $@

$(OBJ_DIR)/lo_soffice.o: src/user/libreoffice/soffice/lo_soffice.c $(LO_COMP_DEPS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(LO_INCLUDES) -c $< -o $@

LO_TEST_SRCS = $(wildcard src/user/libreoffice/test/*.c)

$(LO_TEST_OBJ): $(LO_TEST_SRC) $(LO_TEST_SRCS) $(LO_COMP_DEPS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(LO_INCLUDES) -c $< -o $@

$(LO_TEST_BIN): $(LO_TEST_OBJ) $(LO_CORE_OBJS) $(LO_OBJ_DEPS) src/user/linker.ld | lo-x11-libs
	$(LD) -T src/user/linker.ld -e _start --gc-sections \
	  -o $(OBJ_DIR)/lo_test.elf \
	  $(LO_TEST_OBJ) $(LO_CORE_OBJS) $(LO_OBJ_DEPS) $(LO_X11_LIBS)
	$(OBJCOPY) -O binary $(OBJ_DIR)/lo_test.elf $(LO_TEST_BIN)

SOFFICE_BIN  = $(OBJ_DIR)/soffice.bin
SWRITER_BIN  = $(OBJ_DIR)/swriter.bin
SCALC_BIN    = $(OBJ_DIR)/scalc.bin
SIMPRESS_BIN = $(OBJ_DIR)/simpress.bin
SDRAW_BIN    = $(OBJ_DIR)/sdraw.bin
SMATH_BIN    = $(OBJ_DIR)/smath.bin
SBASE_BIN    = $(OBJ_DIR)/sbase.bin

LIBREOFFICE_BINS = $(SOFFICE_BIN) $(SWRITER_BIN) $(SCALC_BIN) $(SIMPRESS_BIN) $(SDRAW_BIN) $(SMATH_BIN) $(SBASE_BIN)

$(OBJ_DIR)/soffice_main.o: src/user/libreoffice/soffice/soffice_main.c $(LO_COMP_DEPS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(LO_INCLUDES) -c $< -o $@

$(OBJ_DIR)/writer_main.o: src/user/libreoffice/writer/writer_main.c $(LO_COMP_DEPS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(LO_INCLUDES) -c $< -o $@

$(OBJ_DIR)/calc_main.o: src/user/libreoffice/calc/calc_main.c $(LO_COMP_DEPS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(LO_INCLUDES) -c $< -o $@

$(OBJ_DIR)/impress_main.o: src/user/libreoffice/impress/impress_main.c $(LO_COMP_DEPS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(LO_INCLUDES) -c $< -o $@

$(OBJ_DIR)/draw_main.o: src/user/libreoffice/draw/draw_main.c $(LO_COMP_DEPS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(LO_INCLUDES) -c $< -o $@

$(OBJ_DIR)/math_main.o: src/user/libreoffice/math/math_main.c $(LO_COMP_DEPS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(LO_INCLUDES) -c $< -o $@

$(OBJ_DIR)/base_main.o: src/user/libreoffice/base/base_main.c $(LO_COMP_DEPS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(LO_INCLUDES) -c $< -o $@

$(SOFFICE_BIN): $(OBJ_DIR)/soffice_main.o $(LO_CORE_OBJS) $(LO_OBJ_DEPS) src/user/linker.ld | lo-x11-libs
	$(LD) -T src/user/linker.ld -e _start --gc-sections \
	  -o $(OBJ_DIR)/soffice.elf \
	  $(OBJ_DIR)/soffice_main.o $(LO_CORE_OBJS) $(LO_OBJ_DEPS) $(LO_X11_LIBS)
	$(OBJCOPY) -O binary $(OBJ_DIR)/soffice.elf $(SOFFICE_BIN)

$(SWRITER_BIN): $(OBJ_DIR)/writer_main.o $(LO_CORE_OBJS) $(LO_OBJ_DEPS) src/user/linker.ld | lo-x11-libs
	$(LD) -T src/user/linker.ld -e _start --gc-sections \
	  -o $(OBJ_DIR)/swriter.elf \
	  $(OBJ_DIR)/writer_main.o $(LO_CORE_OBJS) $(LO_OBJ_DEPS) $(LO_X11_LIBS)
	$(OBJCOPY) -O binary $(OBJ_DIR)/swriter.elf $(SWRITER_BIN)

$(SCALC_BIN): $(OBJ_DIR)/calc_main.o $(LO_CORE_OBJS) $(LO_OBJ_DEPS) src/user/linker.ld | lo-x11-libs
	$(LD) -T src/user/linker.ld -e _start --gc-sections \
	  -o $(OBJ_DIR)/scalc.elf \
	  $(OBJ_DIR)/calc_main.o $(LO_CORE_OBJS) $(LO_OBJ_DEPS) $(LO_X11_LIBS)
	$(OBJCOPY) -O binary $(OBJ_DIR)/scalc.elf $(SCALC_BIN)

$(SIMPRESS_BIN): $(OBJ_DIR)/impress_main.o $(LO_CORE_OBJS) $(LO_OBJ_DEPS) src/user/linker.ld | lo-x11-libs
	$(LD) -T src/user/linker.ld -e _start --gc-sections \
	  -o $(OBJ_DIR)/simpress.elf \
	  $(OBJ_DIR)/impress_main.o $(LO_CORE_OBJS) $(LO_OBJ_DEPS) $(LO_X11_LIBS)
	$(OBJCOPY) -O binary $(OBJ_DIR)/simpress.elf $(SIMPRESS_BIN)

$(SDRAW_BIN): $(OBJ_DIR)/draw_main.o $(LO_CORE_OBJS) $(LO_OBJ_DEPS) src/user/linker.ld | lo-x11-libs
	$(LD) -T src/user/linker.ld -e _start --gc-sections \
	  -o $(OBJ_DIR)/sdraw.elf \
	  $(OBJ_DIR)/draw_main.o $(LO_CORE_OBJS) $(LO_OBJ_DEPS) $(LO_X11_LIBS)
	$(OBJCOPY) -O binary $(OBJ_DIR)/sdraw.elf $(SDRAW_BIN)

$(SMATH_BIN): $(OBJ_DIR)/math_main.o $(LO_CORE_OBJS) $(LO_OBJ_DEPS) src/user/linker.ld | lo-x11-libs
	$(LD) -T src/user/linker.ld -e _start --gc-sections \
	  -o $(OBJ_DIR)/smath.elf \
	  $(OBJ_DIR)/math_main.o $(LO_CORE_OBJS) $(LO_OBJ_DEPS) $(LO_X11_LIBS)
	$(OBJCOPY) -O binary $(OBJ_DIR)/smath.elf $(SMATH_BIN)

$(SBASE_BIN): $(OBJ_DIR)/base_main.o $(LO_CORE_OBJS) $(LO_OBJ_DEPS) src/user/linker.ld | lo-x11-libs
	$(LD) -T src/user/linker.ld -e _start --gc-sections \
	  -o $(OBJ_DIR)/sbase.elf \
	  $(OBJ_DIR)/base_main.o $(LO_CORE_OBJS) $(LO_OBJ_DEPS) $(LO_X11_LIBS)
	$(OBJCOPY) -O binary $(OBJ_DIR)/sbase.elf $(SBASE_BIN)

.PHONY: lo_test lo_test_build lo_test_run libreoffice_test lo_apps libreoffice
lo_test: $(LO_TEST_BIN)
lo_apps: $(LIBREOFFICE_BINS)
libreoffice: $(LIBREOFFICE_BINS)

lo_test_build:
	$(MAKE) MODE=lo_test $(TARGET) disk.img

lo_test_run:
	@if [ ! -f $(TARGET) ] || [ ! -f disk.img ]; then $(MAKE) MODE=lo_test lo_test_build; fi
	$(QEMU_CMD)

libreoffice_test:
	python3 tools/run_libreoffice_test.py --arch $(ARCH) $(LO_TEST_ARGS)


# --- IceWM session (icewm.md §4.3/§4.5, lane session) --------------------
# XSESSION.BIN: the X session launcher (src/user/x11sess/xsession.c).  The
# named-AF_UNIX readiness probe compiles in only when the kernel ABI has the
# lane-kern named-socket rows (icewm.md §4.1); before that XSESSION uses a
# fixed grace period and logs that it does.
XSESSION_BIN = $(OBJ_DIR)/xsession.bin
X11SESS_DEFS := $(if $(shell grep -qs 'SYS_BIND' src/include/syscall.h && echo y),-DX11SESS_HAVE_NAMED_UNIX)
X11SESS_HDRS = src/user/x11sess/xsess_probe.h src/user/x11sess/xsess_services.h $(USER_HDRS)
$(OBJ_DIR)/x11sess_xsession.o: src/user/x11sess/xsession.c $(X11SESS_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(X11SESS_DEFS) -c $< -o $@
$(OBJ_DIR)/x11sess_probe.o: src/user/x11sess/xsess_probe.c $(X11SESS_HDRS) src/include/syscall.h
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) $(X11SESS_DEFS) -c $< -o $@
$(XSESSION_BIN): $(OBJ_DIR)/x11sess_xsession.o $(OBJ_DIR)/x11sess_probe.o $(OBJ_DIR)/libc.a src/user/linker.ld
	$(LD) -T src/user/linker.ld -e _start --gc-sections -o $(OBJ_DIR)/xsession.elf $(OBJ_DIR)/x11sess_xsession.o $(OBJ_DIR)/x11sess_probe.o $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(OBJ_DIR)/xsession.elf $(XSESSION_BIN)
.PHONY: xsession
xsession: $(XSESSION_BIN)

# Stub X binaries (src/user/x11sess/xstub.c) laid out like a real
# $(X11_BUILD_DIR) (bin/ + disk/), for exercising XSESSION.BIN before the
# X stack exists:  make icewm-stubs && make DESKTOP=icewm X11_BUILD_DIR=obj/<arch>/x11stub disk.img
# The server stub "crashes" after 4 s, so the session must fall back to
# DESKTOP.BIN (run_icewm_test.py --stubs checks exactly that).
X11STUB_DIR = $(OBJ_DIR)/x11stub
X11STUB_BINS = $(X11STUB_DIR)/bin/XHOBBY.BIN $(X11STUB_DIR)/bin/ICEWM.BIN $(X11STUB_DIR)/bin/ICEWMBG.BIN
$(OBJ_DIR)/x11stub_role%.o: src/user/x11sess/xstub.c $(USER_HDRS)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(USER_CFLAGS) -DXSTUB_ROLE=$* -c $< -o $@
$(X11STUB_DIR)/role%.bin: $(OBJ_DIR)/x11stub_role%.o $(OBJ_DIR)/libc.a src/user/linker.ld
	@mkdir -p $(X11STUB_DIR)
	$(LD) -T src/user/linker.ld -e _start --gc-sections -o $(X11STUB_DIR)/role$*.elf $< $(OBJ_DIR)/libc.a
	$(OBJCOPY) -O binary $(X11STUB_DIR)/role$*.elf $@
$(X11STUB_DIR)/bin/XHOBBY.BIN: $(X11STUB_DIR)/role1.bin
	@mkdir -p $(dir $@) && cp $< $@
$(X11STUB_DIR)/bin/ICEWM.BIN: $(X11STUB_DIR)/role2.bin
	@mkdir -p $(dir $@) && cp $< $@
$(X11STUB_DIR)/bin/ICEWMBG.BIN: $(X11STUB_DIR)/role3.bin
	@mkdir -p $(dir $@) && cp $< $@
.PHONY: icewm-stubs
icewm-stubs: $(X11STUB_BINS)
	@mkdir -p $(X11STUB_DIR)/disk/X11 $(X11STUB_DIR)/disk/ICEWM/themes/default
	@printf '# stub session env (lane session test)\nXSTUB=1\n' > $(X11STUB_DIR)/disk/X11/XSESSION.ENV
	@printf '<fontconfig></fontconfig>\n' > $(X11STUB_DIR)/disk/X11/FONTS.CNF
	@printf '# stub IceWM preferences (long-name staging probe)\n' > $(X11STUB_DIR)/disk/ICEWM/preferences
	@printf 'Look="flat"\n' > $(X11STUB_DIR)/disk/ICEWM/themes/default/default.theme
	@echo "[icewm-stubs] stub X11 build dir: $(X11STUB_DIR)"

# Resolve the X stack for a DESKTOP=icewm disk (icewm.md §4.5): use
# $(X11_BUILD_DIR) when it carries the required binaries, else build it from
# source with third_party/x11/build.sh (default build dir only — an explicit
# X11_BUILD_DIR that lacks them is an error, never a silent rebuild).
X11_REQUIRED_BINS = XHOBBY.BIN ICEWM.BIN
# cp/x3: a build dir that already HAS XHOBBY.BIN/ICEWM.BIN used to be taken
# as-is, so a tree whose server or window-manager sources changed (C4-x2's
# one-screen DDX, MIT-SHM, IceWM patches) kept booting whatever the dir was
# first built with.  When any input of a stage is newer than the dir's last
# check of that stage, the stage is re-run; build.sh's content keys make that
# a no-op (a few seconds) when nothing really changed.
X11_COMMON_INPUTS = third_party/x11/build.sh third_party/x11/cross $(OBJ_DIR)/libc.a
X11_server_INPUTS = third_party/x11/ddx third_party/x11/patches/xserver \
  third_party/x11/build-server.sh third_party/x11/pins/server.txt
X11_icewm_INPUTS = third_party/x11/icewm third_party/x11/patches/icewm \
  third_party/x11/build-icewm.sh third_party/x11/pins/icewm.txt
# The runtime prerequisites build.sh links every flat .BIN against: listing
# them here makes the outer make build them first, so build.sh's own
# `make obj/<arch>/libc.a` is a no-op instead of rewriting libc.a while a
# parallel sibling recipe is linking against it.
.PHONY: x11-staged
x11-staged: $(OBJ_DIR)/libc.a $(OBJ_DIR)/crt0.o $(OBJ_DIR)/libcxx.a
	@missing=""; for b in $(X11_REQUIRED_BINS); do [ -f "$(X11_BUILD_DIR)/bin/$$b" ] || missing="$$missing $$b"; done; \
	if [ -z "$$missing" ] && [ "$(X11_BUILD_DIR)" = "third_party/x11/build/$(ARCH)" ] && [ -f third_party/x11/build.sh ]; then \
	  for st in server icewm; do \
	    case $$st in server) ins="$(X11_server_INPUTS)";; *) ins="$(X11_icewm_INPUTS)";; esac; \
	    chk="$(X11_BUILD_DIR)/.$$st-inputs-checked"; \
	    new=""; [ -f "$$chk" ] && new="$$(find $$ins $(X11_COMMON_INPUTS) -newer "$$chk" 2>/dev/null | head -1)"; \
	    if [ ! -f "$$chk" ] || [ -n "$$new" ]; then \
	      echo "[x11] $$st inputs changed$${new:+ ($$new)}: re-running build.sh --stage $$st (cached when the key matches)"; \
	      bash third_party/x11/build.sh --arch $(ARCH) --stage $$st -j $(or $(X11_JOBS),8) || exit 1; \
	      touch "$$chk"; fi; \
	  done; fi; \
	if [ -z "$$missing" ]; then echo "[x11] using $(X11_BUILD_DIR)"; exit 0; fi; \
	if [ "$(X11_BUILD_DIR)" != "third_party/x11/build/$(ARCH)" ]; then \
	  echo "[x11] ERROR: X11_BUILD_DIR=$(X11_BUILD_DIR) lacks:$$missing (expected in $(X11_BUILD_DIR)/bin/)"; exit 1; fi; \
	if [ ! -f third_party/x11/build.sh ]; then \
	  echo "[x11] ERROR: DESKTOP=icewm needs the X11 stack (missing:$$missing in $(X11_BUILD_DIR)/bin/)"; \
	  echo "[x11]        and third_party/x11/build.sh is not in this tree yet (icewm.md §4.2)."; \
	  echo "[x11]        Point X11_BUILD_DIR at a prebuilt tree, or try the launcher with stubs:"; \
	  echo "[x11]          make ARCH=$(ARCH) icewm-stubs && make ARCH=$(ARCH) DESKTOP=icewm X11_BUILD_DIR=$(X11STUB_DIR) run"; \
	  echo "[x11]        Or boot the original native desktop:  make ARCH=$(ARCH) DESKTOP=hobby run"; \
	  exit 1; fi; \
	echo "[x11] missing:$$missing - building the X11 stack from source (third_party/x11/build.sh --arch $(ARCH) --stage all)"; \
	bash third_party/x11/build.sh --arch $(ARCH) --stage all -j $(or $(X11_JOBS),8); \
	for b in $(X11_REQUIRED_BINS); do [ -f "$(X11_BUILD_DIR)/bin/$$b" ] || { echo "[x11] ERROR: build.sh did not produce $(X11_BUILD_DIR)/bin/$$b"; exit 1; }; done

# icewm.md §9 (lane apps): HBHOST.BIN, the native-app host IceWM's menu
# launches every HobbyOS program through.  It compiles this tree's desktop
# code (desktop.c, window.c, graphics.c) so it is rebuilt here whenever
# those change -- via build.sh's "hbhost" sub-step, against the X client
# libraries in X11_PREFIX (default: the build dir's own prefix).
X11_PREFIX ?= $(X11_BUILD_DIR)/prefix
HBHOST_SRCS = src/user/hbhost/hbhost.c src/user/hbhost/hbhost_desk.c src/user/hbhost/hbhost.h \
  src/user/desktop.c src/user/graphics/graphics.c src/user/graphics/window.c src/user/games_scan.c \
  src/include/vdisplay.h src/include/syscall.h src/user_include/graphics/window.h
$(X11_BUILD_DIR)/bin/HBHOST.BIN: $(HBHOST_SRCS) $(OBJ_DIR)/libc.a $(OBJ_DIR)/crt0.o | x11-staged
	@if [ -f "$(X11_PREFIX)/lib/libX11.a" ]; then \
	  X11_BUILD_DIR=$(abspath $(X11_BUILD_DIR)) bash third_party/x11/build.sh --arch $(ARCH) \
	    --prefix $(abspath $(X11_PREFIX)) --stage icewm --only hbhost -j $(or $(X11_JOBS),8); \
	elif [ -f "$@" ]; then echo "[hbhost] WARN: no libX11 under X11_PREFIX=$(X11_PREFIX); keeping $@"; touch "$@"; \
	else echo "[hbhost] ERROR: building HBHOST.BIN needs the X client libs: set X11_PREFIX (no $(X11_PREFIX)/lib/libX11.a)"; exit 1; fi
ifeq ($(DESKTOP),icewm)
disk.img: $(X11_BUILD_DIR)/bin/HBHOST.BIN
endif

# The DESKTOP knob's disk/kernel wiring.  The stamp prerequisites change no
# file on the hobby disk; the icewm ones only exist under DESKTOP=icewm.
$(OBJ_DIR)/main.o: $(DESKTOP_FILE)
disk.img: $(DESKTOP_FILE)
ifeq ($(DESKTOP),icewm)
disk.img: $(XSESSION_BIN) x11-staged
endif

# GNU make port: stay out of the giant prerequisite lists above (they are
# merge-owner territory) and hang MAKE.BIN off linker.ld + the disk recipe
# with target-specific rules of its own.
$(MAKE_BIN): .EXTRA_PREREQS += src/user/linker.ld
disk.img: $(MAKE_BIN)

# [inos-build-kernel] the in-OS tar extractor rides the disk too (staged
# into /TOOLS by tools/selfhost-stage.sh --tools).
$(TAR_BIN): .EXTRA_PREREQS += src/user/linker.ld
disk.img: $(TAR_BIN)

# [inos-build-kernel] `make run` completeness (2026-10-15): every disk
# ships a browser and the in-OS build toolchain; each is built here when no
# cached copy exists (rules above; see the completeness block near the
# browser rules).
disk.img: browser-staged tools-staged

# The browser's TLS trust store is a disk input, not a build artefact: if the
# bundle is missing the disk must not be built silently-https-broken.
disk.img: certs/cacert.pem

# LibreOffice suite (`make run` completeness): build and stage all 7 apps into
# every disk.img (skipped only when X11_BUILD_DIR is the synthetic x11stub dir).
# cp-sync (merge of main): ...and when the X client prefix the suite links
# against has not been built.  Without that, lo-x11-libs would run
# third_party/x11/build.sh --stage all (a from-source X stack build) inside
# every `make disk.img`, which the cyberpunk gate trees do not carry.
# LO_ON_DISK=1 forces the suite in, LO_ON_DISK= keeps it out.
LO_ON_DISK ?= $(if $(filter %/x11stub,$(X11_BUILD_DIR)),,$(if $(wildcard $(LO_X11_DIR)/prefix/lib/libX11.a),1,))
ifneq ($(LO_ON_DISK),)
disk.img: $(LIBREOFFICE_BINS)
endif
ifeq ($(MODE),lo_test)
disk.img: $(LO_TEST_BIN) $(LIBREOFFICE_BINS) $(XSESSION_BIN) x11-staged
endif

# ncurses port: the acceptance program + the hbterm terminfo tree live on
# IceWM disks (the curses stage runs with the X stack they are built from;
# stage-disk.sh copies the stage's disk/TERMINFO tree).
ifeq ($(DESKTOP),icewm)
disk.img: $(CURSES_BIN)
ifneq ($(MEDIA_SKIP),1)
disk.img: $(GTK_BIN) $(PAROLE_BIN)
endif
endif

disk.img: $(FSCKEXT4_BIN) $(OOMSWAP_BIN) $(INSTALL_BIN) $(FBCON_BIN)
disk.img: $(TARGET) $(MEM_TEST_BIN) $(FILE_IO_BIN) $(CONSOLE_BIN) $(FORK_TEST_BIN) $(HEAP_TEST_BIN) $(SPAWN_TEST_BIN) $(GRAPHICS_TEST_BIN) $(WSRF_T_BIN) $(SMP_TEST_BIN) $(SCHED_TEST_BIN) $(PIPETEST_BIN) $(NETTEST_BIN) $(TIMEOUT_BIN) $(NFSTEST_BIN) $(DESKTOP_BIN) $(EDITOR_BIN) $(EDITOR_T_BIN) $(DIALOG_TEST_BIN) $(PONG_T_BIN) $(STRESS_TEST_BIN) $(FPU_T_BIN) $(GFXBENCH_BIN) $(MATH_T_BIN) $(ERRNO_TEST_BIN) $(SOCK2TST_BIN) $(POLLTST_BIN) $(POLLTSTBRK_BIN) $(BLKTEST_BIN) $(RANDTST_BIN) $(DNSTST_BIN) $(NETFIX_BIN) $(CXXSMOKE_BIN) $(HELLO_BIN) $(SH_BIN) $(LS_BIN) $(CAT_BIN) $(GREP_BIN) $(LESS_BIN) $(TAIL_BIN) $(HEAD_BIN) $(SHELL_TEST_BIN) $(PS_BIN) $(FREE_BIN) $(UPTIME_BIN) $(KILL_BIN) $(BASENAME_BIN) $(DIRNAME_BIN) $(SEQ_BIN) $(EXPR_BIN) $(TESTGNU_BIN) $(CP_BIN) $(RM_BIN) $(MV_BIN) $(TOUCH_BIN) $(WC_BIN) $(SED_BIN) $(HEDGNU_BIN) $(WCTEST_BIN) $(CUTTEST_BIN) $(TR_BIN) $(TRTEST_BIN) $(PASTE_BIN) $(PASTE_T_BIN) $(FOLD_BIN) $(FOLDTEST_BIN) $(NL_BIN) $(NLTEST_BIN) $(COMM_BIN) $(COMMTEST_BIN) $(TSORT_BIN) $(TSORT_T_BIN) $(EXPAND_BIN) $(EXPAND_T_BIN) $(UNEXPAND_BIN) $(UNEXPAND_T_BIN) $(CKSUM_BIN) $(CKSUM_T_BIN) $(FATBIG_T_BIN) $(STAGE4K_T_BIN) $(LFN_T_BIN) $(EXT2ROOT_BIN) $(MD5SUM_BIN) $(MD5SUM_T_BIN) $(TAC_BIN) $(TACTEST_BIN) $(CMP_BIN) $(CMPTEST_BIN) $(REGTEST_BIN) $(SEDTEST_BIN) $(GREPTEST_BIN) $(SUBPRB_BIN) $(PIPEPROBE_BIN) $(HEDTEST_BIN) $(TAILGN_BIN) $(CUT_BIN) $(TAILTEST_BIN) $(PROCCHLD_BIN) $(PROCTEST_BIN) $(LKSTEST_BIN) $(SORT_BIN) $(UNIQ_BIN) $(PING_BIN) $(NC_BIN) $(IFCONFIG_BIN) $(SHELL_TEST2_BIN) $(MKDIR_BIN) $(SHELL_TEST3_BIN) $(PONG_BIN) $(MILLIPEDE_BIN) $(STARDUST_BIN) $(FILEDIALOG_ARROW_T_BIN) $(MONITOR_BIN) $(MONITOR_TEST_BIN) $(DESKTOP_APP_BINS) $(XCALC_BIN) $(ANTFARM_BIN) $(XEYES_BIN) $(XNIBBLER_BIN) $(NANO_BIN) $(APPS_T_BIN) $(THRD_T_BIN) $(TLS_T_BIN) $(WK1C_T_BIN) $(CXX_T_BIN) $(CXX_RTTI_T_BIN) $(MMTEST_T_BIN) $(OOMSWAP_BIN) $(IPC_T_BIN) $(ICU_SMOKE_BIN) $(SQLTEST_BIN) $(SIGTEST_BIN) $(SPAWNEXCHILD_BIN) $(TORTURE_T_BIN) $(BIG_BIN) $(SELFHOST_BIN) $(MODE_FILE) $(NES_BIN) $(DOOM_BIN) $(DOOML_BIN) $(SDL_APP_PIE)

ifeq ($(ROOT_FS),fat16)
  STG_ROOT_TARGET = disk.img
  STG_MKDIR = $(MMD) -i disk.img ::$(1)
  STG_PUT   = $(MCOPY) -i disk.img $(1) ::$(2)
  STG_PUT_O = $(MCOPY) -o -i disk.img $(1) ::$(2)
else
  ESP_STAGE  = $(OBJ_DIR)/esp_stage
  ROOT_STAGE = $(OBJ_DIR)/rootfs_stage
  STG_ROOT_TARGET = $(ROOT_STAGE)
  STG_MKDIR = mkdir -p $(ROOT_STAGE)$(1)
  STG_PUT   = cp $(1) $(ROOT_STAGE)$(2)
  STG_PUT_O = cp -f $(1) $(ROOT_STAGE)$(2)
endif

# w2-mtools disk
disk.img: $(TARGET) $(MEM_TEST_BIN) $(FILE_IO_BIN) $(CONSOLE_BIN) $(FORK_TEST_BIN) $(HEAP_TEST_BIN) $(SPAWN_TEST_BIN) $(GRAPHICS_TEST_BIN) $(WSRF_T_BIN) $(SMP_TEST_BIN) $(SCHED_TEST_BIN) $(PIPETEST_BIN) $(NETTEST_BIN) $(TIMEOUT_BIN) $(NFSTEST_BIN) $(DESKTOP_BIN) $(EDITOR_BIN) $(EDITOR_T_BIN) $(DIALOG_TEST_BIN) $(PONG_T_BIN) $(STRESS_TEST_BIN) $(FPU_T_BIN) $(GFXBENCH_BIN) $(MATH_T_BIN) $(ERRNO_TEST_BIN) $(SOCK2TST_BIN) $(POLLTST_BIN) $(POLLTSTBRK_BIN) $(BLKTEST_BIN) $(RANDTST_BIN) $(DNSTST_BIN) $(NETFIX_BIN) $(CXXSMOKE_BIN) $(HELLO_BIN) $(SH_BIN) $(LS_BIN) $(CAT_BIN) $(GREP_BIN) $(LESS_BIN) $(TAIL_BIN) $(HEAD_BIN) $(SHELL_TEST_BIN) $(PS_BIN) $(FREE_BIN) $(UPTIME_BIN) $(KILL_BIN) $(BASENAME_BIN) $(DIRNAME_BIN) $(SEQ_BIN) $(EXPR_BIN) $(TESTGNU_BIN) $(CP_BIN) $(RM_BIN) $(MV_BIN) $(TOUCH_BIN) $(WC_BIN) $(SED_BIN) $(HEDGNU_BIN) $(WCTEST_BIN) $(CUTTEST_BIN) $(TR_BIN) $(TRTEST_BIN) $(PASTE_BIN) $(PASTE_T_BIN) $(FOLD_BIN) $(FOLDTEST_BIN) $(NL_BIN) $(NLTEST_BIN) $(COMM_BIN) $(COMMTEST_BIN) $(TSORT_BIN) $(TSORT_T_BIN) $(EXPAND_BIN) $(EXPAND_T_BIN) $(UNEXPAND_BIN) $(UNEXPAND_T_BIN) $(CKSUM_BIN) $(CKSUM_T_BIN) $(FATBIG_T_BIN) $(STAGE4K_T_BIN) $(LFN_T_BIN) $(EXT2ROOT_BIN) $(MD5SUM_BIN) $(MD5SUM_T_BIN) $(TAC_BIN) $(TACTEST_BIN) $(CMP_BIN) $(CMPTEST_BIN) $(REGTEST_BIN) $(SEDTEST_BIN) $(GREPTEST_BIN) $(SUBPRB_BIN) $(PIPEPROBE_BIN) $(HEDTEST_BIN) $(TAILGN_BIN) $(CUT_BIN) $(TAILTEST_BIN) $(PROCCHLD_BIN) $(PROCTEST_BIN) $(LKSTEST_BIN) $(SORT_BIN) $(UNIQ_BIN) $(PING_BIN) $(NC_BIN) $(IFCONFIG_BIN) $(SHELL_TEST2_BIN) $(MKDIR_BIN) $(SHELL_TEST3_BIN) $(PONG_BIN) $(MILLIPEDE_BIN) $(STARDUST_BIN) $(FILEDIALOG_ARROW_T_BIN) $(MONITOR_BIN) $(MONITOR_TEST_BIN) $(DESKTOP_APP_BINS) $(XCALC_BIN) $(ANTFARM_BIN) $(XEYES_BIN) $(XNIBBLER_BIN) $(NANO_BIN) $(APPS_T_BIN) $(THRD_T_BIN) $(TLS_T_BIN) $(WK1C_T_BIN) $(CXX_T_BIN) $(CXX_RTTI_T_BIN) $(MMTEST_T_BIN) $(OOMSWAP_BIN) $(IPC_T_BIN) $(ICU_SMOKE_BIN) $(SQLTEST_BIN) $(SIGTEST_BIN) $(SPAWNEXCHILD_BIN) $(TORTURE_T_BIN) $(BIG_BIN) $(MCOPY_BIN) $(MDEL_BIN) $(MMD_BIN) $(MODE_FILE) # w2-mtools deps (union: MAKE_BIN + SELFHOST_BIN ride their own lines above)
disk.img: $(TARGET) $(MEM_TEST_BIN) $(FILE_IO_BIN) $(CONSOLE_BIN) $(FORK_TEST_BIN) $(HEAP_TEST_BIN) $(SPAWN_TEST_BIN) $(GRAPHICS_TEST_BIN) $(WSRF_T_BIN) $(SMP_TEST_BIN) $(SCHED_TEST_BIN) $(PIPETEST_BIN) $(NETTEST_BIN) $(TIMEOUT_BIN) $(NFSTEST_BIN) $(DESKTOP_BIN) $(EDITOR_BIN) $(EDITOR_T_BIN) $(DIALOG_TEST_BIN) $(PONG_T_BIN) $(STRESS_TEST_BIN) $(FPU_T_BIN) $(GFXBENCH_BIN) $(MATH_T_BIN) $(ERRNO_TEST_BIN) $(SOCK2TST_BIN) $(POLLTST_BIN) $(POLLTSTBRK_BIN) $(BLKTEST_BIN) $(RANDTST_BIN) $(DNSTST_BIN) $(NETFIX_BIN) $(CXXSMOKE_BIN) $(HELLO_BIN) $(SH_BIN) $(LS_BIN) $(CAT_BIN) $(GREP_BIN) $(LESS_BIN) $(TAIL_BIN) $(HEAD_BIN) $(SHELL_TEST_BIN) $(PS_BIN) $(FREE_BIN) $(UPTIME_BIN) $(KILL_BIN) $(BASENAME_BIN) $(DIRNAME_BIN) $(SEQ_BIN) $(EXPR_BIN) $(TESTGNU_BIN) $(CP_BIN) $(RM_BIN) $(MV_BIN) $(TOUCH_BIN) $(WC_BIN) $(SED_BIN) $(HEDGNU_BIN) $(WCTEST_BIN) $(CUTTEST_BIN) $(TR_BIN) $(TRTEST_BIN) $(PASTE_BIN) $(PASTE_T_BIN) $(FOLD_BIN) $(FOLDTEST_BIN) $(NL_BIN) $(NLTEST_BIN) $(COMM_BIN) $(COMMTEST_BIN) $(TSORT_BIN) $(TSORT_T_BIN) $(EXPAND_BIN) $(EXPAND_T_BIN) $(UNEXPAND_BIN) $(UNEXPAND_T_BIN) $(CKSUM_BIN) $(CKSUM_T_BIN) $(FATBIG_T_BIN) $(STAGE4K_T_BIN) $(LFN_T_BIN) $(EXT2ROOT_BIN) $(MD5SUM_BIN) $(MD5SUM_T_BIN) $(TAC_BIN) $(TACTEST_BIN) $(CMP_BIN) $(CMPTEST_BIN) $(REGTEST_BIN) $(SEDTEST_BIN) $(GREPTEST_BIN) $(SUBPRB_BIN) $(PIPEPROBE_BIN) $(HEDTEST_BIN) $(TAILGN_BIN) $(CUT_BIN) $(TAILTEST_BIN) $(PROCCHLD_BIN) $(PROCTEST_BIN) $(LKSTEST_BIN) $(SORT_BIN) $(UNIQ_BIN) $(PING_BIN) $(NC_BIN) $(IFCONFIG_BIN) $(SHELL_TEST2_BIN) $(MKDIR_BIN) $(SHELL_TEST3_BIN) $(PONG_BIN) $(MILLIPEDE_BIN) $(STARDUST_BIN) $(FILEDIALOG_ARROW_T_BIN) $(MONITOR_BIN) $(MONITOR_TEST_BIN) $(DESKTOP_APP_BINS) $(XCALC_BIN) $(ANTFARM_BIN) $(XEYES_BIN) $(XNIBBLER_BIN) $(NANO_BIN) $(MKFSFAT_BIN) $(APPS_T_BIN) $(THRD_T_BIN) $(TLS_T_BIN) $(WK1C_T_BIN) $(CXX_T_BIN) $(CXX_RTTI_T_BIN) $(MMTEST_T_BIN) $(OOMSWAP_BIN) $(IPC_T_BIN) $(ICU_SMOKE_BIN) $(SQLTEST_BIN) $(SIGTEST_BIN) $(SPAWNEXCHILD_BIN) $(TORTURE_T_BIN) $(BIG_BIN) $(MODE_FILE) # w2-mkfs deps

	# Startup disk: 1 GiB by default (user-requested floor; FAT16 tops out near
	# 2 GiB).  DISK_MB allows a bigger image without editing this recipe -- the
	# RimWorld staging script needs ~1.5 GiB because the game is 806 MB of
	# apparent size.  mkfs.fat auto-picks the cluster size (32 KiB @ 1 GiB);
	# the kernel fat16.c layout math is BPB data-driven
	# (bpb_sectors_per_cluster), so no driver change is needed for a larger
	# disk.  Stay at or below ~1.5 GiB: past that mkfs.fat has to leave 32 KiB
	# clusters to stay inside FAT16's 65524-cluster limit, which the guest's
	# FAT driver does not describe.
ifeq ($(ROOT_FS),fat16)
	dd if=/dev/zero of=disk.img bs=1M count=$(DISK_MB)
	$(MKFS_FAT) -F 16 disk.img
	$(MMD) -i disk.img ::/EFI
	$(MMD) -i disk.img ::/EFI/BOOT
	$(MMD) -i disk.img ::/boot
else
	rm -rf $(ESP_STAGE) $(ROOT_STAGE)
	mkdir -p $(ESP_STAGE)/EFI/BOOT $(ESP_STAGE)/boot $(ROOT_STAGE)/boot $(ROOT_STAGE)/_e2r_tmp
endif
	$(call STG_MKDIR,/home)
	# CA roots for the browser's TLS stack (libcurl/mbedTLS): the driver pins
	# /CERTS/CA.PEM (WebKit/WebProcess/hobbyos/WK5WindowDriver.cpp).  Without
	# this every https:// navigation fails at certificate verification and the
	# user sees the previous page with no explanation.
	$(call STG_MKDIR,/CERTS)
	$(call STG_PUT,certs/cacert.pem,/CERTS/CA.PEM)
	$(call STG_MKDIR,/nfs)
	$(call STG_MKDIR,/mnt)
	$(call STG_MKDIR,/TESTDIR)
	$(call STG_MKDIR,/tmp)
	# GB-059: the S2 launcher scans /GAMES for titles (.BIN native ports and
	# extension-less/.elf compat ELFs) — games_scan.c / desktop.c:915.  The
	# directory must exist on the image or the scan is a documented no-op and
	# no compat title can ever be launched by name.  Stage one of each kind
	# here so "both a native port and a compat title through the one rig" is
	# measurable from a shipped image rather than a hand-staged copy (which
	# `make run` would wipe).
	$(call STG_MKDIR,/GAMES)
	$(call STG_PUT,$(XNIBBLER_BIN),/GAMES/XNIBBLER.BIN)
	$(call STG_PUT,$(SDL_APP_PIE),/GAMES/SDLTEST.ELF)
	# Selfhost W2 (mtools port): the in-OS acceptance invokes the ported
	# build-tools at their frozen /TOOLS/ paths (Makefile.hobbyos sketch).
	$(call STG_MKDIR,/TOOLS)
	# L3 (selfhost W-A): VFAT long-name build-payload fixture dirs (mtools-written).
	$(call STG_MKDIR,/src)
	$(call STG_MKDIR,/src/kernel)
	$(call STG_MKDIR,/src/user_include)
	$(call STG_MKDIR,/src/user_include/graphics)
	$(call STG_MKDIR,/third_party)
	$(call STG_MKDIR,/third_party/libcxx-21.1.8)
	$(call STG_MKDIR,/third_party/libcxx-21.1.8/src)
	$(call STG_MKDIR,/third_party/libcxx-21.1.8/src/llvm-project-21.1.8.src)
	$(call STG_MKDIR,/third_party/libcxx-21.1.8/src/llvm-project-21.1.8.src/libcxx)
	$(call STG_MKDIR,/third_party/libcxx-21.1.8/src/llvm-project-21.1.8.src/libcxx/include)
	$(call STG_PUT,tests/fixtures/E2E.TXT,/E2E.TXT)
	$(call STG_PUT,tests/fixtures/DRAGME.TXT,/DRAGME.TXT)
ifeq ($(ROOT_FS),fat16)
	$(MCOPY) -i disk.img bootloader/BOOTX64.EFI ::/EFI/BOOT/BOOTX64.EFI
	$(MCOPY) -i disk.img bootloader/BOOTAA64.EFI ::/EFI/BOOT/BOOTAA64.EFI
ifeq ($(ARCH),arm)
	# [inos-build-kernel] canonical ARM boot config from the repo file
	# (single source of truth; also what --src staging copies to
	# /SRC/limine.conf and what SRC.TAR carries).  Two entries: the boot
	# kernel + the previous one, which /BUILD_KERNEL.SH's install step
	# keeps at /boot/hobbyos.old.
	$(MCOPY) -i disk.img bootloader/limine-arm.conf ::/boot/limine.conf
	$(OBJCOPY) -O binary $(TARGET) hobbyos.bin
	cp -f hobbyos.bin $(OBJ_DIR)/hobbyos.bin
	$(MCOPY) -i disk.img hobbyos.bin ::/boot/hobbyos.bin
else
	@echo "timeout: 0" > obj/$(ARCH)/limine.conf
	@echo "default_entry: 1" >> obj/$(ARCH)/limine.conf
	@echo "" >> obj/$(ARCH)/limine.conf
	@echo "/HobbyOS (Intel x86_64)" >> obj/$(ARCH)/limine.conf
	@echo "protocol: multiboot1" >> obj/$(ARCH)/limine.conf
	@echo "path: boot():/boot/hobbyos.elf" >> obj/$(ARCH)/limine.conf
	$(MCOPY) -i disk.img obj/$(ARCH)/limine.conf ::/boot/limine.conf
	# Limine's multiboot1 loader also allocates room for the ELF's section
	# contents and panics ("multiboot1: Cannot allocate elf sections") once the
	# DWARF grows past what it can place -- reached by the icewm.md §9 kernel
	# code.  Boot a debug-stripped copy; $(TARGET) keeps the symbols for
	# objdump/addr2line (same loadable segments, byte for byte).
	$(OBJCOPY) --strip-debug $(TARGET) obj/$(ARCH)/hobbyos.boot.elf
	$(MCOPY) -i disk.img obj/$(ARCH)/hobbyos.boot.elf ::/boot/hobbyos.elf
endif
else
	cp bootloader/BOOTX64.EFI $(ESP_STAGE)/EFI/BOOT/BOOTX64.EFI
	cp bootloader/BOOTAA64.EFI $(ESP_STAGE)/EFI/BOOT/BOOTAA64.EFI
ifeq ($(ARCH),arm)
	# [inos-build-kernel] canonical ARM boot config from the repo file
	# (single source of truth; also what --src staging copies to
	# /SRC/limine.conf and what SRC.TAR carries).  Two entries: the boot
	# kernel + the previous one, which /BUILD_KERNEL.SH's install step
	# keeps at /boot/hobbyos.old.
	cp bootloader/limine-arm.conf $(ESP_STAGE)/boot/limine.conf
	$(OBJCOPY) -O binary $(TARGET) hobbyos.bin
	cp -f hobbyos.bin $(OBJ_DIR)/hobbyos.bin
	cp hobbyos.bin $(ESP_STAGE)/boot/hobbyos.bin
else
	@echo "timeout: 0" > obj/$(ARCH)/limine.conf
	@echo "default_entry: 1" >> obj/$(ARCH)/limine.conf
	@echo "" >> obj/$(ARCH)/limine.conf
	@echo "/HobbyOS (Intel x86_64)" >> obj/$(ARCH)/limine.conf
	@echo "protocol: multiboot1" >> obj/$(ARCH)/limine.conf
	@echo "path: boot():/boot/hobbyos.elf" >> obj/$(ARCH)/limine.conf
	cp obj/$(ARCH)/limine.conf $(ESP_STAGE)/boot/limine.conf
	# Limine's multiboot1 loader also allocates room for the ELF's section
	# contents and panics ("multiboot1: Cannot allocate elf sections") once the
	# DWARF grows past what it can place -- reached by the icewm.md §9 kernel
	# code.  Boot a debug-stripped copy; $(TARGET) keeps the symbols for
	# objdump/addr2line (same loadable segments, byte for byte).
	$(OBJCOPY) --strip-debug $(TARGET) obj/$(ARCH)/hobbyos.boot.elf
	cp obj/$(ARCH)/hobbyos.boot.elf $(ESP_STAGE)/boot/hobbyos.elf
endif
endif
	$(call STG_PUT,$(MEM_TEST_BIN),/MEMTEST.BIN)
	$(call STG_PUT,$(FILE_IO_BIN),/FILEIO.BIN)
	$(call STG_PUT,$(CONSOLE_BIN),/CONSOLE.BIN)
	$(call STG_PUT,$(FORK_TEST_BIN),/FORKTEST.BIN)
	$(call STG_PUT,$(HEAP_TEST_BIN),/HEAPTEST.BIN)
	$(call STG_PUT,$(SPAWN_TEST_BIN),/SPAWN.BIN)
	$(call STG_PUT,$(GRAPHICS_TEST_BIN),/GRAPHICS.BIN)
	$(call STG_PUT,$(WSRF_T_BIN),/WSRF_T.BIN)
	$(call STG_PUT,$(SMP_TEST_BIN),/SMPTEST.BIN)
	$(call STG_PUT,$(PIPETEST_BIN),/PIPETEST.BIN)
	$(call STG_PUT,$(NETTEST_BIN),/NETTEST.BIN)
	$(call STG_PUT,$(TIMEOUT_BIN),/TIMEOUT.BIN)
	$(call STG_PUT,$(NFSTEST_BIN),/NFSTEST.BIN)
	$(call STG_PUT,$(DESKTOP_BIN),/DESKTOP.BIN)
	@if [ -f obj/$(ARCH)/browser.bin ]; then \
	  echo "browser: obj/$(ARCH)/browser.bin (resolved by the browser-staged completeness rule; installed as ::/BROWSER.BIN)"; \
	  $(call STG_PUT,obj/$(ARCH)/browser.bin,/BROWSER.BIN); \
	  $(call STG_PUT,tests/fixtures/browser/HOME.HTM,/HOME.HTM); \
	  $(call STG_PUT,tests/fixtures/browser/TALL.HTM,/TALL.HTM); \
	  [ -f "$(BROWSER_FONT)" ] || $(MAKE) --no-print-directory $(BROWSER_FONT); \
	  $(call STG_PUT,$(BROWSER_FONT),/DEJAVU.TTF); \
	else \
	  echo "browser: no browser.bin resolved (BROWSER_SKIP) - Apps menu ships without browser"; \
	fi
	$(call STG_PUT,$(EDITOR_BIN),/EDITOR.BIN)
	$(call STG_PUT,$(EDITOR_T_BIN),/EDITOR_T.BIN)
	$(call STG_PUT,$(APPS_T_BIN),/APPS_T.BIN)
	$(call STG_PUT,$(FILEDIALOG_ARROW_T_BIN),/FILEDIAL.BIN)
	$(call STG_PUT,$(DIALOG_TEST_BIN),/DIALOG_T.BIN)
	$(call STG_PUT,$(PONG_T_BIN),/PONG_T.BIN)
	$(call STG_PUT,$(STRESS_TEST_BIN),/STRESS.BIN)
	$(call STG_PUT,$(FPU_T_BIN),/FPU_T.BIN)
	$(call STG_PUT,$(GFXBENCH_BIN),/GFXBENCH.BIN)
	$(call STG_PUT,$(MATH_T_BIN),/MATH_T.BIN)
	$(call STG_PUT,$(ERRNO_TEST_BIN),/ERRTEST.BIN)
	$(call STG_PUT,$(SOCK2TST_BIN),/SOCK2TST.BIN)
	$(call STG_PUT,$(POLLTST_BIN),/POLLTST.BIN)
	$(call STG_PUT,$(POLLTSTBRK_BIN),/POLLBRK.BIN)
	$(call STG_PUT,$(BLKTEST_BIN),/BLKTEST.BIN)
	$(call STG_PUT,$(RANDTST_BIN),/RANDTST.BIN)
	$(call STG_PUT,$(DNSTST_BIN),/DNSTST.BIN)
	$(call STG_PUT,$(NETFIX_BIN),/NETFIX.BIN)
	$(call STG_PUT,$(CXXSMOKE_BIN),/CXXSMOKE.BIN)
	$(call STG_PUT,$(THRD_T_BIN),/THRD_T.BIN)
	$(call STG_PUT,$(TLS_T_BIN),/TLS_T.BIN)
	$(call STG_PUT,$(SYSSTAT_T_BIN),/SYSTAT_T.BIN)
	$(call STG_PUT,$(WK1C_T_BIN),/WK1C_T.BIN)
	$(call STG_PUT,$(CXX_T_BIN),/CXX_T.BIN)
	$(call STG_PUT,$(CXX_RTTI_T_BIN),/RTTI_T.BIN)
	$(call STG_PUT,$(IPC_T_BIN),/IPC_T.BIN)
	$(call STG_PUT,$(MMTEST_T_BIN),/MMTEST.BIN)
	$(call STG_PUT,$(OOMSWAP_BIN),/OOMSWAP.BIN)
	$(call STG_PUT,$(SQLTEST_BIN),/SQLTEST.BIN)
	$(call STG_PUT,$(TORTURE_T_BIN),/TORTURE.BIN)
	$(call STG_PUT,$(BIG_BIN),/BIG.BIN)
	$(call STG_PUT,$(HELLO_BIN),/HELLO.BIN)
	$(call STG_PUT,$(SELFHOST_BIN),/SELFHOST.BIN)
	$(call STG_PUT,$(SH_BIN),/SH.BIN)
	$(call STG_PUT,$(LS_BIN),/LS.BIN)
	$(call STG_PUT,$(CAT_BIN),/CAT.BIN)
	$(call STG_PUT,$(SCHED_TEST_BIN),/SCHEDTST.BIN)
	$(call STG_PUT,$(GREP_BIN),/GREP.BIN)
	$(call STG_PUT,$(LESS_BIN),/LESS.BIN)
	$(call STG_PUT,$(TAIL_BIN),/TAIL.BIN)
	$(call STG_PUT,$(HEAD_BIN),/HEAD.BIN)
	$(call STG_PUT,$(SHELL_TEST_BIN),/SHTEST.BIN)
	$(call STG_PUT,$(PS_BIN),/PS.BIN)
	$(call STG_PUT,$(FREE_BIN),/FREE.BIN)
ifeq ($(MODE),lo_test)
	$(call STG_PUT,$(LO_TEST_BIN),/LO_TEST.BIN)
endif
ifneq ($(LO_ON_DISK),)
	$(call STG_PUT,$(SOFFICE_BIN),/SOFFICE.BIN)
	$(call STG_PUT,$(SWRITER_BIN),/SWRITER.BIN)
	$(call STG_PUT,$(SCALC_BIN),/SCALC.BIN)
	$(call STG_PUT,$(SIMPRESS_BIN),/SIMPRESS.BIN)
	$(call STG_PUT,$(SDRAW_BIN),/SDRAW.BIN)
	$(call STG_PUT,$(SMATH_BIN),/SMATH.BIN)
	$(call STG_PUT,$(SBASE_BIN),/SBASE.BIN)
endif
	$(call STG_PUT,$(UPTIME_BIN),/UPTIME.BIN)
	$(call STG_PUT,$(KILL_BIN),/KILL.BIN)
	$(call STG_PUT,$(BASENAME_BIN),/BASENAME.BIN)
	$(call STG_PUT,$(DIRNAME_BIN),/DIRNAME.BIN)
	$(call STG_PUT,$(SEQ_BIN),/SEQ.BIN)
	$(call STG_PUT,$(EXPR_BIN),/EXPR.BIN)
	$(call STG_PUT,$(TESTGNU_BIN),/TEST.BIN)
	$(call STG_PUT,$(CP_BIN),/CP.BIN)
	$(call STG_PUT,$(RM_BIN),/RM.BIN)
	$(call STG_PUT,$(MV_BIN),/MV.BIN)
	$(call STG_PUT,$(TOUCH_BIN),/TOUCH.BIN)
	$(call STG_PUT,$(WC_BIN),/WC.BIN)
	$(call STG_PUT,$(SED_BIN),/SED.BIN)
	$(call STG_PUT,$(MAKE_BIN),/MAKE.BIN)
	$(call STG_PUT,$(HEDGNU_BIN),/HEDGNU.BIN)
	$(call STG_PUT,$(TAILGN_BIN),/TAILGN.BIN)
	$(call STG_PUT,$(CUT_BIN),/CUT.BIN)
	$(call STG_PUT,$(TR_BIN),/TR.BIN)
	$(call STG_PUT,$(PASTE_BIN),/PASTE.BIN)
	$(call STG_PUT,$(FOLD_BIN),/FOLD.BIN)
	$(call STG_PUT,$(NL_BIN),/NL.BIN)
	$(call STG_PUT,$(COMM_BIN),/COMM.BIN)
	$(call STG_PUT,$(TSORT_BIN),/TSORT.BIN)
	$(call STG_PUT,$(EXPAND_BIN),/EXPAND.BIN)
	$(call STG_PUT,$(UNEXPAND_BIN),/UNEXPAND.BIN)
	$(call STG_PUT,$(CKSUM_BIN),/CKSUM.BIN)
	$(call STG_PUT,$(MD5SUM_BIN),/MD5SUM.BIN)
	$(call STG_PUT,$(PROCCHLD_BIN),/PROCCHLD.BIN)
	$(call STG_PUT,$(SPAWNEXCHILD_BIN),/SPAWNEX.BIN)
	$(call STG_PUT,$(SIGTEST_BIN),/SIG_T.BIN)
	$(call STG_PUT,$(HEDTEST_BIN),/HEDTEST.BIN)
	$(call STG_PUT,$(TAILTEST_BIN),/TAILTEST.BIN)
	$(call STG_PUT,$(PROCTEST_BIN),/PROCTEST.BIN)
	$(call STG_PUT,$(WCTEST_BIN),/WCTEST.BIN)
	$(call STG_PUT,$(CUTTEST_BIN),/CUTTEST.BIN)
	$(call STG_PUT,$(TRTEST_BIN),/TRTEST.BIN)
	$(call STG_PUT,$(PASTE_T_BIN),/PASTE_T.BIN)
	$(call STG_PUT,$(FOLDTEST_BIN),/FOLDTEST.BIN)
	$(call STG_PUT,$(NLTEST_BIN),/NLTEST.BIN)
	$(call STG_PUT,$(COMMTEST_BIN),/COMMTEST.BIN)
	$(call STG_PUT,$(TSORT_T_BIN),/TSORT_T.BIN)
	$(call STG_PUT,$(EXPAND_T_BIN),/EXPAND_T.BIN)
	$(call STG_PUT,$(UNEXPAND_T_BIN),/UNEXPAND_T.BIN)
	$(call STG_PUT,$(FATBIG_T_BIN),/FATBIG_T.BIN)
	$(call STG_PUT,$(STAGE4K_T_BIN),/STAGE4K_T.BIN)
	# L3 (selfhost W-A): VFAT long-name build-payload fixtures.  Content
	# markers must stay in sync with src/user/lfn_test.c.
	$(call STG_PUT,tests/fixtures/lfn/program_loader.c,/src/kernel/program_loader.c)
	$(call STG_PUT,tests/fixtures/lfn/window.h,/src/user_include/graphics/window.h)
	$(call STG_PUT,tests/fixtures/lfn/llvm-project-21.1.8.src-EXAMPLE.c,/src/llvm-project-21.1.8.src-EXAMPLE.c)
	$(call STG_PUT,tests/fixtures/lfn/upper_bound.h,/third_party/libcxx-21.1.8/src/llvm-project-21.1.8.src/libcxx/include/upper_bound.h)
	$(call STG_PUT,tests/fixtures/lfn/longfilename.txt,/longfilename.txt)
	$(call STG_PUT,tests/fixtures/lfn/longfilename2.txt,/longfilename2.txt)
	$(call STG_PUT,tests/fixtures/lfn/longfil~1.txt,/longfil~1.txt)
	$(call STG_PUT,$(LFN_T_BIN),/LFN_T.BIN)
	$(call STG_PUT,$(EXT2ROOT_BIN),/EXT2ROOT.BIN)
	$(call STG_PUT,$(FSCKEXT4_BIN),/FSCKEXT4.BIN)
	$(call STG_MKDIR,/sbin)
	$(call STG_PUT,$(FSCKEXT4_BIN),/sbin/fsck.ext4)
	$(call STG_MKDIR,/bin)
	$(call STG_PUT,$(FSCKEXT4_BIN),/bin/fsck.ext4)
	$(call STG_PUT,$(INSTALL_BIN),/INSTALL.BIN)
	$(call STG_PUT,$(INSTALL_BIN),/sbin/hobbyos-install)
	$(call STG_PUT,$(FBCON_BIN),/FBCON.BIN)
ifneq ($(DESKTOP),icewm)
	@if [ -f "$(X11_BUILD_DIR)/disk/TERMINFO/h/hbterm" ]; then \
	  $(call STG_MKDIR,/TERMINFO); \
	  $(call STG_MKDIR,/TERMINFO/h); \
	  $(call STG_PUT,$(X11_BUILD_DIR)/disk/TERMINFO/h/hbterm,/TERMINFO/h/hbterm); \
	fi
endif
	$(call STG_PUT,$(CKSUM_T_BIN),/CKSUM_T.BIN)
	$(call STG_PUT,$(MD5SUM_T_BIN),/MD5SUM_T.BIN)
	$(call STG_PUT,$(TAC_BIN),/TAC.BIN)
	$(call STG_PUT,$(TACTEST_BIN),/TACTEST.BIN)
	$(call STG_PUT,$(CMP_BIN),/CMP.BIN)
	$(call STG_PUT,$(CMPTEST_BIN),/CMPTEST.BIN)
	$(call STG_PUT,$(REGTEST_BIN),/REGTEST.BIN)
	$(call STG_PUT,$(SEDTEST_BIN),/SEDTEST.BIN)
	$(call STG_PUT,$(GREPTEST_BIN),/GREPTEST.BIN)
	$(call STG_PUT,$(SUBPRB_BIN),/SUBPRB.BIN)
	$(call STG_PUT,$(PIPEPROBE_BIN),/PIPEPRB.BIN)
	$(call STG_PUT,$(LKSTEST_BIN),/LKSTEST.BIN)
	$(call STG_PUT,$(SORT_BIN),/SORT.BIN)
	$(call STG_PUT,$(UNIQ_BIN),/UNIQ.BIN)
	$(call STG_PUT,$(PING_BIN),/PING.BIN)
	$(call STG_PUT,$(NC_BIN),/NC.BIN)
	$(call STG_PUT,$(IFCONFIG_BIN),/IFCONFIG.BIN)
	$(call STG_PUT,$(SHELL_TEST2_BIN),/SHTEST2.BIN)
	$(call STG_PUT,$(MKDIR_BIN),/MKDIR.BIN)
	$(call STG_PUT,$(SHELL_TEST3_BIN),/SHTEST3.BIN)
	$(call STG_PUT,$(PONG_BIN),/PONG.BIN)
	$(call STG_PUT,$(MILLIPEDE_BIN),/MILLIPED.BIN)
	$(call STG_PUT,$(DOOM_BIN),/DOOM.BIN)
	$(call STG_PUT,$(DOOML_BIN),/DOOML.BIN)
	@if [ -n "$(DOOM_ELF_SRC)" ]; then \
	  $(call STG_PUT_O,$(DOOM_ELF_SRC),/DOOM.ELF) && \
	  echo "[disk] Linux-ELF Doom $(DOOM_ELF_SRC) -> ::/DOOM.ELF"; \
	else echo "[disk] note: no Linux-ELF Doom (make doom_elf_build) — the Doom menu entry falls back to DOOM.BIN"; fi
	@if [ -n "$(DOOM_IWAD_SRC)" ]; then \
	  $(call STG_PUT_O,$(DOOM_IWAD_SRC),/DOOM1.WAD) && \
	  echo "[disk] IWAD $(DOOM_IWAD_SRC) -> ::/DOOM1.WAD"; \
	else echo "[disk] note: no IWAD (run tools/fetch_doom_wad.sh) — DOOM will lack one"; fi
	$(call STG_PUT,$(STARDUST_BIN),/STARDUST.BIN)
	$(call STG_PUT,$(FILES_BIN),/FILES.BIN)
	$(call STG_PUT,$(CALC_BIN),/CALC.BIN)
	$(call STG_PUT,$(XCALC_BIN),/XCALC.BIN)
	$(call STG_PUT,$(ANTFARM_BIN),/ANTFARM.BIN)
	$(call STG_PUT,$(XEYES_BIN),/XEYES.BIN)
	$(call STG_PUT,$(XNIBBLER_BIN),/XNIBBLER.BIN)
	$(call STG_PUT,$(CLOCK_BIN),/CLOCK.BIN)
	$(call STG_PUT,$(SYSMON_BIN),/SYSMON.BIN)
	$(call STG_PUT,$(HEX_BIN),/HEX.BIN)
	$(call STG_PUT,$(TASKS_BIN),/TASKS.BIN)
	$(call STG_PUT,$(FIND_BIN),/FIND.BIN)
	$(call STG_PUT,$(DIFF_BIN),/DIFF.BIN)
	$(call STG_PUT,$(NOTES_BIN),/NOTES.BIN)
	$(call STG_PUT,$(UNIT_BIN),/UNIT.BIN)
	$(call STG_PUT,$(NANO_BIN),/NANO.BIN)
ifeq ($(DESKTOP),icewm)
	$(call STG_PUT,$(CURSES_BIN),/CURSES.BIN)
ifneq ($(MEDIA_SKIP),1)
	$(call STG_PUT,$(GTK_BIN),/GTK.BIN)
	$(call STG_PUT,$(PAROLE_BIN),/PAROLE.BIN)
endif
endif
	$(call STG_PUT,$(NES_BIN),/NES.BIN)
	# Selfhost W2 (mtools port): in-OS /TOOLS copies of the ported
	# build-tools (8.3 names, the frozen F1 layout).
	$(call STG_PUT,$(MCOPY_BIN),/TOOLS/MCOPY.BIN)
	$(call STG_PUT,$(MDEL_BIN),/TOOLS/MDEL.BIN)
	$(call STG_PUT,$(MMD_BIN),/TOOLS/MMD.BIN)

	# Selfhost W2 (mkfs port): in-OS MKFSFAT (F1 layout).
	$(call STG_PUT,$(MKFSFAT_BIN),/MKFSFAT.BIN)
	# Selfhost W3 (tools): the in-OS toolchain on the startup image (frozen
	# F1 layout, selfhost.md §7.3).  tools/selfhost-stage.sh --tools stages
	# CLANG.BIN/LLD.BIN/LLVMAR.BIN/OBJCOPY.BIN from the wave-2 LLVM
	# distribution staging (obj/selfhost/dist-staging, or the persistent
	# third_party/llvm-21.1.8/dist-staging copy that survives `make clean`),
	# the ported build tools (MAKE/MCOPY/MDEL/MMD/MKFSFAT), and the RESDIR
	# header tree under /TOOLS — staged FAITHFULLY with long names (F8
	# decision, see docs/selfhost/llvm-bootstrap.md §6.2).  Soft dependency:
	# an absent dist-staging warns + skips, so trees without the LLVM
	# install still build a bootable image (build_kernel.sh then refuses
	# with instructions).  Override with STAGE_TOOLS=0 to skip.
ifneq ($(STAGE_TOOLS),0)
	tools/selfhost-stage.sh --tools $(STG_ROOT_TARGET)
	# Selfhost W4 (src): the in-OS build-required source subset on the
	# startup image (frozen F2 /SRC flavor): kernel+user sources, headers,
	# Makefile.hobbyos, limine/EFI assets, the carried build products, and
	# the SELFHOST.RUN/SELFHOST.SH stage scripts.  tools/selfhost-stage.sh
	# --src; disable together with the tools step via STAGE_TOOLS=0.
	tools/selfhost-stage.sh --src $(STG_ROOT_TARGET)
	# [inos-build-kernel] the source tarball + the in-OS build script:
	# SRC.TAR (ustar, assembled by tools/selfhost-src-tar.sh from the real
	# tree) lands at ::/SRC.TAR; build_kernel.sh at ::/BUILD_KERNEL.SH.
	# In-OS: `SH.BIN /BUILD_KERNEL.SH` extracts the tar and builds the
	# kernel from it (Makefile.hobbyos `all`) + assembles OUT.IMG.
	tools/selfhost-src-tar.sh obj/selfhost/SRC.TAR
	$(call STG_PUT,obj/selfhost/SRC.TAR,/SRC.TAR)
	$(call STG_PUT,src/user/selfhost/build_kernel.sh,/BUILD_KERNEL.SH)
endif
	$(call STG_PUT,$(MONITOR_BIN),/MONITOR.BIN)
	$(call STG_PUT,$(MONITOR_TEST_BIN),/MONITORT.BIN)
	$(call STG_PUT,$(ICU_SMOKE_BIN),/ICUSMK.BIN)
	echo "HobbyOS Terminal Test File" > SHTEST.TXT
	echo "This is line number two." >> SHTEST.TXT
	echo "Line three is right here." >> SHTEST.TXT
	echo "Fourth line has some interesting keywords like hello world." >> SHTEST.TXT
	echo "Line five is the last line of this small test document." >> SHTEST.TXT
	touch TEST.TXT TEST1.TXT TEST2.TXT TEST3.TXT TEST4.TXT
	echo "orange" > SORT.TXT
	echo "apple" >> SORT.TXT
	echo "orange" >> SORT.TXT
	$(call STG_PUT,SHTEST.TXT,/SHTEST.TXT)
	$(call STG_PUT,SHTEST.TXT,/home/SHTEST.TXT)
	$(call STG_PUT,TEST.TXT,/TEST.TXT)
	$(call STG_PUT,TEST1.TXT,/TEST1.TXT)
	$(call STG_PUT,TEST2.TXT,/TEST2.TXT)
	$(call STG_PUT,TEST3.TXT,/TEST3.TXT)
	$(call STG_PUT,TEST4.TXT,/TEST4.TXT)
	$(call STG_PUT,SORT.TXT,/SORT.TXT)
	# GB-067 fixture: 4096 bytes, byte[i] = i % 251 (the pattern STAGE4K_T.BIN
	# byte-compares).  Staged HERE, by the host, because the DoD under test is
	# "a host-staged 4 KiB file reads back byte-exact in the guest" -- if the
	# guest wrote it, the test would be exercising the writer.  Until this
	# landed the fixture came from a hand-run `T3_STAGE` probe, so every CI
	# wave failed `[STAGE4K] FAIL open /STAGE4K.BIN` while passing locally
	# for whoever remembered to stage it.
	perl -e 'print chr($$_ % 251) for (0..4095)' > STAGE4K.BIN
	$(call STG_PUT,STAGE4K.BIN,/STAGE4K.BIN)
	# Dynamic linking (docs/shared-libs.md §5): the interpreter, the shared
	# libc, and the pilot program.  All three are 8.3 names on the FAT root.
	$(call STG_PUT,$(OBJ_DIR)/LDHOBBY.SO,/LDHOBBY.SO)
	$(call STG_PUT,$(OBJ_DIR)/libc.so,/LIBC.SO)
	$(call STG_PUT,$(HDYN_BIN),/HDYN.BIN)
	$(call STG_PUT,$(OBJ_DIR)/LSDYN.BIN,/LSDYN.BIN)
	$(call STG_PUT,$(OBJ_DIR)/CATDYN.BIN,/CATDYN.BIN)
	# Dynamic conversion (docs/shared-libs.md §10): each converted program
	# replaces its static build under the same 8.3 name, so every existing
	# launcher (shell, desktop, wave) exercises the DSO version.
	@for f in $(OBJ_DIR)/DYN/*.BIN; do \
	  [ -f "$$f" ] || continue; \
	  b=$$(basename "$$f" | tr 'a-z' 'A-Z'); \
	  $(call STG_PUT_O,"$$f",/$$b); \
	done
ifeq ($(DESKTOP),icewm)
	# icewm.md §4.3/§4.4: X binaries + data tree + XSESSION.BIN (DESKTOP=icewm only).
	sh src/user/x11sess/stage-disk.sh $(STG_ROOT_TARGET) "$(X11_BUILD_DIR)" $(XSESSION_BIN) "$(MCOPY)" "$(MMD)"
endif
ifeq ($(MODE),lo_test)
	# Stage full X11 assets (/X11/US.XKM, fonts, XHOBBY.BIN) for in-guest GUI tests
	sh src/user/x11sess/stage-disk.sh $(STG_ROOT_TARGET) "$(X11_BUILD_DIR)" $(XSESSION_BIN) "$(MCOPY)" "$(MMD)"
endif
	rm -f SHTEST.TXT TEST.TXT TEST1.TXT TEST2.TXT TEST3.TXT TEST4.TXT SORT.TXT STAGE4K.BIN
ifneq ($(ROOT_FS),fat16)
	# --- apt/dpkg package-management layer + seeded package database ---
	@if [ "$(APT_STACK)" = "1" ]; then \
	  python3 tools/pkg/stage_apt_stack.py --root $(ROOT_STAGE) --arch $(ARCH) --repo-url "$(APT_REPO_URL)" || exit 1; \
	elif [ "$(APT_STACK)" = "auto" ]; then \
	  python3 tools/pkg/stage_apt_stack.py --root $(ROOT_STAGE) --arch $(ARCH) --repo-url "$(APT_REPO_URL)" --if-available; \
	fi
	@mkdir -p $(OBJ_DIR)/pkg-debs
	@set -e; pkgs=""; for p in $(PKG_INSTALLED); do pkgs="$$pkgs --pkg $$p"; done; \
	  python3 tools/pkg/build.py --arch $(PKG_DEB_ARCH) --build-dir $(OBJ_DIR) --out-dir $(OBJ_DIR)/pkg-debs $$pkgs --allow-missing > $(OBJ_DIR)/pkg-debs/build.log 2>&1 || echo "[pkg] WARN: core package build failed (see $(OBJ_DIR)/pkg-debs/build.log)"
	@if ls $(OBJ_DIR)/pkg-debs/hobbyos-core_*.deb >/dev/null 2>&1; then \
	  python3 tools/pkg/seed_rootfs_dpkg.py --root $(ROOT_STAGE) --deb-dir $(OBJ_DIR)/pkg-debs --arch $(PKG_DEB_ARCH) --packages $(PKG_INSTALLED) || echo "[pkg] WARN: dpkg DB seeding failed"; \
	else echo "[pkg] WARN: hobbyos-core .deb not built; dpkg DB not seeded"; fi
	python3 tools/mkdisk_ext2.py --fs $(ROOT_FS) --out disk.img --esp-dir $(ESP_STAGE) --root-dir $(ROOT_STAGE) --disk-mb $(DISK_MB) --swapfile-mb $(SWAPFILE_MB)
endif

# ---------------------------------------------------------------------------
# Shared libraries (docs/shared-libs.md).  LIBC.SO + the interpreter
# LDHOBBY.SO come from tools/build_libs.sh (the PIC object set lives in
# obj/<arch>/pic/ and never collides with the static libc.a flavour); HDYN.BIN
# is the pilot program, the first native executable built ET_DYN + PT_INTERP.
# ---------------------------------------------------------------------------
LIBS_SH = tools/build_libs.sh
HDYN_BIN = $(OBJ_DIR)/HDYN.BIN

$(OBJ_DIR)/libc.so: $(OBJ_DIR)/libc.a src/libc/libc.map src/libc/linker_so.ld $(LIBS_SH)
	@CC="$(CC)" LD="$(LD)" NM="$(LLVM_NM)" READELF="$(LLVM_READELF)" $(LIBS_SH) $(ARCH)

$(OBJ_DIR)/LDHOBBY.SO: src/user/ld/ldso.c src/user/ld/elf_dyn.c src/user/ld/mmap_io.c \
                       src/user/ld/strtab.c src/include/ldso.h $(OBJ_DIR)/libc.a $(LIBS_SH)
	@CC="$(CC)" LD="$(LD)" NM="$(LLVM_NM)" READELF="$(LLVM_READELF)" $(LIBS_SH) build_interp $(ARCH)

# A dynamically linked program is position independent by construction (it is
# placed at a base the interpreter picks), so its TUs take -fPIC.
$(OBJ_DIR)/crt0_dyn.o: src/libc/crt0_dyn.c src/user_include/libc.h
	$(CC) $(USER_CFLAGS) -fPIC -c $< -o $@

$(OBJ_DIR)/hello_dyn.o: src/user/hello_dyn.c src/user_include/libc.h
	$(CC) $(USER_CFLAGS) -fPIC -c $< -o $@

$(HDYN_BIN): $(OBJ_DIR)/crt0_dyn.o $(OBJ_DIR)/hello_dyn.o $(OBJ_DIR)/libc.so
	$(LD) -pie --dynamic-linker /LDHOBBY.SO -e _start -z noexecstack -z now \
	  -o $@ $(OBJ_DIR)/crt0_dyn.o $(OBJ_DIR)/hello_dyn.o $(OBJ_DIR)/libc.so

# The first REAL program converted to dynamic linking (docs/shared-libs.md §8):
# same source, PIC object, ET_DYN against LIBC.SO.  7 KB instead of 46 KB.
$(OBJ_DIR)/dyn/ls.o: src/user/ls.c src/user_include/libc.h
	@mkdir -p $(OBJ_DIR)/dyn
	$(CC) $(USER_CFLAGS) -fPIC -c $< -o $@

$(OBJ_DIR)/LSDYN.BIN: $(OBJ_DIR)/dyn/ls.o $(OBJ_DIR)/libc.so
	$(LD) -pie --dynamic-linker /LDHOBBY.SO -e _start -z noexecstack -z now \
	  -o $@ $(OBJ_DIR)/dyn/ls.o $(OBJ_DIR)/libc.so

# cat proves the open/read/write surface across the DSO boundary (4.4 KB vs
# 56.7 KB static) and gives the 3-process sharing evidence in §9.
$(OBJ_DIR)/dyn/cat.o: src/user/cat.c src/user_include/libc.h
	@mkdir -p $(OBJ_DIR)/dyn
	$(CC) $(USER_CFLAGS) -fPIC -c $< -o $@

$(OBJ_DIR)/CATDYN.BIN: $(OBJ_DIR)/dyn/cat.o $(OBJ_DIR)/libc.so
	$(LD) -pie --dynamic-linker /LDHOBBY.SO -e _start -z noexecstack -z now \
	  -o $@ $(OBJ_DIR)/dyn/cat.o $(OBJ_DIR)/libc.so

disk.img: $(HDYN_BIN) $(OBJ_DIR)/libc.so $(OBJ_DIR)/LDHOBBY.SO $(OBJ_DIR)/LSDYN.BIN \
          $(OBJ_DIR)/CATDYN.BIN

$(OBJ_DIR)/dyn_list.h:
	@mkdir -p $(OBJ_DIR)
	@printf '/* no converted programs yet: run tools/dyn-migrate.sh */\nstatic const char dyn_smoke_names[][16] = { "" };\n' > $@

$(OBJ_DIR)/main.o: $(OBJ_DIR)/dyn_list.h

# Target to run the OS inside QEMU
# RUN_STAGE: optional staging hook, run AFTER disk.img is (re)built and BEFORE
# QEMU starts -- the exact contract of t3_tier.sh's T3_STAGE (GB-118).  A fixture
# (or wave manifest) the guest must see is placed on the image here, after the
# build that would have wiped it.  The recipe sets ROOT and hands the command to
# the shell via $$RUN_STAGE (GNU make would otherwise eat `$ROOT` -> `$R`+`OOT`
# in the value -- GB-118-V RED, 2026-10-28), the same `ROOT="$ROOT" sh -c "$T3_STAGE"`
# shape t3_tier.sh uses.  A failing stage is fatal rather than booting an image
# without the fixture:
#   RUN_STAGE='mcopy -o -i "$ROOT/disk.img" /tmp/pie_hello ::HELLO.BIN' make run
# Off by default -- an unset/empty RUN_STAGE changes nothing.
# The evidence rig shares this same hook (evidence_rig.py --stage), so the rig and
# the T3 tier put a fixture on the image by one mechanism, not two (GB-118).
run: $(TARGET) disk.img
	$(if $(RUN_STAGE),@echo "=== run: stage ==="; ROOT="$(CURDIR)" $(SHELL) -c "$$RUN_STAGE" || { echo "run: STAGE FAILED - refusing to boot a stale image"; exit 2; },)
	$(QEMU_CMD)

# GX (docs/graphics-accel.md §3-D5): probe this host for a working
# accelerated QEMU configuration and print which mode `auto` will pick.
# Bounded (each probe <= 7 s) and harmless without DISPLAY — it prints
# "no DISPLAY -> soft" and skips the live GL probes.  The probes are
# device-free -S starts, so they never touch disk.img and never run a guest.
.PHONY: gpu-check
gpu-check:
	@echo "== gpu-check: host GL probe (docs/graphics-accel.md §1 / §3-D5) =="
	@TO=""; if command -v timeout >/dev/null 2>&1; then TO=timeout; elif command -v gtimeout >/dev/null 2>&1; then TO=gtimeout; fi; \
	if [ -z "$$DISPLAY" ]; then \
	  echo "gpu-check: no DISPLAY -> soft (GL probes skipped)"; \
	elif [ -z "$$TO" ]; then \
	  echo "gpu-check: no timeout(1)/gtimeout on this host -> live probes skipped"; \
	else \
	  probe() { label="$$1"; shift; log=$$(mktemp); \
	    "$$TO" 7 "$$@" >"$$log" 2>&1; rc=$$?; \
	    if [ "$$rc" -eq 124 ]; then echo "  ok        $$label"; return 0; fi; \
	    echo "  excluded  $$label (rc=$$rc)"; sed -n '1,2p' "$$log" | sed 's/^/            /'; return 1; }; \
	  GLARM=0; GLX64=0; \
	  echo "-- ARM (qemu-system-aarch64) --"; \
	  if command -v qemu-system-aarch64 >/dev/null 2>&1; then \
	    probe "gtk,gl=on + virtio-gpu-gl-device (the GL config)" \
	      qemu-system-aarch64 -M virt -cpu cortex-a53 -smp $(QEMU_SMP) -m 512M -accel tcg \
	      -display gtk,gl=on -device virtio-gpu-gl-device -S -monitor none -serial none -nodefaults && GLARM=1; \
	    probe "egl-headless,gl=on + virtio-gpu-gl-device (why it is excluded)" \
	      qemu-system-aarch64 -M virt -cpu cortex-a53 -smp $(QEMU_SMP) -m 512M -accel tcg \
	      -display egl-headless,gl=on -device virtio-gpu-gl-device -S -monitor none -serial none -nodefaults || true; \
	    probe "-display none + virtio-gpu-gl-device (why headless stays soft)" \
	      qemu-system-aarch64 -M virt -cpu cortex-a53 -smp $(QEMU_SMP) -m 512M -accel tcg \
	      -display none -device virtio-gpu-gl-device -S -monitor none -serial none -nodefaults || true; \
	    probe "gtk + virtio-gpu-device (soft fallback)" \
	      qemu-system-aarch64 -M virt -cpu cortex-a53 -smp $(QEMU_SMP) -m 512M -accel tcg \
	      -display gtk -device virtio-gpu-device -S -monitor none -serial none -nodefaults || true; \
	  else echo "  (qemu-system-aarch64 not on PATH)"; fi; \
	  if [ "$$GLARM" = "1" ]; then \
	    echo "  => ARM verdict: GL OK — auto picks virtio-gpu-gl-device + gtk,gl=on for interactive desktop boots"; \
	  else \
	    echo "  => ARM verdict: GL unavailable — auto falls back to soft (virtio-gpu-device + plain display)"; \
	  fi; \
	  X64Q="$(QEMU_GLFIX_X64)"; [ -n "$$X64Q" ] || X64Q=qemu-system-x86_64; \
	  echo "-- x64 ($$X64Q) --"; \
	  if command -v "$$X64Q" >/dev/null 2>&1; then \
	    probe "gtk,gl=on + virtio-gpu-gl-pci + -vga none (the GL config)" \
	      "$$X64Q" -M q35 -m 512M -display gtk,gl=on -device virtio-gpu-gl-pci -vga none -S -monitor none -serial none -nodefaults && GLX64=1 || true; \
	  else echo "  (qemu-system-x86_64 not on PATH)"; fi; \
	  if [ "$$GLX64" = "1" ] && [ -n "$(QEMU_GLFIX_X64)" ]; then \
	    echo "  => x64 verdict: GL OK with the patched QEMU — auto picks virtio-gpu-gl-pci + -vga none + gtk,gl=on for interactive desktop boots"; \
	  elif [ "$$GLX64" = "1" ]; then \
	    echo "  => x64 verdict: stock QEMU starts gtk,gl=on but its GL display is broken (tools/qemu-glfix/README.md) — auto stays soft; run tools/qemu-glfix/build.sh to enable GL"; \
	  else \
	    echo "  => x64 verdict: gtk,gl=on unavailable — auto falls back to plain gtk (no virtio device; guest uses BGA/std-VGA)"; \
	  fi; \
	fi
	@if [ "$(GX_GPU_GL)" = "1" ]; then \
	  echo "gpu-check: this invocation (QEMU_GPU=$(QEMU_GPU) MODE=$(MODE)) resolves to GL -> -display $(GX_GPU_DISPLAY) + -device $(GX_GPU_DEV) $(GX_X64_NOTE_GL)"; \
	else \
	  echo "gpu-check: this invocation (QEMU_GPU=$(QEMU_GPU) MODE=$(MODE)) resolves to soft -> -display $(GX_GPU_DISPLAY) + -device $(GX_GPU_DEV) $(GX_X64_NOTE_SOFT)"; \
	fi

# Rebuild the boot disk image from scratch (fresh mkfs + full mcopy).
# Unit-test suites WRITE to the disk (fat16 tests create/move files), so a
# re-run in the same tree needs a fresh image or stateful failures appear
# (fat16 move-across-dirs).  Touch the kernel so the image recipe re-runs —
# the recipe itself does dd+mkfs, so no deletions are involved.
.PHONY: fresh_disk
fresh_disk: $(TARGET)
	touch $(TARGET)
	$(MAKE) disk.img

# Clean rule to remove build artifacts
clean:
	-pkill -f qemu-system
	rm -rf obj $(TARGET) hobbyos disk.img disk_guest.img hobbyos-usb.img *.bin *.elf *.log *.BIN *_test_host *.BIN_host
	rm -f actual_qemu.ppm

memtest: $(MEM_TEST_BIN)

fileio_test: $(FILE_IO_BIN) 

fork_test: $(FORK_TEST_BIN)

tests: memtest fileio_test fork_test
	@echo "All test programs compiled"

# GB-057: the T3 tier is a GATE, not a boot.  `make test` = policed ARM run
# via tools/t3_tier.sh: it fails on any FAIL line in the console and on a
# run that never reaches its halt line.  The raw invocation is still
# `make MODE=test run` (that is what the wrapper calls).
test:
	bash tools/t3_tier.sh arm

# Raw, unpoliced boots (diagnostics only — never cite these as a tier).
test_run_raw:
	$(MAKE) MODE=test run

# P8.2 (browser.md §6): the 30-minute soak — a dedicated combined run.  The
# whole standard wave runs while TORTURE.BIN loops its combined groups for a
# 28-minute wall cap; "System halt" lands when the soak ends.  Bound it:
#   timeout 2100 make soak
soak:
	$(MAKE) MODE=soak run

unit_tests:
	$(MAKE) MODE=unit_tests run

desktop_test_run:
	$(MAKE) MODE=desktop_test run

pong_test_run:
	$(MAKE) MODE=pong_test run

filedialog_test_run:
	$(MAKE) MODE=filedialog_test run

# WK-1 M3 (draft 0003): build the kernel in jsc (single-program) mode.
# Booting needs the fork-side minimal disk; see the fork's
# HobbyOS/continuation/README.md for the full runner.
jsc_run:
	$(MAKE) MODE=jsc run

# WK-3 (draft 0003): build the kernel in webproc (single-program) mode.
# Booting needs the fork-side minimal disk; see the fork's
# HobbyOS/continuation/README.md for the full runner.
webproc_run:
	$(MAKE) MODE=webproc run

# Self-hosting (docs/selfhost/acceptance.md §5.2): MODE=selfhost boots the
# in-OS acceptance build driver SELFHOST.BIN (no desktop) with stdout/stderr
# on the serial console.  Needs SELFHOST.BIN + /SRC/SELFHOST.RUN on the boot
# disk (tools/selfhost-stage.sh or the disk.img recipe stage them).
selfhost_run:
	$(MAKE) MODE=selfhost run

filedialog_test:
	python3 ./run_filedialog_test.py

desktop_test:
	python3 ./run_desktop_test.py

# Build everything `desktop_test` boots (kernel, userland apps, disk.img) without
# starting QEMU.  run_desktop_test.py runs this first so DESKTOP_TEST_TIMEOUT
# measures GUEST time only: the timeout is anchored at the harness start, and on
# a cold copy the build alone can exceed it -- the tier then reports "Timeout
# waiting for SCREENSHOT_READY" for a guest that never booted (linuxci,
# 2026-10-26: 120 s budget, still compiling ICU when it expired).
desktop_test_build:
	$(MAKE) MODE=desktop_test disk.img

desktop_apps_test:
	python3 ./run_desktop_apps_test.py

xcalc_test:
	python3 ./run_xcalc_test.py

antfarm_test:
	python3 ./run_antfarm_test.py

xeyes_test:
	python3 ./run_xeyes_test.py

# IceWM desktop (icewm.md §4.5): headless DESKTOP=icewm boot with
# QMP screenshots.  M5 stub scenario: make icewm_test ICEWM_TEST_ARGS=--stubs
icewm_test:
	python3 ./run_icewm_test.py --arch $(ARCH) $(ICEWM_TEST_ARGS)

files_nav_test:
	python3 ./run_files_nav_test.py

apps_test_run:
	$(MAKE) MODE=apps_test run

apps_test:
	python3 ./run_apps_test.py

# Image size in MiB (see the disk.img recipe).  1024 is the historical default.
DISK_MB ?= 1024
SWAPFILE_MB ?= 16

# --- Host Compatibility Build Targets ---
HOST_CC = tools/host/host-cc.sh
HOST_CFLAGS = -Wall -Wextra -g -Isrc/user_include -Isrc/user_include/graphics -DHOST_TEST

include src/user/xcompat/Makefile.inc

# GB-085 make-dependency fix: every host test object and binary that links
# compat (the shared filesystem-mock layer) must rebuild when compat.c or
# the shared scratch-dir header changes -- a stale obj/host_compat.o was the
# second cause of the recurring "phantom 11" failures (see GB-085).
HOST_TEST_COMMON_DEPS = src/host/compat.c src/host/ho_scratch.h

obj/host_%.o: src/host/%.c src/user_include/*.h src/user_include/graphics/*.h $(HOST_TEST_COMMON_DEPS)
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@

obj/host_user_desktop.o: src/user/desktop.c src/user_include/*.h src/user_include/graphics/*.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -Dmain=desktop_main -c $< -o $@

obj/host_user_%.o: src/user/%.c src/user_include/*.h src/user_include/graphics/*.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@

obj/host_user_graphics_%.o: src/user/graphics/%.c src/user_include/graphics/*.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@

# X11 support library, host build (tests run it against the mock fb).
obj/host_user_x11_%.o: src/user/x11/%.c src/user/x11/*.h src/user/x11/include/X11/*.h src/user_include/*.h src/user_include/graphics/*.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) $(X11_INC) -c $< -o $@

# xcalc: the ported X11 calculator -- core, layout, real pixels and the
# real entry point (fork + pipes into xcalc_main).
XCALC_TEST = xcalc_test_host
obj/host_xcalc_test.o: src/host/xcalc_test.c src/user/x11/apps/xcalc/main.c src/user/x11/*.h src/user/x11/include/X11/*.h src/user_include/*.h src/user_include/graphics/*.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) $(X11_INC) -Isrc/user/x11 -c $< -o $@
$(XCALC_TEST): obj/host_xcalc_test.o obj/host_user_x11_xlib_display.o obj/host_user_x11_xlib_window.o obj/host_user_x11_xlib_draw.o obj/host_user_x11_xlib_event.o obj/host_user_graphics_graphics.o obj/host_compat.o
	$(HOST_CC) -o $@ $^

# antfarm: the xantfarm port -- world setup, the simulation, the
# checkpoint format and the real entry point (fork + pipes into
# antfarm_main).
ANTFARM_TEST = antfarm_test_host
obj/host_antfarm_test.o: src/host/antfarm_test.c src/user/x11/apps/antfarm/main.c src/user/x11/*.h src/user/x11/include/X11/*.h src/user_include/*.h src/user_include/graphics/*.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) $(X11_INC) -Isrc/user/x11 -c $< -o $@
$(ANTFARM_TEST): obj/host_antfarm_test.o obj/host_user_x11_xlib_display.o obj/host_user_x11_xlib_window.o obj/host_user_x11_xlib_draw.o obj/host_user_x11_xlib_event.o obj/host_user_graphics_graphics.o obj/host_compat.o
	$(HOST_CC) -o $@ $^

# xeyes: the xeyes port -- the transform, the pupil math, real arc
# pixels and the real entry point (fork + pipes into xeyes_main).
XEYES_TEST = xeyes_test_host
obj/host_xeyes_test.o: src/host/xeyes_test.c src/user/x11/apps/xeyes/main.c src/user/x11/*.h src/user/x11/include/X11/*.h src/user_include/*.h src/user_include/graphics/*.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) $(X11_INC) -Isrc/user/x11 -c $< -o $@
$(XEYES_TEST): obj/host_xeyes_test.o obj/host_user_x11_xlib_display.o obj/host_user_x11_xlib_window.o obj/host_user_x11_xlib_draw.o obj/host_user_x11_xlib_event.o obj/host_user_graphics_graphics.o obj/host_compat.o
	$(HOST_CC) -o $@ $^

# xnibbler: the nibbler/Snake port -- the board logic (reset / step / turn /
# food / wall / self-collision), driven directly with no X or display.
XNIBBLER_TEST = xnibbler_test_host
obj/host_xnibbler_test.o: src/host/xnibbler_test.c src/user/x11/apps/xnibbler/main.c src/user/x11/*.h src/user/x11/include/X11/*.h src/user_include/*.h src/user_include/graphics/*.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) $(X11_INC) -Isrc/user/x11 -c $< -o $@
$(XNIBBLER_TEST): obj/host_xnibbler_test.o obj/host_user_x11_xlib_display.o obj/host_user_x11_xlib_window.o obj/host_user_x11_xlib_draw.o obj/host_user_x11_xlib_event.o obj/host_user_graphics_graphics.o obj/host_compat.o
	$(HOST_CC) -o $@ $^

obj/host_x11_lib_test.o: src/host/x11_lib_test.c src/user/x11/*.h src/user/x11/include/X11/*.h src/user_include/*.h src/user_include/graphics/*.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) $(X11_INC) -Isrc/user/x11 -c $< -o $@

# X11 support library: the desktop protocol in both directions, the
# shadow/backing store and event decoding (src/user/x11/), plus the
# outbound byte capture and mock-fb pixel checks.
X11_LIB_TEST = x11_lib_test_host
$(X11_LIB_TEST): obj/host_x11_lib_test.o obj/host_user_x11_xlib_display.o obj/host_user_x11_xlib_window.o obj/host_user_x11_xlib_draw.o obj/host_user_x11_xlib_event.o obj/host_user_graphics_graphics.o obj/host_compat.o
	$(HOST_CC) -o $@ $^

EDITOR_HOST = EDITOR.BIN_host

$(EDITOR_HOST): obj/host_user_editor.o obj/host_compat.o obj/host_user_dialog.o obj/host_user_filedialog.o
	$(HOST_CC) -o $@ $^

EDITOR_TEST_BIN = editor_test_host
$(EDITOR_TEST_BIN): obj/host_editor_test.o obj/host_user_desktop.o obj/host_user_graphics_graphics.o obj/host_user_graphics_window.o obj/host_compat.o obj/host_user_dialog.o obj/host_user_filedialog.o
	$(HOST_CC) -o $@ $^

# Menu ordering + display-label unit tests (link desktop.c like editor_test).
DESKTOP_MENU_TEST = desktop_menu_test_host
$(DESKTOP_MENU_TEST): obj/host_desktop_menu_test.o obj/host_user_desktop.o obj/host_user_graphics_graphics.o obj/host_user_graphics_window.o obj/host_compat.o obj/host_user_dialog.o obj/host_user_filedialog.o
	$(HOST_CC) -o $@ $^

# Desktop drag & drop plumbing + ESC ] R run-in-window helpers (desktop.c).
DESKTOP_DRAG_TEST = desktop_drag_test_host
$(DESKTOP_DRAG_TEST): obj/host_desktop_drag_test.o obj/host_user_desktop.o obj/host_user_graphics_graphics.o obj/host_user_graphics_window.o obj/host_compat.o obj/host_user_dialog.o obj/host_user_filedialog.o
	$(HOST_CC) -o $@ $^

# S2 game-launcher /GAMES scan + menu ordering (games_scan.c, GB-039): pure
# classify/order host test; links host_compat for libc stubs only.
GAMES_SCAN_TEST = games_scan_test_host
$(GAMES_SCAN_TEST): obj/host_games_scan_test.o obj/host_user_games_scan.o obj/host_compat.o
	$(HOST_CC) -o $@ $^

# GB-045: GFXBENCH burst-per-flush stats host golden (gfx_stats.c is pure).
GFX_STATS_TEST = gfx_stats_test_host
$(GFX_STATS_TEST): obj/host_gfx_stats_test.o obj/host_user_gfx_stats.o
	$(HOST_CC) -o $@ $^

# Desktop keyboard input: Ctrl+letter control bytes and the software key
# auto-repeat (map_key_char/key_may_repeat/key_repeat_tick in desktop.c).
# The test includes src/user/desktop.c directly (file-scope state), so it
# must NOT link host_user_desktop.o (that would duplicate every symbol).
DESKTOP_INPUT_TEST = desktop_input_test_host
$(DESKTOP_INPUT_TEST): obj/host_desktop_input_test.o obj/host_user_graphics_graphics.o obj/host_user_graphics_window.o obj/host_compat.o obj/host_user_dialog.o obj/host_user_filedialog.o
	$(HOST_CC) -o $@ $^

# Desktop terminal surface: the ESC ] V / ] S handshake and the character
# grid a curses program (nano) draws on (window.c wm_term_* + the CSI
# dispatch in desktop.c).  Also includes desktop.c directly, same reason.
DESKTOP_TERM_TEST = desktop_term_test_host
$(DESKTOP_TERM_TEST): obj/host_desktop_term_test.o obj/host_user_graphics_graphics.o obj/host_user_graphics_window.o obj/host_compat.o obj/host_user_dialog.o obj/host_user_filedialog.o
	$(HOST_CC) -o $@ $^

# Desktop pixel-mode surface: the ESC ] X / ] G handshake, repair requests
# (ESC [ E), the wallpaper carve and pixel input -- what the X11 support
# library (src/user/x11/) rides on.  Includes desktop.c directly, same
# reason as the term test.
DESKTOP_PIXEL_TEST = desktop_pixel_test_host
$(DESKTOP_PIXEL_TEST): obj/host_desktop_pixel_test.o obj/host_user_graphics_graphics.o obj/host_user_graphics_window.o obj/host_compat.o obj/host_user_dialog.o obj/host_user_filedialog.o
	$(HOST_CC) -o $@ $^

# nano <-> desktop integration: the curses shim (a separate host object,
# linked like a program would) driven against the real desktop terminal
# surface, over the wire protocol (hb_set_io transport).
NANO_TERM_TEST = nano_term_test_host
$(NANO_TERM_TEST): obj/host_nano_term_test.o obj/nano_hb_curses_host.o obj/host_user_graphics_graphics.o obj/host_user_graphics_window.o obj/host_compat.o obj/host_user_dialog.o obj/host_user_filedialog.o
	$(HOST_CC) -o $@ $^

# The shim compiled for the host (the port's own file, host build).
obj/nano_hb_curses_host.o: src/user/nano/hb_curses.c src/user/nano/hb_curses.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -Isrc/user/nano -c $< -o $@

# The two desktop tests that #include src/user/desktop.c directly must
# rebuild when it (or the window layer) changes.
obj/host_desktop_input_test.o obj/host_desktop_term_test.o obj/host_nano_term_test.o obj/host_desktop_pixel_test.o: src/user/desktop.c src/user/graphics/window.c

# Cross-application host suite: every desktop app in one binary, in-process
# checks plus forked end-to-end runs on pipes. Single TU (includes the app
# sources), so it is built directly from src/host/apps_suite_test.c.
# Run from a scratch cwd: tasks/notes persist TODO.TXT / NOTES.TXT there.
APPS_SUITE_TEST = apps_suite_test_host
$(APPS_SUITE_TEST): src/host/apps_suite_test.c src/user/sysmon.c src/include/sysstat.h src/host/compat.c src/user/gui.c src/user/dialog.c src/user/filedialog.c src/user/graphics/wsurf.c $(HOST_TEST_COMMON_DEPS)
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) src/host/apps_suite_test.c src/host/compat.c src/user/gui.c src/user/dialog.c src/user/filedialog.c src/user/graphics/wsurf.c -o $@

# NFS protocol codecs against real nfsd fixtures (src/host/nfs_fixtures.h,
# regenerated with tools/capture_nfs_fixtures.py).  Single TU with the kernel
# codec source: no kernel dependencies.
NFS_PROTO_TEST = nfs_proto_test_host
$(NFS_PROTO_TEST): src/host/nfs_proto_test.c src/kernel/nfs_proto.c src/host/nfs_fixtures.h
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) src/kernel/nfs_proto.c src/host/nfs_proto_test.c -o $@

# GB-026 Linux fb ABI surface: pure single-TU host golden tests (T1/T4)
# for src/kernel/fb_ioctl.c, the device-free FBIOGET_VSCREENINFO/
# FSCREENINFO fill logic whose struct layouts + request numbers are locked
# against <linux/fb.h> on the host (the nfs_proto/ipc_proto/evdev pattern).
FB_IOCTL_TEST = fb_ioctl_test_host
$(FB_IOCTL_TEST): src/host/fb_ioctl_test.c src/kernel/fb_ioctl.c src/include/linux_fb.h src/include/display_mode.h
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) src/kernel/fb_ioctl.c src/host/fb_ioctl_test.c -o $@
# B8G8R8A8 framebuffer pixel packing + geometry lock (GB-025/026): T1 host
# golden for src/include/fb_pixel.h — the concrete byte order ([blue,green,red,alpha])
# and pixel/row offset math under fb_ioctl_test's struct-field checks
# (docs/linux-abi.md §9; single-header precedent like linux_input.h).
FB_PIXEL_TEST = fb_pixel_test_host
$(FB_PIXEL_TEST): src/host/fb_pixel_test.c src/include/fb_pixel.h src/include/display_mode.h
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) src/host/fb_pixel_test.c -o $@
# M2 device-surface contract (GB-033): T1/T4 host tie-together of the full
# Linux device-ABI surface a static-musl SDL fbcon+evdev app depends on —
# fb_var<->pixel byte-order consistency, smem geometry, FBIOGET_*/FBIOBLANK/
# EVIOCGVERSION vs <linux/{fb,input}.h>, gamepad-code space (docs §9).
# Links the device-free fb TUs (fb_ioctl.c + fb_mmap.c) with the test.
M2_CONTRACT_TEST = m2_dev_contract_test_host
$(M2_CONTRACT_TEST): src/host/m2_dev_contract_test.c src/kernel/fb_ioctl.c src/kernel/fb_mmap.c src/include/linux_fb.h src/include/fb_ioctl.h src/include/fb_mmap.h src/include/linux_input.h src/include/linux_joystick.h src/include/fb_pixel.h src/include/display_mode.h
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) src/kernel/fb_ioctl.c src/kernel/fb_mmap.c src/host/m2_dev_contract_test.c -o $@
# PS/2 -> evdev decode: pure single-TU host golden tests (T1) for
# src/kernel/evdev.c, the device-free translator shared with the real
# virtio-input driver (the nfs_proto/ipc_proto host-test precedent).
EVDEV_TEST = evdev_test_host
# GB-042 gamepad/joystick evdev event-code ABI lock: T1/T4 golden + differential
# for src/include/linux_joystick.h (face/bumper BTN_*, stick/trigger/d-pad ABS_*)
# vs <linux/input.h> / <linux/input-event-codes.h> when present — the axis/button
# register surface SDL's gamecontroller layer consumes (docs/linux-abi.md §9).
JOYPAD_TEST = joypad_test_host
$(JOYPAD_TEST): src/host/joypad_test.c src/include/linux_joystick.h
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) src/host/joypad_test.c -o $@
$(EVDEV_TEST): src/host/evdev_test.c src/kernel/evdev.c src/include/evdev.h
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) src/kernel/evdev.c src/host/evdev_test.c -o $@
# nanosleep/clock_gettime/gettimeofday parity + timer precision (GB-028): T4
# differential host test that RUNS real Linux clock_gettime/gettimeofday/
# nanosleep and asserts the numeric ABI (CLOCK_* values, timespec/timeval
# 16 B layout) + the timing behaviour the compat layer must match for SDL
# (CLOCK_MONOTONIC monotonicity, nanosleep never under-sleeps and stays
# within an overshoot tolerance, wall clock advances).
CLOCKABI_TEST = clockabi_test_host
$(CLOCKABI_TEST): src/host/clockabi_test.c
	$(HOST_CC) $(HOST_CFLAGS) src/host/clockabi_test.c -o $@

# GB-060 stale-owner lock steal: T1 host test that compiles the REAL x64 lock
# implementation and asserts the rule that makes the mechanism safe -- a lock with
# a live owner is never freed (no matter how long anyone waits), a lock whose
# owner is a recorded-halted CPU is freed and re-acquired normally, and a CPU
# never frees its own lock.
LOCKSTEAL_TEST = locksteal_test_host
$(LOCKSTEAL_TEST): src/host/locksteal_test.c src/kernel/arch/x64/locks.c src/kernel/lockscale.c src/include/lock.h
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) src/kernel/arch/x64/locks.c src/kernel/lockscale.c src/host/locksteal_test.c -o $@

# GB-246 SEC-4 panic report: the prologue -> canary-slot rule and the
# expected/found formatter are unit-tested on the host (the panic path itself
# halts, so a synthetic smashed frame is the falsifier: found != guard must
# print pc, guard, found and delta rather than crashing silently).
#
# The two decoders in ssp_report.c are `#ifdef __x86_64__` so the ARM kernel TU
# compiles them away -- but they are pure byte-pattern logic over a synthetic
# prologue (no asm, no arch types, only <stdint.h>), so a host test that ran
# without them would assert nothing on an arm64 Mac: the stub returns 0 and the
# two prologue checks fail.  Compile the host leg with the x86_64 lane forced on
# and the decoder is exercised on every host.  Do NOT copy this flag onto the
# kernel build (obj/$(ARCH)/ssp_report.o) -- there it must follow the arch.
SSP_REPORT_TEST = ssp_report_test_host
$(SSP_REPORT_TEST): src/host/ssp_report_test.c src/kernel/ssp_report.c src/include/ssp.h
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) -D__x86_64__ src/kernel/ssp_report.c src/host/ssp_report_test.c -o $@

# memfd_create + shared-memory ABI surface (GB-030): T4 differential test that
# RUNS the real Linux memfd_create/fcntl(F_ADD_SEALS)/mmap(MAP_SHARED) on the
# host and proves the concrete behaviour + numeric ABI the compat layer must
# match (syscall 319, MFD_* flags, F_ADD_SEALS/F_GET_SEALS, F_SEAL_*, and
# two-process MAP_SHARED write visibility after fork — the SDL-surface
# requirement).  Skips where memfd_create is unavailable (non-Linux).
MEMFD_TEST = memfd_test_host
$(MEMFD_TEST): src/host/memfd_test.c
	$(HOST_CC) $(HOST_CFLAGS) src/host/memfd_test.c -o $@

# M5c: the VFS prefix bind that serves Mono's managed assemblies from the FAT
# volume (docs/rimworld-m5-managed.md).  Compiles the real kernel translation
# unit, not a copy, and asserts the contract the game depends on: component
# boundaries (so ManagedX is not captured), idempotence (paths cross vfs_abs_path
# more than once), longest-prefix, the chain refusal that keeps idempotence
# true, and no-truncation.
# cp/ext2 (docs/cp-ext2.md): the ext2 core against mke2fs/e2fsck/debugfs.
# Host-bound (needs e2fsprogs; SKIPs cleanly without them).
EXT2_TEST = ext2_test_host
$(EXT2_TEST): src/host/ext2_test.c src/kernel/ext2.c src/kernel/crc32c.c src/kernel/jbd2.c src/kernel/ext4_fsck.c src/kernel/part.c src/include/ext2.h src/include/crc32c.h src/include/jbd2.h src/include/ext4_fsck.h src/include/part.h
	$(HOST_CC) -Isrc/include -Wall -Wextra -g -O1 src/kernel/ext2.c src/kernel/crc32c.c src/kernel/jbd2.c src/kernel/ext4_fsck.c src/kernel/part.c src/host/ext2_test.c -o $@
ext2_test_run: $(EXT2_TEST)
	$(HOST_RUN_EXT2) ./$(EXT2_TEST)
host_tests_linux: ext2_test_run
host_tests_portable: ext2_test_run
.PHONY: ext2_test_run

EXT4_FSCK_TEST = ext4_fsck_test_host
$(EXT4_FSCK_TEST): src/host/ext4_fsck_test.c src/kernel/ext4_fsck.c src/kernel/ext2.c src/kernel/jbd2.c src/kernel/crc32c.c src/kernel/part.c src/include/ext4_fsck.h src/include/ext2.h src/include/jbd2.h src/include/crc32c.h src/include/part.h
	$(HOST_CC) -Isrc/include -Wall -Wextra -g -O1 src/kernel/ext4_fsck.c src/kernel/ext2.c src/kernel/jbd2.c src/kernel/crc32c.c src/kernel/part.c src/host/ext4_fsck_test.c -o $@
ext4_fsck_test_run: $(EXT4_FSCK_TEST)
	$(HOST_RUN_EXT2) ./$(EXT4_FSCK_TEST)
host_tests_linux: ext4_fsck_test_run
host_tests_portable: ext4_fsck_test_run
.PHONY: ext4_fsck_test_run

HOST_RUN_EXT2 = @sh -c 'if command -v timeout >/dev/null 2>&1; then exec timeout 300 "$$@"; else exec "$$@"; fi' sh

# --- USB Installer host tests, USB image & E2E QEMU test ---
BLKDEV_TEST = blkdev_test_host
$(BLKDEV_TEST): src/kernel/blkdev.c src/kernel/blkdev_test.c src/include/blkdev.h
	$(HOST_CC) -Wall -Wextra -Werror -DHOST_TEST -Isrc/include src/kernel/blkdev.c src/kernel/blkdev_test.c -o $@

INSTALL_ENGINE_TEST = install_engine_test_host
$(INSTALL_ENGINE_TEST): src/user/installer/install_engine.c src/user/installer/gpt_writer.c src/user/installer/fs_format.c src/user/installer/install_engine_test.c src/user/installer/install_engine.h src/user/installer/gpt_writer.h src/user/installer/fs_format.h src/kernel/part.c src/kernel/ext2.c src/kernel/jbd2.c src/kernel/crc32c.c src/kernel/ext4_fsck.c src/include/part.h src/include/ext2.h src/include/jbd2.h src/include/crc32c.h src/include/ext4_fsck.h
	$(HOST_CC) -Wall -Wextra -g -O1 -DHOST_TEST -Isrc/include -Isrc/user/installer src/user/installer/install_engine.c src/user/installer/gpt_writer.c src/user/installer/fs_format.c src/user/installer/install_engine_test.c src/kernel/part.c src/kernel/ext2.c src/kernel/jbd2.c src/kernel/crc32c.c src/kernel/ext4_fsck.c -o $@

ifeq ($(OS),macos)
  NCURSES_HOMEBREW_DIR := $(firstword $(wildcard /opt/homebrew/opt/ncurses /usr/local/opt/ncurses))
  TUI_HOST_NCURSES_INC = $(if $(NCURSES_HOMEBREW_DIR),-I$(NCURSES_HOMEBREW_DIR)/include -I$(NCURSES_HOMEBREW_DIR)/include/ncursesw,)
  TUI_HOST_NCURSES_LIB = $(if $(NCURSES_HOMEBREW_DIR),-L$(NCURSES_HOMEBREW_DIR)/lib -lncursesw,-lncurses)
else
  TUI_HOST_NCURSES_INC =
  TUI_HOST_NCURSES_LIB = -lncursesw -lutil
endif

TUI_HOST_TEST = tui_host_test_host
$(TUI_HOST_TEST): src/user/installer/tui.c src/user/installer/wizard.c src/user/installer/fbcon_host.c src/user/installer/tui_host_test.c src/user/installer/tui.h src/user/installer/wizard.h src/user/installer/fbcon_host.h src/user/installer/install_engine.h
	$(HOST_CC) -Wall -Wextra -g -O1 -DHOST_TEST -DFBCON_NO_MAIN -Isrc/include -Isrc/user/installer $(TUI_HOST_NCURSES_INC) src/user/installer/tui.c src/user/installer/wizard.c src/user/installer/fbcon_host.c src/user/installer/tui_host_test.c $(TUI_HOST_NCURSES_LIB) -o $@

.PHONY: installer_host_test usb-image installer_e2e_test
installer_host_test: $(BLKDEV_TEST) $(INSTALL_ENGINE_TEST) $(TUI_HOST_TEST)
	./$(BLKDEV_TEST)
	PATH="/opt/homebrew/opt/e2fsprogs/sbin:/opt/homebrew/sbin:$(PATH)" ./$(INSTALL_ENGINE_TEST)
	./$(TUI_HOST_TEST)

USB_SLIM ?= 1
USB_SLIM_ARG := $(if $(filter 1,$(USB_SLIM)),--slim,)
USB_ROOT_ARG := $(if $(filter fat16,$(ROOT_FS)),,--root-dir $(ROOT_STAGE))
usb-image: disk.img $(INSTALL_BIN) $(FBCON_BIN)
ifeq ($(ARCH),arm)
	python3 tools/mkusb.py --arch arm --arm-kernel hobbyos.bin --install-bin $(INSTALL_BIN) --fbcon-bin $(FBCON_BIN) $(USB_ROOT_ARG) $(USB_SLIM_ARG) --out hobbyos-usb.img
else
	python3 tools/mkusb.py --arch intel --x64-kernel obj/intel/hobbyos.boot.elf --install-bin $(INSTALL_BIN) --fbcon-bin $(FBCON_BIN) $(USB_ROOT_ARG) $(USB_SLIM_ARG) --out hobbyos-usb.img
endif

installer_e2e_test: usb-image
	python3 tools/test_usb_installer_e2e.py --arch $(ARCH) --usb-img hobbyos-usb.img

VFS_BIND_TEST = vfs_bind_test_host
$(VFS_BIND_TEST): src/host/vfs_bind_test.c src/kernel/vfs_bind.c src/include/vfs_bind.h
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) src/kernel/vfs_bind.c src/host/vfs_bind_test.c -o $@

# Linux evdev / input ABI lock (GB-027): header-only T1/T4 golden test for
# src/include/linux_input.h (struct input_event/input_absinfo layout, EV_*, BTN_*,
# KEY_*, ABS_*, REL_* codes, EVIOCG* request numbers) vs <linux/input.h> when the
# Linux headers are present — the input half of the /dev/input/event* contract
# (docs/linux-abi.md §9).  Same single-header pattern as linux_fb.h + fb_ioctl.
LINUX_INPUT_TEST = linux_input_test_host
$(LINUX_INPUT_TEST): src/host/linux_input_test.c src/include/linux_input.h
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) src/host/linux_input_test.c -o $@
# GB-027 /dev/input/event* node logic: device-free T1/T4 golden + differential
# for src/kernel/input_node.c (event->Linux input_event translation, EVIOCG*
# ioctl route + arg size) vs <linux/input.h> when present — the read/probe
# half of the compat input node (docs/linux-abi.md §9).
INPUT_NODE_TEST = input_node_test_host
$(INPUT_NODE_TEST): src/host/input_node_test.c src/kernel/input_node.c src/include/input_node.h src/include/linux_input.h src/include/evdev.h
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) src/kernel/input_node.c src/host/input_node_test.c -o $@

# GB-051 audio assert: device-free compat audio-surface decision (GB-029) —
# /dev/dsp (OSS) open -> ENODEV + SDL dummy silent-safe path. Single-TU host
# golden (src/kernel/audio_stub.c), T1 differential vs <errno.h>; runs in
# host_tests (the in-OS T5 playthrough leg is the separately wall-gated gate).
# C0-console: the line-atomic kernel console (src/kernel/kconsole.c) with stub
# arch hooks -- multi-call rows, IRQ rows on the same CPU, preempted threads,
# the diagnostic filter, user lines in pieces, the bounded lock (docs/cp-console.md).
KCONSOLE_TEST = kconsole_test_host
$(KCONSOLE_TEST): src/host/kconsole_test.c src/host/cons_host_shim.h src/kernel/kconsole.c src/include/console.h
	$(HOST_CC) -Isrc/include -Isrc/host $(HOST_CFLAGS) -DCONS_HOST_TEST src/kernel/kconsole.c src/host/kconsole_test.c -o $@
# H4-kglitch (cp-hunt H1-14): the x64 stall watchdog's "console silent" test
# (src/include/wd_silence.h) -- a console stamped after `now` is not silence.
WD_SILENCE_TEST = wd_silence_test_host
$(WD_SILENCE_TEST): src/host/wd_silence_test.c src/include/wd_silence.h
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) src/host/wd_silence_test.c -o $@

NV_CORE_TEST = nv_core_test_host
$(NV_CORE_TEST): src/host/nv_core_test.c src/kernel/nv/nv_vram.c src/kernel/nv/nv_mmu.c src/kernel/nv/nv_sync.c src/kernel/nv/nv_core.h src/kernel/nv/nv_priv.h src/include/nv_drm.h src/include/errno.h
	$(HOST_CC) -std=gnu23 -Isrc/include -Isrc/kernel/nv $(HOST_CFLAGS) -DNV_HOST_TEST src/host/nv_core_test.c src/kernel/nv/nv_vram.c src/kernel/nv/nv_mmu.c src/kernel/nv/nv_sync.c -o $@

LINUX_SYSFS_DRM_TEST = linux_sysfs_drm_test_host
$(LINUX_SYSFS_DRM_TEST): src/host/linux_sysfs_drm_test.c src/kernel/linux_compat_sysfs_drm.c src/include/linux_compat_sysfs_drm.h
	$(HOST_CC) -std=gnu23 -Isrc/include $(HOST_CFLAGS) -DSYSFS_DRM_HOST_TEST src/host/linux_sysfs_drm_test.c src/kernel/linux_compat_sysfs_drm.c -o $@

LINUX_PROC_NET_TEST = linux_proc_net_test_host
$(LINUX_PROC_NET_TEST): src/host/linux_proc_net_test.c
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) src/host/linux_proc_net_test.c -o $@

DRI3_XSHMFENCE_TEST = dri3_xshmfence_test_host
$(DRI3_XSHMFENCE_TEST): src/host/dri3_xshmfence_test.c third_party/x11/ddx/include/drm_fourcc.h src/include/ipc_proto.h
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) src/host/dri3_xshmfence_test.c -o $@

HBRDP_TEST = hbrdp_test_host
$(HBRDP_TEST): src/host/hbrdp_test.c src/kernel/hbrdp.c src/kernel/hbrdp_audio.c src/include/hbrdp.h
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) -pthread -DHBRDP_HOST_TEST src/kernel/hbrdp.c src/kernel/hbrdp_audio.c src/host/hbrdp_test.c -o $@

INOTIFY_TEST = inotify_test_host
$(INOTIFY_TEST): src/host/inotify_test.c src/kernel/linux_compat_inotify.c src/include/linux_compat_inotify.h
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) -DINOTIFY_HOST_TEST src/kernel/linux_compat_inotify.c src/host/inotify_test.c -o $@

EPOLL_ET_TEST = epoll_et_test_host
$(EPOLL_ET_TEST): src/host/epoll_et_test.c src/include/epoll_et.h
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) src/host/epoll_et_test.c -o $@

HBRDP_AUDIO_TEST = hbrdp_audio_test_host
$(HBRDP_AUDIO_TEST): src/host/hbrdp_audio_test.c src/kernel/hbrdp.c src/kernel/hbrdp_audio.c src/kernel/linux_snd.c src/kernel/linux_snd_params.c src/include/hbrdp.h src/include/linux_snd.h
	@mkdir -p obj/host_audio_test
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) -pthread -DHBRDP_HOST_TEST -c src/kernel/hbrdp.c -o obj/host_audio_test/hbrdp.o
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) -pthread -DHBRDP_HOST_TEST -c src/kernel/hbrdp_audio.c -o obj/host_audio_test/hbrdp_audio.o
	$(HOST_CC) -Isrc/include -Isrc/host $(HOST_CFLAGS) -pthread -DLSND_HOST_TEST -DLSND_HOST_WITH_HBRDP -c src/kernel/linux_snd.c -o obj/host_audio_test/linux_snd.o
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) -c src/kernel/linux_snd_params.c -o obj/host_audio_test/linux_snd_params.o
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) -pthread -c src/host/hbrdp_audio_test.c -o obj/host_audio_test/hbrdp_audio_test.o
	$(HOST_CC) -pthread obj/host_audio_test/*.o -lm -o $@

XSESS_SERVICES_TEST = xsess_services_test_host
$(XSESS_SERVICES_TEST): tools/chrome/test_xsess_services.c src/user/x11sess/xsess_services.h
	$(HOST_CC) -Wall -Wextra -Werror -Isrc/user/x11sess $< -o $@

# H4-kglitch (docs/cp-kglitch.md §1): the wire lock with real threads, one per
# CPU, and a holder stalled mid-row (a whole-guest host stall, a short and a
# long single-vCPU stall).  The bound is shortened to 300 ms for the test.
KCONSOLE_MT_TEST = kconsole_mt_test_host
$(KCONSOLE_MT_TEST): src/host/kconsole_mt_test.c src/host/cons_host_shim.h src/kernel/kconsole.c src/include/console.h
	$(HOST_CC) -Isrc/include -Isrc/host $(HOST_CFLAGS) -pthread -DCONS_HOST_TEST -DCONS_WAIT_US=300000ULL src/kernel/kconsole.c src/host/kconsole_mt_test.c -o $@

# C4-audio (docs/cp-audio.md): the ALSA hw_params refine/choose engine
# (src/kernel/linux_snd_params.c), the same TU the kernel's /dev/snd PCM uses.
LINUX_SND_PARAMS_TEST = linux_snd_params_test_host
$(LINUX_SND_PARAMS_TEST): src/host/linux_snd_params_test.c src/kernel/linux_snd_params.c src/include/linux_snd_params.h
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) src/kernel/linux_snd_params.c src/host/linux_snd_params_test.c -o $@

AUDIO_STUB_TEST = audio_stub_test_host
$(AUDIO_STUB_TEST): src/host/audio_stub_test.c src/kernel/audio_stub.c src/include/audio_stub.h
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) src/kernel/audio_stub.c src/host/audio_stub_test.c -o $@

# /dev/fb0 mmap translation + fb blank/activate ABI surface: pure single-TU
# host golden tests (T1) for src/kernel/fb_mmap.c, the device-free mmap half
# of the compat /dev/fb0 node (GB-025).  When <linux/fb.h> and a real /dev/fb0
# exist on the host it also differentially locks the request number + mmap
# window rules (the fb_ioctl/evdev/nfs_proto single-TU precedent).
FB_MMAP_TEST = fb_mmap_test_host
$(FB_MMAP_TEST): src/host/fb_mmap_test.c src/kernel/fb_mmap.c src/kernel/fb_ioctl.c src/include/fb_mmap.h src/include/fb_ioctl.h src/include/linux_fb.h src/include/display_mode.h
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) src/kernel/fb_mmap.c src/kernel/fb_ioctl.c src/host/fb_mmap_test.c -o $@

# GB-032 SDL test app: one C file drawing on the fb surface + blitting a 2D
# buffer + echoing evdev/gamepad input.  Built (a) as the x86_64 static-PIE
# image the GB-013 loader maps (same flags the loader accepts: ET_DYN, no
# PT_INTERP), and (b) into the host golden suite as the T1/T4 gate.  T4 parses
# the REAL static-PIE binary with src/kernel/elf_image.c and cross-checks the
# type against readelf — a differential, and it runs inside host_tests.
#
# GB-137 (2026-11-01): build SDLAPP.BIN with musl-gcc.  `clang
# --target=x86_64-linux-musl` is not a musl build on this fleet: the driver
# compiles for the musl triple but links through the host ld with glibc paths
# (`/usr/bin/ld -L/lib/x86_64-linux-gnu`), producing an 862,760-byte glibc
# static-PIE regardless of the triple.  musl-gcc produces a real musl
# static-PIE here (46,800 bytes, 11 R_X86_64_RELATIVE) and it runs clean on the
# loader.  The build fix stands on that measurement alone; it is NOT evidence
# about any earlier 0xCF8 fault (that control rebuilt a third, non-identical
# binary — see GB-137's card).  A missing musl-gcc must fail the build loudly
# rather than silently shipping a glibc binary.
#
# macOS has no `musl-gcc` (that wrapper is Debian/Ubuntu musl-tools), and no
# Homebrew musl cross toolchain can stand in: they all ship a static-only
# (non-PIC) libc.a, so `-static-pie` dies with "relocation R_X86_64_32 ... can
# not be used when making a PIE object", and `zig cc` emits PT_TLS + TPOFF
# relocations the loader refuses by name.  So only a real musl-gcc counts as a
# compiler here; without one, tools/sdl/build_sdl_pie.sh stages the committed
# musl static-PIE cache (third_party/sdl/README.md) and refuses a stale or
# unverified one -- never a glibc binary, per the rule above.
MUSL_CC ?= $(shell command -v musl-gcc 2>/dev/null)
SDL_APP_PIE = obj/sdl_test_app_pie
# GB-184-V RED: the disk.img prerequisite list is parsed at Makefile:2392,
# BEFORE this definition, so GNU make expanded $(SDL_APP_PIE) to empty there
# and a cold `make disk.img` ran the mcopy at :2427 against a file nothing
# built (rc=2; a warm tree hid it).  Re-declare the dependency here, after the
# definition, so the cold path always builds the PIE before the image.
disk.img: $(SDL_APP_PIE)
$(SDL_APP_PIE): tools/sdl/sdl_test_app.c src/include/fb_pixel.h src/include/linux_input.h src/include/display_mode.h tools/sdl/build_sdl_pie.sh
	@mkdir -p obj
	@bash tools/sdl/build_sdl_pie.sh $@ "$(MUSL_CC)"

SDL_TEST_APP_HOST = sdl_test_app_test_host
$(SDL_TEST_APP_HOST): src/host/sdl_test_app_host.c tools/sdl/sdl_test_app.c src/kernel/elf_image.c src/include/fb_pixel.h src/include/linux_input.h src/include/linux_joystick.h src/include/elf_image.h src/include/display_mode.h $(SDL_APP_PIE)
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) src/kernel/elf_image.c src/host/sdl_test_app_host.c -o $@

# F2.2 resolver codecs: src/user/resolv.c compiled with -DHOST_TEST (its
# pure functions land as hb_*) in one command with the test; inet_pton/ntop/
# aton race glibc on the same inputs (see src/host/resolv_test.c).
RESOLV_TEST = resolv_test_host
$(RESOLV_TEST): src/host/resolv_test.c src/user/resolv.c src/user_include/resolv.h
	$(HOST_CC) $(HOST_CFLAGS) src/user/resolv.c src/host/resolv_test.c -o $@

NET_TCP_TEST_HOST = net_tcp_test_host
$(NET_TCP_TEST_HOST): src/host/net_tcp_test.c src/kernel/net.c src/include/net.h
	$(HOST_CC) -O2 -Wall -Wextra -Werror -DNET_HOST_TEST -DHOST_TEST -Isrc/include src/host/net_tcp_test.c -o $@

# F2.3 calendar math: src/libc/src/time_math.c compiled natively (hb_* via
# the obj/host_hb_%.o pattern) and raced against glibc's timegm/gmtime_r on
# a hardcoded case table + normalization cases (src/host/time_math_test.c).
TIME_MATH_TEST = time_math_test_host
$(TIME_MATH_TEST): obj/host_time_math_test.o obj/host_hb_time_math.o
	$(HOST_CC) -o $@ $^

# Console app host tests: both roles (interactive shell handoff + smoke).
CONSOLE_APP_TEST = console_test_host
$(CONSOLE_APP_TEST): obj/host_console_test.o obj/host_compat.o obj/host_user_gui.o obj/host_user_dialog.o obj/host_user_filedialog.o
	$(HOST_CC) -o $@ $^

PONG_TEST_BIN = pong_test_host
$(PONG_TEST_BIN): obj/host_pong_test.o obj/host_user_graphics_graphics.o obj/host_compat.o
	$(HOST_CC) -o $@ $^

# NES emulator core (GB-035): single-TU host golden (nes.c included inline).
NES_TEST = nes_test_host
$(NES_TEST): obj/host_nes_test.o
	$(HOST_CC) -o $@ $^

DIALOG_ARROW_TEST = dialog_arrow_test_host
$(DIALOG_ARROW_TEST): obj/host_dialog_arrow_test.o obj/host_user_dialog.o obj/host_user_filedialog.o obj/host_compat.o
	$(HOST_CC) -o $@ $^

# --- GUI toolkit + new desktop app host tests ---
GUI_TEST = gui_test_host
$(GUI_TEST): obj/host_gui_test.o obj/host_compat.o
	$(HOST_CC) -o $@ $^

# Phase 0: POSIX errno convention — the ho_* mocks + Linux errno must match
# the kernel's negative-errno contract (errno.h uses Linux numbering).
ERRNO_TEST = errno_test_host
$(ERRNO_TEST): obj/host_errno_test.o obj/host_compat.o
	$(HOST_CC) -o $@ $^

# GB-013 (gaming.md §2.2 #1): the ELF parser is compiled from the SAME source the
# kernel links (src/kernel/elf_image.c) and fed generated fixtures
# (tools/linux-abi/gen_test_elf.py -> tests/fixtures/elf/).  The gate that decides
# whether a Linux binary may load is proven on the host, before any QEMU run.
# The fixtures are generated, not committed: .gitignore ignores *.elf repo-wide
# (no accidental ELF blobs in the tree), and regenerating is deterministic.
ELF_FIXTURES = tests/fixtures/elf/.generated
$(ELF_FIXTURES): tools/linux-abi/gen_test_elf.py
	python3 tools/linux-abi/gen_test_elf.py
	@touch $@

# GB-014/GB-015: the compat ABI tables (syscall numbers, errno) are locked against
# goldens measured on a real Linux box (tools/linux-abi/gen_abi_golden.py).
LINUX_ABI_TEST = linux_abi_test_host
$(LINUX_ABI_TEST): obj/host_linux_abi_test.o
	$(HOST_CC) -o $@ $^
obj/host_linux_abi_test.o: src/host/linux_abi_test.c src/include/linux_syscall.h src/include/errno.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -Isrc/include -c $< -o $@

# Gate C6 (Chrome Multi-Layer Security Sandbox): host-portable tests compiling
# the real kernel cred, namespace/chroot, and cBPF seccomp units under -DHOST_TEST.
LINUX_CRED_NS_TEST = linux_cred_ns_test_host
$(LINUX_CRED_NS_TEST): src/host/linux_cred_ns_test.c src/kernel/linux_compat_cred.c src/kernel/linux_compat_ns.c src/include/linux_compat_cred.h src/include/linux_compat_ns.h
	$(HOST_CC) $(HOST_CFLAGS) -DHOST_TEST -Isrc/include src/kernel/linux_compat_cred.c src/kernel/linux_compat_ns.c src/host/linux_cred_ns_test.c -o $@

SECCOMP_BPF_TEST = seccomp_bpf_test_host
$(SECCOMP_BPF_TEST): src/host/seccomp_bpf_test.c src/kernel/linux_compat_seccomp.c src/include/linux_compat_seccomp.h
	$(HOST_CC) $(HOST_CFLAGS) -DHOST_TEST -Isrc/include src/kernel/linux_compat_seccomp.c src/host/seccomp_bpf_test.c -o $@

# ARM64 Linux ABI golden lock (syscalls, arch-divergent O_* constants, 128B stat,
# 16B epoll_event, 4560B ucontext / 528B fpsimd_context) — portable across macOS/Linux.
LINUX_ARM64_ABI_TEST = linux_arm64_abi_test_host
$(LINUX_ARM64_ABI_TEST): obj/host_linux_arm64_abi_test.o
	$(HOST_CC) -o $@ $^
obj/host_linux_arm64_abi_test.o: src/host/linux_arm64_abi_test.c src/include/linux_syscall.h src/include/linux_layout.h src/include/errno.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -Isrc/include -DLINUX_ABI_TARGET_ARM64 -c $< -o $@

# GB-016 (host T4 value differential): the kernel uname shim's VALUES must equal
# real Linux uname() (sysname, machine, NUL-padding).  The existing host probe's
# `uname sysname=Linux` line is real-musl vs real-glibc on the same host — both
# are Linux, so it cannot catch a shim returning the wrong identity.  This runs
# the merged linux_fill_utsname against the host's real uname() byte-for-byte.
UNAME_PARITY = uname_parity_host
$(UNAME_PARITY): obj/host_linux_uname_parity.o obj/host_linux_uname.o
	$(HOST_CC) -o $@ $^
obj/host_linux_uname_parity.o: src/host/linux_uname_parity.c src/include/linux_uname.h src/include/linux_layout.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -Isrc/include -c $< -o $@
obj/host_linux_uname.o: src/kernel/linux_uname.c src/include/linux_uname.h src/include/linux_layout.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -Isrc/include -c $< -o $@

# GB-015/014: struct-layout parity lock + L_* constant lock — asserted against
# the same tests/fixtures/abi goldens (linux_layouts.golden, linux_constants.golden),
# the "silent corruption" class a wrong layout/constant causes.  Kernel headers
# feed it; host-compiled here.
LINUX_LAYOUT_TEST = linux_layout_test_host
$(LINUX_LAYOUT_TEST): obj/host_linux_layout_test.o
	$(HOST_CC) -o $@ $^
obj/host_linux_layout_test.o: src/host/linux_layout_test.c src/include/linux_layout.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -Isrc/include -c $< -o $@

# cp P1 / F2 (docs/cyberpunk.md 7.3): the x86_64 signal frame's FP/XSAVE shape
# (src/include/linux_sigframe.h) against tests/fixtures/abi/linux_sigframe.golden,
# measured from the Linux UAPI headers by tools/linux-abi/gen_sigframe_golden.py,
# plus a sweep of the kernel's frame-placement arithmetic.
LINUX_SIGFRAME_TEST = linux_sigframe_test_host
$(LINUX_SIGFRAME_TEST): obj/host_linux_sigframe_test.o
	$(HOST_CC) -o $@ $^
obj/host_linux_sigframe_test.o: src/host/linux_sigframe_test.c src/include/linux_sigframe.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -Isrc/include -c $< -o $@

LINUX_IA32_ABI_TEST = linux_ia32_abi_test_host
$(LINUX_IA32_ABI_TEST): obj/host_linux_ia32_abi_test.o
	$(HOST_CC) -o $@ $^
obj/host_linux_ia32_abi_test.o: src/host/linux_ia32_abi_test.c src/include/linux_ia32.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -Isrc/include -c $< -o $@

LINUX_ABI_CONSTANTS_TEST = linux_abi_constants_test_host
$(LINUX_ABI_CONSTANTS_TEST): obj/host_linux_abi_constants_test.o
	$(HOST_CC) -o $@ $^
obj/host_linux_abi_constants_test.o: src/host/linux_abi_constants_test.c src/include/linux_syscall.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -Isrc/include -c $< -o $@

ELF_IMAGE_TEST = elf_image_test_host
# .generated is an ORDER-ONLY prerequisite: it orders fixture generation before
# the link but must never appear in $^ (Apple ld hard-errors "file is empty";
# GNU ld silently ignores it — the macOS symptom is a link failure naming
# tests/fixtures/elf/.generated).
$(ELF_IMAGE_TEST): obj/host_elf_image_test.o obj/host_elf_image.o | $(ELF_FIXTURES)
	$(HOST_CC) -o $@ $^
obj/host_elf_image_test.o: src/host/elf_image_test.c src/include/elf_image.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -Isrc/include -c $< -o $@
obj/host_elf_image.o: src/kernel/elf_image.c src/include/elf_image.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -Isrc/include -c $< -o $@

# P1: the thread/TLS tests share their source with the device bins and run
# the same logic on glibc pthreads (-DHOST_TEST), validating the test
# itself (futex-only cases are device-only).
THRD_TEST_HOST = thrd_test_host
$(THRD_TEST_HOST): obj/host_thrd_test.o obj/host_compat.o
	$(HOST_CC) -o $@ $^
TLS_TEST_HOST = tls_test_host
$(TLS_TEST_HOST): obj/host_tls_test.o obj/host_compat.o
	$(HOST_CC) -o $@ $^
# L8 WK-1: clocks/entropy/sched/stack-bounds logic validated on glibc
# (pthread_getattr_np + attr_getstack/setstack are glibc extensions; the
# test defines _GNU_SOURCE itself for the host build).
WK1C_TEST_HOST = wk1c_test_host
$(WK1C_TEST_HOST): obj/host_wk1c_test.o obj/host_compat.o
	$(HOST_CC) -o $@ $^

obj/host_thrd_test.o: src/user/thrd_test.c src/user_include/*.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -pthread -include src/host/host_pthread_compat.h -c $< -o $@
obj/host_tls_test.o: src/user/tls_test.c src/user_include/*.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -pthread -c $< -o $@
obj/host_wk1c_test.o: src/user/wk1c_test.c src/user_include/*.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -pthread -include src/host/host_pthread_compat.h -c $< -o $@

# P4: the AF_UNIX acceptance test also runs its logic on glibc
# (-DHOST_TEST; it includes native headers, not libc.h), and the pure
# SCM_RIGHTS codec gets the nfs_proto-style host suite.
IPC_TEST_HOST = ipc_test_host
$(IPC_TEST_HOST): obj/host_ipc_test.o obj/host_compat.o
	$(HOST_CC) -o $@ $^
obj/host_ipc_test.o: src/user/ipc_test.c
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@

# P8.1: the POSIX torture acceptance runs its logic natively on glibc too
# (-DHOST_TEST; it re-execs itself via /proc/self/exe for the exec/wait
# child mode).
TORTURE_TEST_HOST = torture_test_host
$(TORTURE_TEST_HOST): obj/host_torture_test.o obj/host_compat.o
	$(HOST_CC) -o $@ $^
obj/host_torture_test.o: src/user/torture_test.c src/user_include/*.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -pthread -c $< -o $@

IPC_PROTO_TEST = ipc_proto_test_host
$(IPC_PROTO_TEST): src/host/ipc_proto_test.c src/kernel/ipc_proto.c src/include/ipc_proto.h
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) src/kernel/ipc_proto.c src/host/ipc_proto_test.c -o $@

# Phase 1: HobbyOS sysroot subset compiled for the host (as hb_*) and
# property-tested byte-exact against glibc on literal + randomized inputs.
obj/host_hb_%.o: src/libc/src/%.c src/libc/include/*.h
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@

# icewm.md M2 (lane xlibs-core): inet/netdb, uname vs glibc.
# Wired into host_tests through a prerequisite-only run target.
X11_LIBC_TEST = x11_libc_test_host
$(X11_LIBC_TEST): obj/host_x11_libc_test.o obj/host_hb_inet.o obj/host_hb_utsname.o
	$(HOST_CC) -o $@ $^
x11_libc_test_run: $(X11_LIBC_TEST)
	./$(X11_LIBC_TEST)
host_tests_linux: x11_libc_test_run
.PHONY: x11_libc_test_run

# icewm.md M2 (lane xlibs-ext): math_ext.c (frexp/ldexp/scalbn) bit-exact vs glibc.
X11EXT_LIBC_TEST = x11ext_libc_test_host
$(X11EXT_LIBC_TEST): obj/host_x11ext_libc_test.o obj/host_hb_math_ext.o
	$(HOST_CC) -o $@ $^ -lm
x11ext_libc_test_run: $(X11EXT_LIBC_TEST)
	./$(X11EXT_LIBC_TEST)
host_tests_linux: x11ext_libc_test_run
.PHONY: x11ext_libc_test_run

STRING_TEST = libc_string_test_host
$(STRING_TEST): obj/host_libc_string_test.o obj/host_hb_string.o
	$(HOST_CC) -o $@ $^

CTYPE_TEST = libc_ctype_test_host
$(CTYPE_TEST): obj/host_libc_ctype_test.o obj/host_hb_ctype.o
	$(HOST_CC) -o $@ $^

STDLIB_TEST = libc_stdlib_test_host
$(STDLIB_TEST): obj/host_libc_stdlib_test.o obj/host_hb_stdlib.o
	$(HOST_CC) -o $@ $^

# selfhost W2-2: setjmp/longjmp — the real handlers run on the host (x86-64
# path) via the hb_* renames; every device build links the same object into
# libc.a, so aarch64 coverage comes from the in-OS compile + disassembly.
SETJMP_TEST = libc_setjmp_test_host
$(SETJMP_TEST): obj/host_libc_setjmp_test.o obj/host_hb_setjmp.o
	$(HOST_CC) -o $@ $^

# malloc.c's realloc compiled natively (hb_* names): free-list allocator
# logic is pure, so it runs against a fake heap on the host.
PRINTF_TEST = libc_printf_test_host
$(PRINTF_TEST): obj/host_libc_printf_test.o obj/host_hb_stdio.o
	$(HOST_CC) -o $@ $^

REALLOC_TEST = libc_realloc_test_host
obj/host_malloc_hb.o: src/user/malloc.c src/user_include/malloc.h
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@
$(REALLOC_TEST): obj/host_libc_realloc_test.o obj/host_malloc_hb.o
	$(HOST_CC) -o $@ $^

# getopt_long raced against glibc (hb_ impl from src/libc/src/getopt.c).
GETOPT_TEST = libc_getopt_test_host
$(GETOPT_TEST): obj/host_libc_getopt_test.o obj/host_hb_getopt.o
	$(HOST_CC) -o $@ $^

# GNU regex ported into the sysroot (src/libc/src/regex.c, which includes
# the regcomp/regexec/regex_internal parts): compiled for the host renamed
# to hb_* and raced byte-exact against glibc's regex in the C locale
# (see src/host/libc_regex_test.c).  Needs -Isrc/libc/include so the
# sysroot's regex.h/intprops.h/verify.h win over system copies.
REGEX_TEST = libc_regex_test_host
# glibc-ABI-only: the test links src/host/glibc_regex_layout.c, which asserts the
# layout of glibc's `struct re_registers`.  macOS has no glibc and no such
# struct, so the object does not compile there at all — empty the variable on
# Darwin so the (huge) suite list drops it and the run line skips instead of
# invoking "./".
ifeq ($(shell uname -s),Darwin)
REGEX_TEST :=
endif
obj/host_hb_regex.o: src/libc/src/regex.c src/libc/include/*.h src/libc/src/*.h
	$(HOST_CC) $(HOST_CFLAGS) -Isrc/libc/include -c $< -o $@
obj/host_libc_regex_test.o: src/host/libc_regex_test.c src/user/regex_test_cases.h src/libc/include/*.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -Isrc/libc/include -c $< -o $@
obj/glibc_regex_layout.o: src/host/glibc_regex_layout.c
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@
$(REGEX_TEST): obj/host_libc_regex_test.o obj/host_hb_regex.o obj/glibc_regex_layout.o
	$(HOST_CC) -o $@ $^

# langinfo: the two C-locale facts the GNU ports rely on (CODESET is
# "ANSI_X3.4-1968", MB_CUR_MAX is 1) checked against glibc.
LANGINFO_TEST = libc_langinfo_test_host
obj/host_hb_langinfo.o: src/libc/src/langinfo.c src/libc/include/*.h
	$(HOST_CC) $(HOST_CFLAGS) -Isrc/libc/include -c $< -o $@
obj/host_libc_langinfo_test.o: src/host/libc_langinfo_test.c src/libc/include/*.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -Isrc/libc/include -c $< -o $@
$(LANGINFO_TEST): obj/host_libc_langinfo_test.o obj/host_hb_langinfo.o
	$(HOST_CC) -o $@ $^

# P3.2 gap-fills: the scanner + wide formatter, compiled from the bare-metal
# sources with -DHOST_TEST (colliding symbols are hb_* there) and raced
# byte-for-byte against glibc (src/host/libc_scanf_wprintf_test.c).
SCANFW_PARITY = libc_scanf_wprintf_parity_run
obj/host_hb_stdio_sp.o: src/libc/src/stdio.c src/libc/include/*.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@
obj/host_hb_wchar_sp.o: src/libc/src/wchar.c src/libc/include/*.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@
obj/host_libc_scanf_wprintf_test.o: src/host/libc_scanf_wprintf_test.c
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@
$(SCANFW_PARITY): obj/host_libc_scanf_wprintf_test.o obj/host_hb_stdio_sp.o obj/host_hb_wchar_sp.o
	$(HOST_CC) -o $@ $^

# P3.1 numeric parity: strtod / strtol / strtold and the math front-ends
# compiled from the bare-metal sources with -DHOST_TEST, raced against glibc
# (src/host/libc_num_parity_test.c; the acceptance window is the ulp bound
# documented in src/libc/src/strtod.c).
NUM_PARITY = libc_num_parity_run
obj/host_hb_math_np.o: src/libc/src/math.c src/libc/include/*.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -ffp-contract=off -c $< -o $@
obj/host_hb_strtod_np.o: src/libc/src/strtod.c src/libc/include/*.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@
obj/host_libc_num_parity_test.o: src/host/libc_num_parity_test.c
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@
$(NUM_PARITY): obj/host_libc_num_parity_test.o obj/host_hb_math_np.o obj/host_hb_strtod_np.o
	$(HOST_CC) -o $@ $^ -lm

# P3.2 transcendental host race: the math.c slice (hb_*) against glibc
# over ~1M deterministic values plus live bit-exact special-value checks
# (src/host/math_transcend_test.c).
MATH_TX = math_transcend_parity_run
obj/host_math_transcend_test.o: src/host/math_transcend_test.c
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@
$(MATH_TX): obj/host_math_transcend_test.o obj/host_hb_math_np.o
	$(HOST_CC) -o $@ $^ -lm

# P3.2/P3.3 wide parity: wchar / wctype / strftime / xlocale compiled from
# the bare-metal sources with -DHOST_TEST (colliding symbols are hb_* there)
# and raced against the host libc (src/host/libc_wide_parity_test.c).  The
# `_l` family the oracle used to require is a POSIX-2008 extension that only
# glibc declares in full, so the TU now picks its oracle rung at compile time:
# glibc races the real *_l entry points, everything else races the plain
# C-locale entry point with the token selected via uselocale().
WIDE_PARITY = libc_wide_parity_run
# The same cases and assertions with the portable rung forced, so the code
# path macOS and musl take is gated on the Linux farm too -- and so the two
# rungs can be diffed against one another (they must agree check-for-check).
WIDE_PARITY_PORTABLE = libc_wide_parity_portable_run
obj/host_hb_wchar_wp.o: src/libc/src/wchar.c src/libc/include/*.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@
obj/host_hb_wctype_wp.o: src/libc/src/wctype.c src/libc/include/*.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@
obj/host_hb_strftime_wp.o: src/libc/src/strftime.c src/libc/include/*.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@
obj/host_hb_xlocale_wp.o: src/libc/src/xlocale.c src/libc/include/*.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@
obj/host_libc_wide_parity_test.o: src/host/libc_wide_parity_test.c
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@
obj/host_libc_wide_parity_portable_test.o: src/host/libc_wide_parity_test.c
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -DHB_ORACLE_PORTABLE=1 -c $< -o $@
$(WIDE_PARITY): obj/host_libc_wide_parity_test.o obj/host_hb_wchar_wp.o obj/host_hb_wctype_wp.o obj/host_hb_strftime_wp.o obj/host_hb_xlocale_wp.o
	$(HOST_CC) -o $@ $^
$(WIDE_PARITY_PORTABLE): obj/host_libc_wide_parity_portable_test.o obj/host_hb_wchar_wp.o obj/host_hb_wctype_wp.o obj/host_hb_strftime_wp.o obj/host_hb_xlocale_wp.o
	$(HOST_CC) -o $@ $^

# The ported wc built for the host: ours except getopt_long (hb_* via our
# getopt.h) and error() (host_hb_error.o); everything else resolves to
# glibc.  wc_host is raced byte-for-byte against coreutils in
# src/host/wc_parity.sh.
WC_HOST = obj/wc_host
obj/host_wc.o: src/user/wc.c $(USER_HDRS) src/libc/include/*.h
	$(HOST_CC) $(HOST_CFLAGS) -Isrc/libc/include -c $< -o $@
$(WC_HOST): obj/host_wc.o obj/host_hb_getopt.o obj/host_hb_error.o
	$(HOST_CC) -o $@ $^

# [inos-build-kernel] tar extractor host test: the test TU includes
# src/user/tar.c directly and runs it over glibc with REAL file I/O (no
# compat mocks — the extractor is port-style main(argc, argv)).  Two
# archive sources: a synthetic edge-case archive built in-test (dirs, "./"
# roots, 512/odd sizes, GNU 'L' longname, ustar prefix) and a real
# `tar --format=ustar` archive of tests/fixtures/tar, compared
# byte-for-byte against the source tree.
TAR_TEST = tar_test_run
obj/host_tar_test.o: src/host/tar_test.c src/user/tar.c
	@mkdir -p obj
	$(HOST_CC) -O2 -g -Wall -Wextra -c src/host/tar_test.c -o $@

TAR_FIXTURE_FILES = tests/fixtures/tar/GREET.TXT tests/fixtures/tar/EMPTY.TXT \
                    tests/fixtures/tar/DATA1200.DAT tests/fixtures/tar/MiXeD.TxT \
                    tests/fixtures/tar/SUB/NESTED.TXT tests/fixtures/tar/SUB/DEEPER/LEAF.TXT
obj/tar_fixture.tar: $(TAR_FIXTURE_FILES)
	@mkdir -p obj
	tar --format=ustar -cf $@ -C tests/fixtures/tar .

$(TAR_TEST): obj/host_tar_test.o obj/tar_fixture.tar
	$(HOST_CC) -o obj/tar_test obj/host_tar_test.o
	./obj/tar_test obj/tar_fixture.tar tests/fixtures/tar

WC_PARITY = wc_parity_run
$(WC_PARITY): $(WC_HOST)
	@bash src/host/wc_parity.sh $(WC_HOST)

# Strict byte-exact parity against the original GNU textutils-2.1 wc
# (same lineage as the port). Builds the reference, then compares.
WC_PARITY_STRICT = wc_parity_strict
$(WC_PARITY_STRICT): $(WC_HOST)
	@bash src/host/build_tu21_wc_ref.sh $(OBJ_DIR)/tu21_wc_ref
	@bash src/host/wc_parity.sh $(WC_HOST) $(OBJ_DIR)/tu21_wc_ref

# The ported head built for the host (head_host): ours except getopt_long
# (hb_* via our getopt.h) and error() (host_hb_error.o).  head_host is
# raced byte-for-byte against GNU head in src/host/head_parity.sh.
HEAD_HOST = obj/head_host
obj/host_head.o: src/user/head_gnu.c $(USER_HDRS) src/libc/include/*.h
	$(HOST_CC) $(HOST_CFLAGS) -Isrc/libc/include -c $< -o $@
$(HEAD_HOST): obj/host_head.o obj/host_hb_getopt.o obj/host_hb_error.o
	$(HOST_CC) -o $@ $^

HEAD_PARITY = head_parity_run
$(HEAD_PARITY): $(HEAD_HOST)
	@bash src/host/head_parity.sh $(HEAD_HOST)

# Strict byte-exact parity against textutils-2.1's original head.
HEAD_PARITY_STRICT = head_parity_strict
$(HEAD_PARITY_STRICT): $(HEAD_HOST)
	@bash src/host/build_tu21_head_ref.sh $(OBJ_DIR)/tu21_head_ref
	@bash src/host/head_parity.sh $(HEAD_HOST) $(OBJ_DIR)/tu21_head_ref

# The ported tail built for the host (tail_host): ours except getopt_long
# (hb_* via our getopt.h) and error() (host_hb_error.o).  tail_host is
# raced byte-for-byte against GNU tail in src/host/tail_parity.sh.
TAIL_HOST = obj/tail_host
obj/host_tail.o: src/user/tail_gnu.c $(USER_HDRS) src/libc/include/*.h
	$(HOST_CC) $(HOST_CFLAGS) -Isrc/libc/include -c $< -o $@
$(TAIL_HOST): obj/host_tail.o obj/host_hb_assert.o obj/host_hb_getopt.o obj/host_hb_error.o
	$(HOST_CC) -o $@ $^

TAIL_PARITY = tail_parity_run
$(TAIL_PARITY): $(TAIL_HOST)
	@bash src/host/tail_parity.sh $(TAIL_HOST)

# Strict byte-exact parity against textutils-2.1's original tail
# (extra gnulib surface: argmatch.c + human.c, so its own build recipe).
TAIL_PARITY_STRICT = tail_parity_strict
$(TAIL_PARITY_STRICT): $(TAIL_HOST)
	@bash src/host/build_tu21_tail_ref.sh $(OBJ_DIR)/tu21_tail_ref
	@bash src/host/tail_parity.sh $(TAIL_HOST) $(OBJ_DIR)/tu21_tail_ref

# The ported cut built for the host (cut_host): ours except getopt_long
# (hb_* via our getopt.h) and error() (host_hb_error.o).  cut_host is
# raced byte-for-byte against GNU cut in src/host/cut_parity.sh.
CUT_HOST = obj/cut_host
obj/host_cut.o: src/user/cut_gnu.c $(USER_HDRS) src/libc/include/*.h
	$(HOST_CC) $(HOST_CFLAGS) -Isrc/libc/include -c $< -o $@
obj/host_hb_assert.o: src/host/hb_assert.c
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@
$(CUT_HOST): obj/host_cut.o obj/host_hb_assert.o obj/host_hb_getopt.o obj/host_hb_error.o
	$(HOST_CC) -o $@ $^

CUT_PARITY = cut_parity_run
$(CUT_PARITY): $(CUT_HOST)
	@bash src/host/cut_parity.sh $(CUT_HOST)

# Strict byte-exact parity against textutils-2.1's original cut
# (getstr.c is vendored, so its own reference build recipe).
CUT_PARITY_STRICT = cut_parity_strict
$(CUT_PARITY_STRICT): $(CUT_HOST)
	@bash src/host/build_tu21_cut_ref.sh $(OBJ_DIR)/tu21_cut_ref
	@bash src/host/cut_parity.sh $(CUT_HOST) $(OBJ_DIR)/tu21_cut_ref

# The batch-1 textutils ports follow the identical host pattern: a
# host build racing GNU on the same inputs (loose vs modern GNU, strict
# vs the textutils-2.1 reference this source came from).
define TU21_PARITY_RULES
$(3)_HOST = obj/$(1)_host
obj/host_$(1).o: src/user/$(1)_gnu.c $(USER_HDRS) src/libc/include/*.h
	$(HOST_CC) $(HOST_CFLAGS) -Isrc/libc/include -c $$< -o $$@
$$($(3)_HOST): obj/host_$(1).o obj/host_hb_assert.o obj/host_hb_getopt.o obj/host_hb_error.o
	$(HOST_CC) -o $$@ $$^

$(3)_PARITY = $(1)_parity_run
$$($(3)_PARITY): $$($(3)_HOST)
	@bash src/host/$(1)_parity.sh $$($(3)_HOST)

$(3)_PARITY_STRICT = $(1)_parity_strict
$$($(3)_PARITY_STRICT): $$($(3)_HOST)
	@bash src/host/build_tu21_$(1)_ref.sh $(OBJ_DIR)/tu21_$(1)_ref
	@bash src/host/$(1)_parity.sh $$($(3)_HOST) $(OBJ_DIR)/tu21_$(1)_ref
endef

$(eval $(call TU21_PARITY_RULES,tr,tr,TR))
$(eval $(call TU21_PARITY_RULES,paste,paste,PASTE))
$(eval $(call TU21_PARITY_RULES,fold,fold,FOLD))
$(eval $(call TU21_PARITY_RULES,nl,nl,NL))
$(eval $(call TU21_PARITY_RULES,comm,comm,COMM))
$(eval $(call TU21_PARITY_RULES,tsort,tsort,TSORT))
$(eval $(call TU21_PARITY_RULES,expand,expand,EXPAND))
$(eval $(call TU21_PARITY_RULES,unexpand,unexpand,UNEXPAND))
$(eval $(call TU21_PARITY_RULES,cksum,cksum,CKSUM))
$(eval $(call TU21_PARITY_RULES,md5sum,md5sum,MD5SUM))
$(eval $(call TU21_PARITY_RULES,tac,tac,TAC))

# --- GNU diffutils 2.8.1 (cmp).  Same shape as the textutils family,
# but the reference build comes from the diffutils tarball.  -----------
define DIFFUTILS_PARITY_RULES
$(3)_HOST = obj/$(1)_host
obj/host_$(1).o: src/user/$(1)_gnu.c $(USER_HDRS) src/libc/include/*.h
	$(HOST_CC) $(HOST_CFLAGS) -Isrc/libc/include -c $$< -o $$@
$$($(3)_HOST): obj/host_$(1).o obj/host_hb_assert.o obj/host_hb_getopt.o obj/host_hb_error.o
	$(HOST_CC) -o $$@ $$^

$(3)_PARITY = $(1)_parity_run
$$($(3)_PARITY): $$($(3)_HOST)
	@bash src/host/$(1)_parity.sh $$($(3)_HOST)

$(OBJ_DIR)/diffutils_$(1)_ref:
	@bash src/host/build_diffutils_$(1)_ref.sh $$@

$(3)_PARITY_STRICT = $(1)_parity_strict
$$($(3)_PARITY_STRICT): $$($(3)_HOST) $(OBJ_DIR)/diffutils_$(1)_ref
	@bash src/host/$(1)_parity.sh $$($(3)_HOST) $(OBJ_DIR)/diffutils_$(1)_ref
endef

$(eval $(call DIFFUTILS_PARITY_RULES,cmp,cmp,CMP))

# Header-only sysroot set (stdarg/limits/stdbool/inttypes): compiled with
# -Isrc/libc/include FIRST so the HobbyOS headers (not glibc's) resolve.
HEADERS_TEST = libc_headers_test_host
obj/host_libc_headers_test.o: src/host/libc_headers_test.c src/libc/include/stdarg.h src/libc/include/limits.h src/libc/include/stdbool.h src/libc/include/inttypes.h
	$(HOST_CC) -Isrc/libc/include $(HOST_CFLAGS) -c $< -o $@
$(HEADERS_TEST): obj/host_libc_headers_test.o
	$(HOST_CC) -o $@ $^

# --- F2.4/F2.5 (browser.md §6): C++ runtime + C++-clean sysroot ----------
# cxxrt_test drives the real runtime object (src/libc/src/cxxrt.cpp built
# for the host) through the Itanium entry points a C++ compiler emits.
# Both compile as C++17 with the shipped policy flags.  cxxrt.cpp keeps
# -Isrc/libc/include so its "cxxrt.h" and <stdlib.h> resolve to the
# sysroot exactly as they do on-device; the test TU deliberately omits it
# so <stdio.h>/<sys/wait.h> stay glibc's and cxxrt.h is reached by
# relative include.
# w6-run: obj/host_malloc_hb.o (host build of src/user/malloc.c) rides in the
# link — cxxrt's delete now calls free(ptr) with the RAW pointer, a contract
# defined over the HobbyOS allocator's BLOCK_MAGIC check, not glibc's free.
# (See the test TU's header note; the hb_* wrappers shadow libc's malloc.)
# -fsized-deallocation: the test exercises the sized operator delete[]/delete
# overloads that this libc's cxxrt provides.  GCC enables sized deallocation at
# -std=c++14 and later by itself; clang does NOT for Darwin targets (it keeps
# them off for libc++ ABI reasons), so the same source that compiles on the Linux
# farm fails here with "no matching function for call to 'operator delete[]'".
CXX_TEST_FLAGS = -std=c++17 -fno-exceptions -fno-rtti -fsized-deallocation
CXXRT_TEST = cxxrt_test_host
obj/host_cxxrt_test.o: src/host/cxxrt_test.cpp src/libc/include/cxxrt.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) $(CXX_TEST_FLAGS) -c $< -o $@
obj/host_cxxrt.o: src/libc/src/cxxrt.cpp src/libc/include/cxxrt.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) $(CXX_TEST_FLAGS) -Isrc/libc/include -c $< -o $@
$(CXXRT_TEST): obj/host_cxxrt_test.o obj/host_cxxrt.o obj/host_compat.o obj/host_malloc_hb.o
	$(HOST_CC) -o $@ $^

# cxx_headers_test: every public sysroot header in one C++ TU, compiled
# with the sysroot include path FIRST so the HobbyOS headers are what get
# tested — the F2.5 regression gate (see the test's header comment).
CXX_HEADERS_TEST = cxx_headers_test_host
obj/host_cxx_headers_test.o: src/host/cxx_headers_test.cpp src/libc/include/*.h src/libc/include/sys/*.h $(USER_HDRS)
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) $(CXX_TEST_FLAGS) -Isrc/libc/include -Isrc/include -c $< -o $@
$(CXX_HEADERS_TEST): obj/host_cxx_headers_test.o
	$(HOST_CC) -o $@ $^

# --- l3-rtti (browser.md §6/L6): libc++abi RTTI closure, host --------------
# The host test compiles the SHIPPED vendor RTTI objects natively with the
# same hermetic flags the target class-B build uses (-nostdinc++ + the
# vendored libc++ headers; -frtti for the closure only) and drives them with
# real compiler-emitted dynamic_cast/typeid calls.  The link is closed-world:
# -nostdlib++ + the four objects + the support shim leave no host C++ runtime
# in ldd(), so a call can never fall through to a system implementation.
# The vendor sources are files of the fetched tree, so their prerequisite is
# the guarded pattern rule above (fresh-checkout discipline).
VENDOR_HOST_CXXFLAGS = -O2 -g -std=c++23 -fno-exceptions -frtti -nostdinc++ \
  -I$(LIBCXX_INCLUDE) -I$(LIBCXX_ROOT)/libcxx/src -I$(LIBCXX_ROOT)/libcxx/src/include \
  -I$(LIBCXX_ROOT)/libcxxabi/include \
  -D_LIBCPP_BUILDING_LIBRARY -D_LIBCPP_REMOVE_TRANSITIVE_INCLUDES \
  -DLIBCXX_BUILDING_LIBCXXABI -D_LIBCXXABI_BUILDING_LIBRARY
RTTI_TEST = rtti_test_host
# The link must NOT drag in a host C++ standard library: the four vendored
# objects + the shim ARE the runtime under test, so ldd() has to show libc only.
# clang spells that -nostdlib++; gcc does not know the flag and needs
# -nodefaultlibs plus the C runtime the driver would otherwise add.  Ask the
# compiler instead of assuming: HOST_CC is clang on the macOS dev box and gcc's
# `cc` on linuxci, where the hard-coded flag failed the whole host tier
# ("cc: error: unrecognized command-line option '-nostdlib++'").  Measured on
# linuxci/gcc 15: the fallback links, runs 17/17, ldd = libc only.
HOST_RTTI_HAS_NOSTDLIBPP := $(shell $(HOST_CC) -nostdlib++ -x c++ -E - </dev/null >/dev/null 2>&1 && echo yes)
ifeq ($(HOST_RTTI_HAS_NOSTDLIBPP),yes)
HOST_RTTI_NOSTDCPP := -nostdlib++
HOST_RTTI_TRAILING_LIBS :=
else
HOST_RTTI_NOSTDCPP := -nodefaultlibs
HOST_RTTI_TRAILING_LIBS := -lc -lgcc
endif
# GB-157: the TU includes <typeinfo> from the fetched libc++ tree; without this
# prerequisite a fresh worktree compiles it before any fetch guard can run and
# dies with "'typeinfo' file not found" (the same guard cxx_t.o carries at :1145).
obj/host_rtti_test.o: src/host/rtti_test.cpp $(LIBCXX_INCLUDE)/typeinfo
	@mkdir -p obj
	$(HOST_CC) -Wall -Wextra -g $(VENDOR_HOST_CXXFLAGS) -c $< -o $@
obj/host_rtti_private_typeinfo.o: $(LIBCXX_ROOT)/libcxxabi/src/private_typeinfo.cpp $(LIBCXX_VENDOR)/.fetched-ok
	@mkdir -p obj
	$(HOST_CC) $(VENDOR_HOST_CXXFLAGS) -c $< -o $@
obj/host_rtti_stdlib_typeinfo.o: $(LIBCXX_ROOT)/libcxxabi/src/stdlib_typeinfo.cpp $(LIBCXX_VENDOR)/.fetched-ok
	@mkdir -p obj
	$(HOST_CC) $(VENDOR_HOST_CXXFLAGS) -c $< -o $@
obj/host_rtti_stdlib_exception.o: $(LIBCXX_ROOT)/libcxxabi/src/stdlib_exception.cpp $(LIBCXX_VENDOR)/.fetched-ok
	@mkdir -p obj
	$(HOST_CC) $(VENDOR_HOST_CXXFLAGS) -c $< -o $@
obj/host_rtti_test_support.o: src/host/rtti_test_support.cpp
	@mkdir -p obj
	$(HOST_CC) -Wall -Wextra -g $(VENDOR_HOST_CXXFLAGS) -c $< -o $@
$(RTTI_TEST): obj/host_rtti_test.o obj/host_rtti_private_typeinfo.o obj/host_rtti_stdlib_typeinfo.o obj/host_rtti_stdlib_exception.o obj/host_rtti_test_support.o
	$(HOST_CC) $(HOST_RTTI_NOSTDCPP) -o $@ $^ $(HOST_RTTI_TRAILING_LIBS)

# WM damage bookkeeping: line-level window repair + the base (damage) clip
# (window.c + graphics.c are included into the test's single TU).
WINDOW_DAMAGE_TEST = window_damage_test_host
$(WINDOW_DAMAGE_TEST): obj/host_window_damage_test.o obj/host_compat.o
	$(HOST_CC) -o $@ $^

# Window text capture: the sliding terminal-tail helpers (window.c included
# into the test's single TU, same as window_damage_test).
WINDOW_TEXT_TEST = window_text_test_host
$(WINDOW_TEXT_TEST): obj/host_window_text_test.o obj/host_compat.o
	$(HOST_CC) -o $@ $^

# Both of the above include window.c/graphics.c directly, so their objects
# must rebuild when those sources change (the generic pattern rule cannot
# see inside the includes).
obj/host_window_damage_test.o: src/user/graphics/window.c src/user/graphics/graphics.c
obj/host_window_text_test.o: src/user/graphics/window.c src/user/graphics/graphics.c

# The desktop's chrome diff (desktop_damage()), linked against the real
# desktop.c like desktop_menu_test/desktop_drag_test.
DESKTOP_DAMAGE_TEST = desktop_damage_test_host
$(DESKTOP_DAMAGE_TEST): obj/host_desktop_damage_test.o obj/host_user_desktop.o obj/host_user_graphics_graphics.o obj/host_user_graphics_window.o obj/host_compat.o obj/host_user_dialog.o obj/host_user_filedialog.o
	$(HOST_CC) -o $@ $^

GRAPHICS_LIB_TEST = graphics_lib_test_host
$(GRAPHICS_LIB_TEST): obj/host_graphics_lib_test.o obj/host_compat.o
	$(HOST_CC) -o $@ $^

# rp-w (docs/browser/render-pipeline.md Design 1): wsurf tests share the
# device source (src/user/wsurf_test.c, -DHOST_TEST) and link the wsurf
# object built by the host_user_graphics_% pattern; wsurf.c and the test
# need no host compat (only stdio), so the object pair is self-contained.
WSURF_TEST_HOST = wsurf_test_host
$(WSURF_TEST_HOST): obj/host_wsurf_test.o obj/host_user_graphics_wsurf.o
	$(HOST_CC) -o $@ $^
obj/host_wsurf_test.o: src/user/wsurf_test.c src/user_include/*.h
	@mkdir -p obj
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@

# Each app host test includes its app's .c directly and links the toolkit,
# dialogs and host compatibility layer.
define HOST_APP_TEST_RULE
$(1)_test_host: obj/host_$(1)_test.o obj/host_compat.o obj/host_user_gui.o obj/host_user_dialog.o obj/host_user_filedialog.o
	$$(HOST_CC) -o $$@ $$^
endef

$(foreach app,$(DESKTOP_APP_NAMES),$(eval $(call HOST_APP_TEST_RULE,$(app))))

# SysMon graphical Task Manager host test (pixel renderer + wsurf + compat)
obj/host_sysmon_test.o: src/host/sysmon_test.c src/user/sysmon.c src/include/sysstat.h src/user_include/*.h src/user_include/graphics/*.h $(HOST_TEST_COMMON_DEPS)
	@mkdir -p obj
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) -c $< -o $@

sysmon_test_host: obj/host_sysmon_test.o obj/host_compat.o obj/host_user_graphics_wsurf.o
	$(HOST_CC) -o $@ $^

HOST_APP_TEST_BINS = $(foreach app,$(DESKTOP_APP_NAMES),$(app)_test_host) sysmon_test_host

# --- T4 differential compat-syscall parity (gaming swarm, ABI worker) ---
# src/host/t4_parity.sh races the same probe (src/host/t4_compat_probe.c) as
# a static-musl Linux binary (leg A) vs the HobbyOS host-compat surface (leg
# B, glibc ho_* mocks over our Linux-numbered errno.h), diffing stdout +
# exit status + errno byte-for-byte. The in-QEMU device leg is gated on the
# kernel ELF loader (Coordinator ticket GB-013 [DEEP]); until then the host
# differential is the gate. Needs musl (apt: musl musl-tools); if absent the
# harness skips leg A and reports it, never a fake pass.
T4_COMPAT_PARITY = t4_compat_parity
$(T4_COMPAT_PARITY): src/host/t4_parity.sh src/host/t4_compat_probe.c
	@bash src/host/t4_parity.sh

# GB-083: leg B must be LIVE — flipping a ho_* shim must FAIL the differential.
T4_COMPAT_SELFTEST = t4_compat_selftest
$(T4_COMPAT_SELFTEST): src/host/t4_parity.sh src/host/t4_compat_probe.c
	@bash src/host/t4_parity.sh --self-test

# GB-126: x86 exception stubs must push the right frame shape — EXCEPTION_ERR for
# #CP/#VC/#SX (21/29/30), not EXCEPTION_NO_ERR. Table-driven over the dispatcher,
# so a future exception cannot get the wrong macro in silence. Host-side, no QEMU.
VECTOR_SHAPE_SCAN = vector_shape_scan
$(VECTOR_SHAPE_SCAN): tools/gate/vector_shape_scan.py
	@python3 tools/gate/vector_shape_scan.py

# GB-084: open() must always pass its mode when O_CREAT — the in-suite scan
# FAILs if any two-argument O_CREAT open() is (re)introduced.
OPEN_MODE_SCAN = open_mode_scan
$(OPEN_MODE_SCAN): tools/gate/open_mode_scan.py
	@python3 tools/gate/open_mode_scan.py

# cp/nfsguard: the 32 KiB NFS READ size has been lost to merges more than once.
# The scan FAILs if any known regression (1344-byte clamp, single-frame
# readahead, no FSINFO, 2 KiB reply buffers, no IPv4 reassembly) is back; its
# selftest re-applies each one and must see it FAIL.  The boot-level guard is
# tools/cp/nfs/rsize_guard.sh (docs/cp-nfs.md).
NFS_RSIZE_SCAN = nfs_rsize_scan
$(NFS_RSIZE_SCAN): tools/cp/nfs/rsize_scan.py
	@python3 tools/cp/nfs/rsize_scan.py --selftest
	@python3 tools/cp/nfs/rsize_scan.py

# GB-066: T4 device-leg instrument.  src/user/t4_probe.c is the W0 row-set probe
# (standard C + write(), so the SAME musl-built static ELF is leg A on Linux and
# leg B inside HobbyOS-intel via the real ELF loader + linux dispatch — never a
# host shim).  tools/gate/t4_device.sh is the gate: it asserts the probe's own
# arrival in the guest, diffs rc/errno/out per row, FAILS on a wrong shim, and
# FAILS (never SKIPs) on an absent probe.  The in-guest leg B run is wired to the
# T3 device tier and is gated on GB-014's full linux dispatch (coordinator); the
# instrument itself — probe + gate + self-test proving it can fail — is host-side
# and runs here.
#
# GB-066-V2 (re-gate): the probe must be a static-PIE (ET_DYN).  The v2 loader
# refuses a fixed low-VA ET_EXEC (elf_loader.c:120, "ET_EXEC linked below the
# user window; a -static-pie build is required"), and musl-gcc's default `-static`
# produces exactly that (entry ~0x401cc1 < USER_VA_BASE).  Build with -static-pie
# and ASSERT the result is ET_DYN (readelf -h Type: DYN) so a regression to
# -static fails the build loudly instead of silently shipping a probe the guest
# rejects (the GB-066-V2 RED's clause-1 failure).
# GB-138 (2026-10-30): the W0 corpus is native flat .bin, so no process in a
# T4/T3 wave ever carries PROC_FLAG_LINUX_ABI and the compat table cannot be
# measured.  A W0 HELLO member built as a Linux-ABI static-PIE ELF is the fix:
# same hello source, musl -static-pie, asserted ET_DYN so a flat-only regression
# fails loudly, staged on the image and dispatched through elf_loader_load
# (program_loader.c:865 sets the flag for ELF).  The `[..] abi=0x1` loader line
# then proves the flag at runtime (GB-138 clause 2).
T4_DEVICE_GATE = t4_device_gate
T4_DEVICE_SELFTEST = t4_device_selftest
T4_DEVICE_CHECK = t4_device_check
T4_LEGA_OUT = $(OBJ_DIR)/t4_legA.out
T4_PROBE_ELF = $(OBJ_DIR)/t4_probe.elf
W0_PIE_ELF = $(OBJ_DIR)/w0_hello_pie.elf
$(T4_PROBE_ELF): src/user/t4_probe.c
	@musl-gcc -static-pie -fPIE -O2 -Wall src/user/t4_probe.c -o $(T4_PROBE_ELF)
	@readelf -h $(T4_PROBE_ELF) | grep -q 'Type: *DYN' || ( echo "t4_probe: build is not ET_DYN/static-PIE — the v2 ELF loader rejects it (GB-066-V2)"; readelf -h $(T4_PROBE_ELF) | head -4; exit 1 )
# GB-138 clause 1: the W0 HELLO member also ships as a static-PIE ELF so the W0
# gate can exercise the compat path; build + assert ET_DYN + assert it parses with
# is_pie (elf_parse accepts ET_DYN, no PT_INTERP) via the T1 loader host binary.
$(W0_PIE_ELF): src/user/w0_pie_probe.c
	@musl-gcc -static-pie -fPIE -O2 -Wall src/user/w0_pie_probe.c -o $(W0_PIE_ELF)
	@readelf -h $(W0_PIE_ELF) | grep -q 'Type: *DYN' || ( echo "w0_hello_pie: build is not ET_DYN/static-PIE — the v2 ELF loader rejects it (GB-138)"; readelf -h $(W0_PIE_ELF) | head -4; exit 1 )

# GB-019 compat ioctl(16) dispatch probe — same W0 static-PIE vehicle as W0PIE, but
# this member exercises the ioctl dispatch rows (TIOCGWINSZ/TCGETS/F_GETFL/F_SETFL/
# default -ENOTTY) so GB-019-V7 can grade them from a Linux-ABI proc.
GB019_IOCTL_ELF = $(OBJ_DIR)/gb019_ioctl.elf
$(GB019_IOCTL_ELF): src/user/gb019_ioctl_probe.c
	@musl-gcc -static-pie -fPIE -O2 -Wall src/user/gb019_ioctl_probe.c -o $(GB019_IOCTL_ELF)
	@readelf -h $(GB019_IOCTL_ELF) | grep -q 'Type: *DYN' || ( echo "gb019_ioctl: build is not ET_DYN/static-PIE"; readelf -h $(GB019_IOCTL_ELF) | head -4; exit 1 )

# GB-016: uname(2) compat probe.  Same static-PIE vehicle as GB-019 so the
# process carries PROC_FLAG_LINUX_ABI and its uname arrives as Linux number 63.
GB016_UNAME_ELF = $(OBJ_DIR)/gb016_uname.elf
$(GB016_UNAME_ELF): src/user/gb016_uname_probe.c
	@musl-gcc -static-pie -fPIE -O2 -Wall src/user/gb016_uname_probe.c -o $(GB016_UNAME_ELF)
	@readelf -h $(GB016_UNAME_ELF) | grep -q 'Type: *DYN' || ( echo "gb016_uname: build is not ET_DYN/static-PIE"; readelf -h $(GB016_UNAME_ELF) | head -4; exit 1 )
$(T4_LEGA_OUT): $(T4_PROBE_ELF)
	@./$(T4_PROBE_ELF) > $(T4_LEGA_OUT) && echo "[t4-device] leg A captured -> $(T4_LEGA_OUT)"
$(T4_DEVICE_GATE): tools/gate/t4_device.sh $(T4_LEGA_OUT)
	@T4_LEGA_OUT=$(T4_LEGA_OUT) bash tools/gate/t4_device.sh
$(T4_DEVICE_SELFTEST): tools/gate/t4_device.sh
	@bash tools/gate/t4_device.sh --self-test
# GB-073: a --check that the device probe and host model agree on the row-name
# set the M1 -V DoDs name — FAILs on disagreement or a deleted row (a smaller
# diff is never a pass).  Lightweight (source + leg A only, no guest needed), so
# it runs in host_tests directly.
$(T4_DEVICE_CHECK): tools/gate/t4_device.sh $(T4_LEGA_OUT)
	@T4_LEGA_OUT=$(T4_LEGA_OUT) bash tools/gate/t4_device.sh --check

# GB-070: W0-corpus differential gate.  The M1 sentence names a corpus (hello /
# cat / sh / coreutils-static) that the intel wave's exited-programs set must
# carry; measured, only HELLO.BIN is a W0 member of the boot wave.  t4_w0.sh is
# the gate over that set: asserts every W0 member arrived in the guest, compares
# output to the Linux leg, FAILs (never skips) on absent/broken members.  The
# self-test proves it can report both PASS and FAIL from synthetic logs.
T4_W0_GATE = t4_w0_gate
T4_W0_SELFTEST = t4_w0_selftest
$(T4_W0_GATE): tools/gate/t4_w0.sh
	@bash tools/gate/t4_w0.sh --serial $(T3_LOG)
$(T4_W0_SELFTEST): tools/gate/t4_w0.sh
	@bash tools/gate/t4_w0.sh --self-test

# GB-072: manifest-driven-wave gate.  The boot wave is a hardcoded list, so a
# program staged on disk.img (T4PROBE.BIN) is never dispatched — five -V tickets
# are RED on this single ground.  t4_wave.sh is the gate over that dispatch:
# asserts every manifest-named program produced its arrival/exit line in an
# intel/arm wave serial (proving it ran), FAILs (never skips) when a
# manifest-named file is absent from the image, and leaves the no-manifest
# default covered (same wave, no coverage lost).  Self-test proves PASS+FAIL.
T4_WAVE_GATE = t4_wave_gate
T4_WAVE_SELFTEST = t4_wave_selftest
$(T4_WAVE_GATE): tools/gate/t4_wave.sh
	@bash tools/gate/t4_wave.sh --serial $(T3_LOG) --manifest "$(WAVE_MANIFEST)"
$(T4_WAVE_SELFTEST): tools/gate/t4_wave.sh
	@bash tools/gate/t4_wave.sh --self-test

# GB-138 compat-dispatch gate: build the W0PIE static-PIE ELF member, stage it +
# its W0 manifest onto disk.img via T3_STAGE (NOT the default disk.img recipe, so
# no other tier's image is touched — GB-138-V2 clause 5), boot the $ARCH guest
# once, and assert [ARRIVED] W0PIE.BIN + a loader abi=0x1 line.  A staged member
# no wave dispatches is the SKIP-that-prints-PASS trap GB-138 records.
T4_W0_DISPATCH = t4_w0_dispatch
T4_W0_DISPATCH_SELFTEST = t4_w0_dispatch_selftest
$(T4_W0_DISPATCH): tools/gate/t4_w0_dispatch.sh
	@bash tools/gate/t4_w0_dispatch.sh
# GB-019 gate: dispatch the ioctl(16) probe as a Linux-ABI member and assert the
# five dispatch rows + three negatives from the console (T3_LOG contract).
T4_GB019_IOCTL = t4_gb019_ioctl
T4_GB019_IOCTL_SELFTEST = t4_gb019_ioctl_selftest
$(T4_GB019_IOCTL): tools/gate/t4_gb019_ioctl.sh
	@bash tools/gate/t4_gb019_ioctl.sh
$(T4_GB019_IOCTL_SELFTEST): tools/gate/t4_gb019_ioctl.sh
	@bash tools/gate/t4_gb019_ioctl.sh --self-test

# GB-016: uname(2) from a Linux-ABI process (dispatch, not just the fill).
T4_GB016_UNAME = t4_gb016_uname
T4_GB016_UNAME_SELFTEST = t4_gb016_uname_selftest
$(T4_GB016_UNAME): tools/gate/t4_gb016_uname.sh
	@bash tools/gate/t4_gb016_uname.sh
$(T4_GB016_UNAME_SELFTEST): tools/gate/t4_gb016_uname.sh
	@bash tools/gate/t4_gb016_uname.sh --self-test
# self-test: the gate FAILs (exit 1) when the expected observations are absent —
# proves the gate cannot be painted green by silence.  This runs the GREP logic on
# an empty capture and on a capture naming W0PIE but no abi line.
$(T4_W0_DISPATCH_SELFTEST):
	@tmp=$$(mktemp); echo "=== t4_w0_dispatch self-test ==="; \
	OUT=$$tmp bash -c 'set -u; echo "no members here" > "$$1"; \
	  if grep -ac "\[ARRIVED\] W0PIE.BIN" "$$1" | grep -q "^0$$"; then echo "  OK — no W0PIE arrival detected (gate RED on emptiness)"; else echo "  FAIL — missed an arrival"; fi; \
	  echo "arrived W0PIE.BIN but the loader line carries no PROC_FLAG_LINUX_ABI marker" > "$$1"; \
	  if ! grep -qa "abi=0x1" "$$1"; then echo "  OK — absent abi marker detected (gate RED on no-abi)"; else echo "  FAIL — missed missing abi"; fi' _ $$tmp; \
	rm -f $$tmp

# GB-082 glued-console-line counter (whole-line console atomicity observability).
T4_GLUED_SELFTEST = t4_glued_selftest
$(T4_GLUED_SELFTEST): tools/gate/t4_glued.sh
	@bash tools/gate/t4_glued.sh --self-test

# GB-195 (split of GB-122 clause 5): the resume-copy #PF invariant as a gate that
# can FAIL.  Host-only self-test; the gate itself takes a T3 serial path
# (`bash tools/gate/t3_resume_page.sh <log>`), deliberately NOT wired into
# t3_tier.sh.  The GB-122 mask (src/kernel/process.c) is NOT part of this change.
T3_RESUME_PAGE_SELFTEST = t3_resume_page_selftest
$(T3_RESUME_PAGE_SELFTEST): tools/gate/t3_resume_page.sh
	@bash tools/gate/t3_resume_page.sh --self-test

# GB-140 t3_tier console-contract gate: prove a gate DERIVES the console path from
# the T3_LOG machine line (never greps the captured summary), fails LOUDLY when a
# T3_LOG is absent/unreadable, and that the real tier actually emits it.  The trap
# this blocks: t3_tier writes the guest console to T3_LOG and the summary to
# stdout; grepping stdout reported a RUNNING member as "never arrived" — GB-138-V3
# went RED on a working feature for exactly that (the -V -> GB-140 path).
T4_T3LOG_SELFTEST = t4_t3log_selftest
$(T4_T3LOG_SELFTEST): tools/gate/t4_t3log.sh tools/t3_tier.sh
	@bash tools/gate/t4_t3log.sh --self-test

# GB-086 clause-3 gate: boot the broken-select control (POLLBRK.BIN) and assert
# the >=85ms select-timeout check FAILs (elapsed_ms=0, POLLTST FAILED) with the
# guest halted.  A control that PASSES fails the gate — proves the gate cannot
# be painted green.  Drives the real tier with a POLLBRK-only manifest.
# Usage: make t3_pollbrk [ARCH=arm|intel]
T3_POLLBRK = t3_pollbrk
$(T3_POLLBRK): tools/gate/t3_pollbrk.sh
	@bash tools/gate/t3_pollbrk.sh $(ARCH)

# GB-089 null-entry control gate: boot a single-program WAVE.CFG manifest at
# T3_SMP=1 and assert the GB-087 outcome for the given state.
#   STATE=fixed   (a53f26e; default)  -> the run reaches halted=1, exit 0
#   STATE=unfixed (plain main)        -> the run provokes the null-entry fault
#       (intel 'vector=13', ARM 'EL1'/'ELR=0') and exits non-zero
# The gate detects the tree's actual state, so a mislabeled STATE is refused,
# not trusted (a mislabel that makes the number fall is the GB-066/079 class).
# Usage: make t3_nullentry [ARCH=arm|intel] [STATE=fixed|unfixed]
T3_NULLENTRY = t3_nullentry
$(T3_NULLENTRY): tools/gate/t3_nullentry.sh
	@bash tools/gate/t3_nullentry.sh $(ARCH) $(STATE)

# Wrap host test execution so a hung test fails the build instead of hanging
# it. On macOS without coreutils this falls back to an unwrapped run.
HOST_RUN = @sh -c 'if command -v timeout >/dev/null 2>&1; then exec timeout 40 "$$@"; else exec "$$@"; fi' sh

# GB-006 shared build cache: wrap the compiler in ccache and measure the DoD
# "cold vs cached build time".  cache_test.sh (T1) proves a real Miss->Hit
# transition and emits cold/warm ms.
# ---- GB-006: opt-in read/write build cache for the REAL build ----
# A plain `make` is unchanged (a fresh clone builds with no surprises and the
# cache can never fail a correctness gate).  A worker/farm that wants the build
# cache exports HOBBYOS_USE_CCACHE=1; the C/C++ recipes call `clang`/`clang++`
# by short name, so prepending /usr/lib/ccache on PATH routes them through the
# ccache shim.  CCACHE_BASEDIR is set to the tree so the same tree on two VMs
# hashes identically (that is what makes a seeded cache usable on farm-2/farm-3,
# not just the box that built it).  A cache miss is a normal, correct build.
ifdef HOBBYOS_USE_CCACHE
  CCACHE_DIR ?= $(HOME)/.cache/hobbyos-ccache
  CCACHE_BASEDIR ?= $(CURDIR)
  export CCACHE_DIR CCACHE_BASEDIR
  PATH := /usr/lib/ccache:$(PATH)
  export PATH
  $(info HOBBYOS_USE_CCACHE=1: real build routed through /usr/lib/ccache (CCACHE_DIR=$(CCACHE_DIR) CCACHE_BASEDIR=$(CCACHE_BASEDIR)))
endif
cache_measure:
	@bash tools/cache/measure_build.sh
cache_measure_negative:
	@bash tools/cache/measure_build.sh --negative
cache_setup:
	@bash tools/cache/setup_ccache.sh
cold_vs_cached:
	@bash tools/cache/cold_vs_cached.sh /tmp/hobbyos_cvc.o tools/cache/probe.c clang
test_cache:
	@bash tools/cache/cache_test.sh

# GB-007 differential harness skeleton: build/capture/compare the `hello`
# probe's {stdout, exit, errno} contract.  DoD: "hello diverges / lie detector
# works" — the T1 self-test plants divergences and requires DIVERGE, never a
# false pass.  (The HobbyOS-intel / QEMU target leg reuses the same harness.)
DIFF_RUN = python3 tools/differential/diff_harness_test.py
test_diff_harness:
	$(HOST_RUN) $(DIFF_RUN)

# GB-237: split-aware PR -> card mapping (tools/board/pr_sync.py).  A PR titled
# `GB-146-A` must resolve to the split card, not to the umbrella `GB-146`.
PR_SYNC_TEST = python3 tools/board/pr_sync_test.py
test_pr_sync:
	$(HOST_RUN) $(PR_SYNC_TEST)

# The suite as one list, so a host-portable subset can be derived from it
# without maintaining a second copy (see host_tests_portable).
HOST_TESTS_TARGETS = $(EDITOR_HOST) $(EDITOR_TEST_BIN) test_cache test_diff_harness test_pr_sync $(GAMES_SCAN_TEST) $(GFX_STATS_TEST) $(DESKTOP_MENU_TEST) $(DESKTOP_DRAG_TEST) $(DESKTOP_DAMAGE_TEST) $(DESKTOP_INPUT_TEST) $(DESKTOP_TERM_TEST) $(DESKTOP_PIXEL_TEST) $(X11_LIB_TEST) $(XCALC_TEST) $(ANTFARM_TEST) $(XEYES_TEST) $(XNIBBLER_TEST) $(NANO_TERM_TEST) $(APPS_SUITE_TEST) $(NFS_PROTO_TEST) $(RESOLV_TEST) $(NET_TCP_TEST_HOST) $(TIME_MATH_TEST) $(CONSOLE_APP_TEST) $(PONG_TEST_BIN) $(STARDUST_TEST) $(DIALOG_ARROW_TEST) $(GUI_TEST) $(ERRNO_TEST) $(ELF_IMAGE_TEST) $(LINUX_ABI_TEST) $(LINUX_ARM64_ABI_TEST) $(THRD_TEST_HOST) $(TLS_TEST_HOST) $(WK1C_TEST_HOST) $(IPC_PROTO_TEST) $(IPC_TEST_HOST) $(TORTURE_TEST_HOST) $(WSURF_TEST_HOST) $(GRAPHICS_LIB_TEST) $(WINDOW_DAMAGE_TEST) $(WINDOW_TEXT_TEST) $(STRING_TEST) $(CTYPE_TEST) $(STDLIB_TEST) $(SETJMP_TEST) $(REALLOC_TEST) $(PRINTF_TEST) $(HEADERS_TEST) $(CXXRT_TEST) $(CXX_HEADERS_TEST) $(RTTI_TEST) $(GETOPT_TEST) $(REGEX_TEST) $(LANGINFO_TEST) $(SCANFW_PARITY) $(NUM_PARITY) $(MATH_TX) $(WIDE_PARITY) $(WIDE_PARITY_PORTABLE) $(WC_PARITY) $(HEAD_PARITY) $(TAIL_PARITY) $(CUT_PARITY) $(TR_PARITY) $(PASTE_PARITY) $(FOLD_PARITY) $(NL_PARITY) $(COMM_PARITY) $(TSORT_PARITY) $(EXPAND_PARITY) $(UNEXPAND_PARITY) $(CKSUM_PARITY) $(MD5SUM_PARITY) $(TAC_PARITY) $(CMP_PARITY_STRICT) $(TAR_TEST) $(HOST_APP_TEST_BINS) $(FB_IOCTL_TEST) $(FB_PIXEL_TEST) $(T4_COMPAT_PARITY) $(EVDEV_TEST) $(JOYPAD_TEST) $(CLOCKABI_TEST) $(MEMFD_TEST) $(NES_TEST) $(LINUX_LAYOUT_TEST) $(LINUX_SIGFRAME_TEST) $(LINUX_IA32_ABI_TEST) $(LINUX_INPUT_TEST) $(INPUT_NODE_TEST) $(FB_MMAP_TEST) $(LINUX_ABI_CONSTANTS_TEST) $(LOCKSTEAL_TEST) $(VFS_BIND_TEST) $(M2_CONTRACT_TEST) $(T4_DEVICE_SELFTEST) $(T4_DEVICE_CHECK) $(T4_W0_SELFTEST) $(T4_WAVE_SELFTEST) $(T4_GLUED_SELFTEST) $(T4_COMPAT_SELFTEST) $(OPEN_MODE_SCAN) $(NFS_RSIZE_SCAN) $(VECTOR_SHAPE_SCAN) $(SDL_TEST_APP_HOST) $(UNAME_PARITY) $(AUDIO_STUB_TEST) $(LINUX_SND_PARAMS_TEST) $(SSP_REPORT_TEST) $(KCONSOLE_TEST) $(KCONSOLE_MT_TEST) $(WD_SILENCE_TEST) $(NV_CORE_TEST) $(LINUX_SYSFS_DRM_TEST) $(LINUX_PROC_NET_TEST) $(DRI3_XSHMFENCE_TEST) $(HBRDP_TEST) $(HBRDP_AUDIO_TEST) $(XSESS_SERVICES_TEST) $(LINUX_CRED_NS_TEST) $(SECCOMP_BPF_TEST) $(INOTIFY_TEST) $(EPOLL_ET_TEST)
# H4-kglitch: every step of the recipe runs and a red one is recorded, not
# fatal (tools/host/host_try.sh); the last line lists every failure and exits 1.
# Before, the first red line (the known-red python suite) ended the recipe and
# every test binary after it was built but never run.
HOST_TESTS_FAILS = obj/host_tests.fails.$$PPID
HOST_TRY = @sh tools/host/host_try.sh $(HOST_TESTS_FAILS)
# What CI types is `make host_tests`, and it must mean the tier that can
# actually run here:
#   - on the Linux farm: the whole tier, glibc/coreutils differentials and the
#     musl-built probes included (linux-ci's arm job runs exactly this);
#   - on macOS: the host-portable suite.  The hostbound prerequisites cannot
#     even *build* there (musl-gcc does not exist for the T4 probes, a Mach-O
#     process cannot dlopen an x86_64 ELF DSO, pushfq/popfq are x86-only), so
#     `make host_tests` used to stop at the first of them and the job could
#     never say anything about the tier.  This is the split linux-ci already
#     makes, applied where it is forced -- not a silent skip: the excluded
#     category is enumerated above, with its reason.
# host_tests_linux is the farm tier explicitly (for a Mac with a musl
# toolchain, or to bisect one of the differentials by hand).  The five
# prerequisite-only run targets that used to hang off `host_tests` (ext2,
# x11_libc, x11ext_libc, vdisplay, w4_doom) hang off it too: two of them are
# on the hostbound list, and no target should join the Darwin gate by accident
# because a rule said `host_tests:` instead of `host_tests_linux:`.
ifeq ($(UNAME_S),Darwin)
# The hostbound targets are not RUN here, but the wide set is still BUILT: the
# defect this gate exists to catch is a TU that does not compile on Apple's
# libc (mac-ci 2026-11-23: "call to undeclared function 'strtoll_l'" x20 in
# src/host/libc_wide_parity_test.c, then "fatal error: too many errors
# emitted").  Both rungs are linked -- glibc's *_l oracle and the portable
# uselocale() one -- so a macOS push proves the port compiles; the differential
# verdict stays on the farm, where the reference implementation lives.
host_tests: host_tests_portable $(WIDE_PARITY) $(WIDE_PARITY_PORTABLE)
else
host_tests: host_tests_linux
endif
.PHONY: host_tests

host_tests_linux: $(HOST_TESTS_TARGETS)
	@rm -f $(HOST_TESTS_FAILS)
	$(HOST_TRY) ./$(EDITOR_TEST_BIN)
	$(HOST_TRY) ./$(GAMES_SCAN_TEST)
	$(HOST_TRY) ./$(GFX_STATS_TEST)
	$(HOST_TRY) ./$(DESKTOP_MENU_TEST)
	$(HOST_TRY) ./$(DESKTOP_DRAG_TEST)
	$(HOST_TRY) ./$(DESKTOP_DAMAGE_TEST)
	$(HOST_TRY) ./$(DESKTOP_INPUT_TEST)
	$(HOST_TRY) ./$(DESKTOP_TERM_TEST)
	$(HOST_TRY) ./$(DESKTOP_PIXEL_TEST)
	$(HOST_TRY) ./$(X11_LIB_TEST)
	$(HOST_TRY) ./$(XCALC_TEST)
	$(HOST_TRY) ./$(ANTFARM_TEST)
	$(HOST_TRY) ./$(XEYES_TEST)
	$(HOST_TRY) ./$(XNIBBLER_TEST)
	$(HOST_TRY) ./$(NANO_TERM_TEST)
	$(HOST_TRY) ./$(NFS_PROTO_TEST)
	$(HOST_TRY) ./$(NET_TCP_TEST_HOST)
	$(HOST_TRY) ./$(RESOLV_TEST)
	$(HOST_TRY) ./$(TIME_MATH_TEST)
	$(HOST_TRY) ./$(CONSOLE_APP_TEST)
	$(HOST_TRY) ./$(DIALOG_ARROW_TEST)
	$(HOST_TRY) ./$(PONG_TEST_BIN)
	$(HOST_TRY) ./$(STARDUST_TEST)
	$(HOST_TRY) ./$(KCONSOLE_TEST)
	$(HOST_TRY) ./$(KCONSOLE_MT_TEST)
	$(HOST_TRY) ./$(WD_SILENCE_TEST)
	$(HOST_TRY) ./$(NV_CORE_TEST)
	$(HOST_TRY) ./$(LINUX_SYSFS_DRM_TEST)
	$(HOST_TRY) ./$(LINUX_PROC_NET_TEST)
	$(HOST_TRY) ./$(DRI3_XSHMFENCE_TEST)
	$(HOST_TRY) ./$(HBRDP_TEST)
	$(HOST_TRY) ./$(HBRDP_AUDIO_TEST)
	$(HOST_TRY) ./$(XSESS_SERVICES_TEST)
	$(HOST_TRY) ./$(INOTIFY_TEST)
	$(HOST_TRY) ./$(EPOLL_ET_TEST)
	@echo "[host] self-registering python host tests (GB-064)"
	$(HOST_TRY) -t 1200 python3 tools/t5/run_t5_tests.py
	$(HOST_TRY) ./$(NES_TEST)
	$(HOST_TRY) ./$(GUI_TEST)
	$(HOST_TRY) ./$(ERRNO_TEST)
	$(HOST_TRY) ./$(ELF_IMAGE_TEST)
	$(HOST_TRY) ./$(LINUX_ABI_TEST)
	$(HOST_TRY) ./$(LINUX_ARM64_ABI_TEST)
	$(HOST_TRY) ./$(UNAME_PARITY)
	$(HOST_TRY) ./$(LINUX_LAYOUT_TEST)
	$(HOST_TRY) ./$(LINUX_SIGFRAME_TEST)
	$(HOST_TRY) ./$(LINUX_IA32_ABI_TEST)
	$(HOST_TRY) ./$(LINUX_ABI_CONSTANTS_TEST)
	$(HOST_TRY) ./$(LINUX_CRED_NS_TEST)
	$(HOST_TRY) ./$(SECCOMP_BPF_TEST)
	$(HOST_TRY) ./$(THRD_TEST_HOST)
	$(HOST_TRY) ./$(TLS_TEST_HOST)
	$(HOST_TRY) ./$(WK1C_TEST_HOST)
	$(HOST_TRY) ./$(IPC_PROTO_TEST)
	$(HOST_TRY) ./$(IPC_TEST_HOST)
	$(HOST_TRY) ./$(TORTURE_TEST_HOST)
	$(HOST_TRY) ./$(GRAPHICS_LIB_TEST)
	$(HOST_TRY) ./$(WSURF_TEST_HOST)
	$(HOST_TRY) ./$(FB_IOCTL_TEST)
	$(HOST_TRY) ./$(FB_PIXEL_TEST)
	$(HOST_TRY) ./$(M2_CONTRACT_TEST)
	$(HOST_TRY) ./$(EVDEV_TEST)
	$(HOST_TRY) ./$(JOYPAD_TEST)
	$(HOST_TRY) ./$(CLOCKABI_TEST)
	$(HOST_TRY) ./$(LOCKSTEAL_TEST)
	$(HOST_TRY) ./$(MEMFD_TEST)
	$(HOST_TRY) ./$(VFS_BIND_TEST)
	$(HOST_TRY) ./$(LINUX_INPUT_TEST)
	$(HOST_TRY) ./$(INPUT_NODE_TEST)
	$(HOST_TRY) ./$(AUDIO_STUB_TEST)
	$(HOST_TRY) ./$(LINUX_SND_PARAMS_TEST)
	$(HOST_TRY) ./$(FB_MMAP_TEST)
	$(HOST_TRY) ./$(SDL_TEST_APP_HOST)
	$(HOST_TRY) ./$(WINDOW_DAMAGE_TEST)
	$(HOST_TRY) ./$(WINDOW_TEXT_TEST)
	$(HOST_TRY) ./$(STRING_TEST)
	$(HOST_TRY) ./$(CTYPE_TEST)
	$(HOST_TRY) ./$(STDLIB_TEST)
	$(HOST_TRY) ./$(SETJMP_TEST)
	$(HOST_TRY) ./$(REALLOC_TEST)
	$(HOST_TRY) ./$(PRINTF_TEST)
	$(HOST_TRY) ./$(HEADERS_TEST)
	$(HOST_TRY) ./$(CXXRT_TEST)
	$(HOST_TRY) ./$(CXX_HEADERS_TEST)
	$(HOST_TRY) ./$(RTTI_TEST)
	$(HOST_TRY) ./$(GETOPT_TEST)
ifneq ($(REGEX_TEST),)
	$(HOST_TRY) ./$(REGEX_TEST)
else
	@echo "  SKIP: regex layout (glibc-ABI only; this host has no struct re_registers)"
endif
	$(HOST_TRY) ./$(LANGINFO_TEST)
	$(HOST_TRY) ./$(SCANFW_PARITY)
	$(HOST_TRY) ./$(NUM_PARITY)
	$(HOST_TRY) ./$(MATH_TX)
	$(HOST_TRY) ./$(WIDE_PARITY)
	$(HOST_TRY) ./$(WIDE_PARITY_PORTABLE)
	$(HOST_TRY) ./files_test_host
	$(HOST_TRY) ./calc_test_host
	$(HOST_TRY) ./clock_test_host
	$(HOST_TRY) ./sysmon_test_host
	$(HOST_TRY) ./hex_test_host
	$(HOST_TRY) ./tasks_test_host
	$(HOST_TRY) ./find_test_host
	$(HOST_TRY) ./$(SSP_REPORT_TEST)
	$(HOST_TRY) ./diff_test_host
	$(HOST_TRY) ./notes_test_host
	$(HOST_TRY) ./unit_test_host
	@mkdir -p obj/host_scratch
	$(HOST_TRY) -t 120 -C obj/host_scratch ../../$(APPS_SUITE_TEST)
	@sh tools/host/host_try.sh $(HOST_TESTS_FAILS) --report

# GB-085 concurrency gate: two `make host_tests` at once must both pass
# (per-process scratch dirs), and a shared-path override must FAIL it.
host_concurrency_gate:
	python3 tools/host/host_concurrency_gate.py
host_concurrency_gate_negative:
	python3 tools/host/host_concurrency_gate.py --negative

# --- Architecture Specific Targets ---

run_arm:
	$(MAKE) ARCH=arm run

run_intel:
	$(MAKE) ARCH=intel run

test_arm:
	bash tools/t3_tier.sh arm

test_intel:
	bash tools/t3_tier.sh intel

unit_tests_arm:
	$(MAKE) ARCH=arm MODE=unit_tests run

unit_tests_intel:
	$(MAKE) ARCH=intel MODE=unit_tests run

bigload_intel:
	$(MAKE) ARCH=intel MODE=bigload run

desktop_test_arm:
	ARCH=arm python3 ./run_desktop_test.py

desktop_test_intel:
	ARCH=intel python3 ./run_desktop_test.py

deploy_intel:
	$(MAKE) ARCH=intel disk.img
	@echo "Copying disk image to Proxmox server..."
	scp -C -o StrictHostKeyChecking=no -i ~/.ssh/mac_to_r1 disk.img root@192.168.10.174:/root/disk_205.raw
	@echo "Recreating VM 205 on Proxmox..."
	ssh -o StrictHostKeyChecking=no -i ~/.ssh/mac_to_r1 root@192.168.10.174 '\
		qm stop 205 || true; \
		qm destroy 205 --purge || true; \
		qm create 205 --name HobbyOSIntel --cores 8 --memory 4096 --net0 virtio,bridge=vmbr0 --machine q35; \
		qm importdisk 205 /root/disk_205.raw local-lvm; \
		qm set 205 --bios ovmf --efidisk0 local-lvm:0; \
		qm set 205 --serial0 socket; \
		qm set 205 --cpu host,phys-bits=host; \
		DISK_VOL=$$(grep "unused0:" /etc/pve/qemu-server/205.conf | grep -o "vm-205-disk-[0-9]\+"); \
		sed -i "/unused0:/d" /etc/pve/qemu-server/205.conf; \
		echo "args: -drive file=/dev/pve/$${DISK_VOL},if=none,id=disk0,format=raw -device nvme,drive=disk0,serial=1234,bootindex=1" >> /etc/pve/qemu-server/205.conf; \
		rm -f /root/disk_205.raw; \
		qm start 205'

deploy_run_intel: deploy_intel
	ssh -tt -o StrictHostKeyChecking=no -i ~/.ssh/mac_to_r1 root@192.168.10.174 "qm terminal 205"

# --- C style (see STYLE.md; enforced by tools/cstyle.py) ---
CSTYLE = python3 tools/cstyle.py

format:
	$(CSTYLE) format src

check-format:
	$(CSTYLE) check src

style-diff:
	$(CSTYLE) diff src

style-test:
	python3 tools/test_cstyle.py

# --- Merge gate (GB-005): one command to run the branch/PR gate -----------
# merge_gate.sh aggregates the test tiers (T1 host golden always; heavy QEMU
# T2/T3 tiers enabled via GATE_CI=1 / GATE_T2=1 / GATE_T3=1) into a single
# verdict; merge_gate_test.sh proves the DoD "a dummy branch fails -> passes
# the gate" (T3-verdict fail->pass + optional real T1 run).
merge_gate:
	bash tools/gate/merge_gate.sh

# --- Merge PR guard (GB-106): the production merge path calls the fail-closed
# guard before merging.  `make merge-pr PR=204` = run
# tools/board/merge_pr.sh (guard --merge; refuses to merge a PR whose GREEN graded
# sha is absent or != its current head, unless a written override is recorded and
# posted to the card).
.PHONY: merge-pr
merge-pr: FORCE_ARCH
	bash tools/board/merge_pr.sh $(PR)

merge_gate_ci:
	GATE_CI=1 bash tools/gate/merge_gate.sh

test_merge_gate:
	bash tools/gate/merge_gate_test.sh

# --- Two-arch parity CI (GB-044) ---
# Runs the per-arch check on ARCH=arm AND ARCH=intel, requires both green
# (gaming.md §2.3 parity), and enforces the GB-044 DoD "run window < best"
# via a PARITY_BUDGET_S baseline (fails when the window exceeds it). The
# self-test proves the verdict + budget (make test_parity_ci).
parity_ci:
	bash tools/gate/parity_ci.sh

test_parity_ci:
	bash tools/gate/parity_ci_test.sh

.PHONY: icewm_test
.PHONY: all clean run memtest fileio_test fork_test tests test test_run_raw unit_tests desktop_test desktop_test_build host_tests run_arm run_intel test_arm test_intel unit_tests_arm unit_tests_intel desktop_test_arm desktop_test_intel files_nav_test deploy_intel deploy_run_intel format check-format style-diff style-test merge_gate merge_gate_ci test_merge_gate parity_ci test_parity_ci cache_setup cold_vs_cached test_cache test_diff_harness test_pr_sync bigload_intel t4_compat_parity t4_device_gate t4_device_selftest t4_device_check t4_w0_gate t4_w0_selftest t4_wave_gate t4_wave_selftest t4_glued_selftest t4_compat_selftest open_mode_scan nfs_rsize_scan uname_parity_host t3_pollbrk t3_nullentry t3_resume_page_selftest

# icewm.md §9 (lane apps): virtual-display core host golden test
# (src/kernel/vdisplay.c with the kernel glue compiled out).
VDISPLAY_TEST = vdisplay_test_host
$(VDISPLAY_TEST): src/host/vdisplay_test.c src/kernel/vdisplay.c src/include/vdisplay.h src/include/virtio_input.h
	$(HOST_CC) -Isrc/include $(HOST_CFLAGS) -DVDISP_HOST_TEST src/kernel/vdisplay.c src/host/vdisplay_test.c -o $@
vdisplay_test_run: $(VDISPLAY_TEST)
	./$(VDISPLAY_TEST)
host_tests_linux: vdisplay_test_run
.PHONY: vdisplay_test_run

# GB-160 (parent GB-041): W4 DOOM static-musl port surface.  The deliverable is
# a static-PIE (Type DYN) ELF — the class elf_loader.c:124 accepts — carrying the
# DG_* surface.  The second line is the falsifier: the gate must reject a
# -no-pie ET_EXEC and a dynamic EXEC, or it cannot fail on its own clause.
w4_doom_test:
	python3 tools/sdl/w4/w4_doom_test.py
	python3 tools/sdl/w4/w4_doom_test.py --self-test
host_tests_linux: w4_doom_test
.PHONY: w4_doom_test

# Linux-ABI probe ELFs (docs/linux-abi.md bring-up harness).
#
# One probe = one src/user/linux_probe_<name>.c, built with musl for x86_64 as a
# static-PIE ELF (the only class the v2 loader accepts for the compat track:
# elf_loader.c refuses a fixed-address ET_EXEC below the user window).  Probes
# are ordinary Linux programs -- they include NO HobbyOS header and compile
# unchanged on a Linux box, which is what makes them a differential vehicle.
#
# The list is wildcard-driven on purpose: a lane adds a probe by dropping a file
# in, never by editing this Makefile (the parallel-lane rule: one file set per
# lane, no shared-file edits).  Run one with tools/gate/t3_linux_probe.sh <name>.
LINUX_PROBE_SRCS := $(wildcard src/user/linux_probe_*.c)
LINUX_PROBE_ELFS := $(patsubst src/user/linux_probe_%.c,$(OBJ_DIR)/probe_%.elf,$(LINUX_PROBE_SRCS))
$(OBJ_DIR)/probe_%.elf: src/user/linux_probe_%.c
	@test "$(ARCH)" = intel || { echo "$@: Linux-ABI probes are x86_64-only (ARCH=intel)"; exit 2; }
	musl-gcc -static-pie -fPIE -O1 -g -Wall -Wextra -o $@ $<
	@readelf -h $@ | grep -q 'Type:.*DYN' || { echo "$@: not static-PIE"; exit 1; }
linux_probes: $(LINUX_PROBE_ELFS)
	@echo "linux_probes: $(LINUX_PROBE_ELFS)"
.PHONY: linux_probes

NET_IPV6_TEST_ELF = $(OBJ_DIR)/net_ipv6_test.elf
$(NET_IPV6_TEST_ELF): src/user/net_ipv6_test.c
	@test "$(ARCH)" = intel || { echo "$@: Linux-ABI net_ipv6_test is x86_64-only (ARCH=intel)"; exit 2; }
	musl-gcc -static-pie -fPIE -O1 -g -Wall -Wextra -o $@ $<
	@readelf -h $@ | grep -q 'Type:.*DYN' || { echo "$@: not static-PIE"; exit 1; }

# Doom as an unmodified Linux ELF (docs/doom-linux-elf-plan.md): build the
# icewm disk, stage DOOM.ELF + DOOM1.WAD + /XSTART.TXT onto a COPY of it, boot
# the intel guest, and grade the QMP screendumps.  The binaries are built by
# tools/linux-doom/build-doom10.sh / build-doomgen.sh (host-only, musl
# static-PIE) and copied to obj/doom-linux/; see tools/linux-doom/README.md.
#
#   doom_elf_test       id linuxdoom-1.10 — needs the depth-8 PseudoColor screen
#                       (HB_XDEPTH=8), because 1.10 refuses anything else
#   doom_elf_test_gen   doomgeneric's stock X11 backend — depth 24, no args
DOOM_ELF ?= obj/doom-linux/doom10.elf
DOOM_GEN ?= obj/doom-linux/doomgen.elf
DOOM_WAD ?= obj/doom-linux/DOOM1.WAD
doom_elf_test:
	DOOM_XDEPTH=8 python3 tools/doom_elf/run_doom_elf_test.py \
	    --elf $(DOOM_ELF) --wad $(DOOM_WAD) --start-line /DOOM.ELF
doom_elf_test_gen:
	python3 tools/doom_elf/run_doom_elf_test.py \
	    --elf $(DOOM_GEN) --wad $(DOOM_WAD) --start-line "/DOOM.ELF -iwad /DOOM1.WAD"
.PHONY: doom_elf_test doom_elf_test_gen


# --- host-portable subset ---------------------------------------------------
#
# `make host_tests` is written for the Linux farm: it builds the intel target,
# dlopens x86_64 ELF DSOs into the test process, and races our libc against the
# HOST's glibc/coreutils.  None of that can work on a macOS/arm64 host, and none
# of it is a bug -- so the portable subset excludes those *by category* rather
# than skipping failures one at a time:
#
#   glibc/coreutils parity .... WIDE_PARITY $(WC_PARITY) (no glibc * answers
#                               / no struct re_registers / no GNU coreutils
#                               bytes).  The wide set's ORACLE has a portable
#                               rung now, so the TU compiles and links on any
#                               POSIX host -- but its 1511 assertions are
#                               glibc's C-locale ANSWERS: Apple's C locale is
#                               single-byte 1:1 (MB_CUR_MAX == 1, every byte
#                               decodes; glibc returns EILSEQ for 0x80/C3 A9),
#                               measured on mac-ci 2026-11-25 (mbrtowc/
#                               mbrlen/mbtowc/mblen case 4..7).  A macOS host
#                               still BUILDS both rungs (see the Darwin branch
#                               of `host_tests`); the verdict is the farm's.
#   cross-ABI dlopen .......... xcompat_test_run, x11_libc_test_run (an ELF
#                               DSO cannot be dlopen()ed by a Mach-O process)
#   x86_64-host-only .......... LOCKSTEAL_TEST (pushfq/popfq), T4 probes,
#                               w4_doom (musl cross), diffutils_cmp_ref
#   musl toolchain ............ every T4_* self-test and SDL_TEST_APP_HOST build
#                               static-musl x86_64 probes with musl-gcc, which is
#                               Debian/Ubuntu musl-tools; no Homebrew equivalent
#                               produces a static-PIE the loader accepts
#
# Everything else builds and runs on any POSIX host; that is the set this target
# proves.  Add to HOST_TESTS_HOSTBOUND only with the reason it cannot work.
#
# EDITOR.BIN_host is listed here even though it is an app binary and not a test:
# `host_tests_portable` builds it as an ORDER-ONLY prerequisite (see the target)
# because editor_test_host -- which IS portable -- spawns "./EDITOR.BIN_host"
# from its mock desktop (src/host/compat.c spawn2).  Being on this list keeps it
# out of the run list (the gate's loop runs $^, and the editor binary would just
# sit in its event loop until the 40 s timeout); being order-only keeps it out
# of $^ while still building before the gate runs.  Without that, the test ran
# against a file nothing built -- measured on mac-ci 2026-11-25: "  FAIL
# editor_test_host / [LAUNCH] EDITOR.BIN / execv failed: No such file".
# A target and its payload are one entry.
# %parity% is the whole family by construction: every one of them compares
# HobbyOS's implementation against the HOST's glibc or GNU coreutils bytes
# (head/tail/cut/tr/.../wc, uname, scanf/printf, math transcendentals, the wide
# set).  Off Linux there is nothing on the other side of that comparison.
# Enumerated, not pattern-matched: macOS ships GNU Make 3.81, where $(filter)
# only honours a TRAILING % -- "$(filter %parity%,...)" matches nothing there
# while matching fine under make 4.x on the farm, so a pattern here would mean
# "everything runs" on one host and "nothing does" on the other (measured).
HOST_TESTS_HOSTBOUND = $(SCANFW_PARITY) $(NUM_PARITY) $(MATH_TX) \
                       $(WIDE_PARITY) $(WIDE_PARITY_PORTABLE) \
                       $(WC_PARITY) $(HEAD_PARITY) $(TAIL_PARITY) $(CUT_PARITY) \
                       $(TR_PARITY) $(PASTE_PARITY) $(FOLD_PARITY) $(NL_PARITY) \
                       $(COMM_PARITY) $(TSORT_PARITY) $(EXPAND_PARITY) \
                       $(UNEXPAND_PARITY) $(CKSUM_PARITY) $(MD5SUM_PARITY) \
                       $(TAC_PARITY) $(CMP_PARITY_STRICT) $(T4_COMPAT_PARITY) \
                       $(UNAME_PARITY) $(LOCKSTEAL_TEST) $(REGEX_TEST) \
                       $(LANGINFO_TEST) x11_libc_test_run xcompat_test_run \
                       t4_compat_selftest w4_doom_test \
                       $(EDITOR_HOST) $(RESOLV_TEST) $(TIME_MATH_TEST) \
                       $(LINUX_ABI_TEST) $(IPC_PROTO_TEST) $(TORTURE_TEST_HOST) \
                       $(CTYPE_TEST) $(STDLIB_TEST) $(PRINTF_TEST) \
                       $(CLOCKABI_TEST) $(MEMFD_TEST) \
                       $(T4_DEVICE_SELFTEST) $(T4_DEVICE_CHECK) \
                       $(T4_W0_SELFTEST) $(T4_WAVE_SELFTEST) $(T4_GLUED_SELFTEST) \
                       $(SDL_TEST_APP_HOST)

host_tests_portable: $(filter-out $(HOST_TESTS_HOSTBOUND),$(HOST_TESTS_TARGETS)) | $(EDITOR_HOST)
	@printf '== host-portable suite: %s targets (%s excluded)\n' \
	  "$(words $^)" "$(words $(HOST_TESTS_HOSTBOUND))"
	@fail=0; pass=0; skip=0; \
	if command -v timeout >/dev/null 2>&1; then RUN="timeout 40"; else RUN=""; fi; \
	for t in $^; do \
	  if [ ! -x "$$t" ]; then skip=$$((skip+1)); continue; fi; \
	  if $$RUN ./"$$t" >"$$t.log" 2>&1; then \
	    pass=$$((pass+1)); \
	  else \
	    printf '  FAIL %s\n' "$$t"; sed -n '1,25p' "$$t.log"; fail=$$((fail+1)); \
	  fi; \
	done; \
	printf '== host-portable: %s passed, %s failed, %s non-binary targets\n' \
	  "$$pass" "$$fail" "$$skip"; \
	[ "$$fail" -eq 0 ]

.PHONY: host_tests_portable

# ==== cp/x2 (lane C4-x2, docs/cyberpunk.md §6 P4) -- integrator review ====
# Stage the X client libraries a Wine session needs onto the disk:
#   make ARCH=intel cp-x11-disk [CP_X11_STAGE=<dir>/stage/CP/X11]
# copies tools/cp/x11/build.sh's runtime tree (the C4-x libraries under their
# sonames, libXcomposite and FreeType 2.14.3 included, + share/X11) to
# ::/CP/X11 on disk.img -- the F4 layout of docs/cp-x11.md §2.3.  It is NOT a
# disk.img prerequisite: the default disk is unchanged.  A Wine session puts
# /CP/X11/lib FIRST on LD_LIBRARY_PATH (winex11 dlopens by bare soname, and
# /LIB64 may hold the RimWorld libX11 shim).  A session that mounts NFS at /CP
# (tools/cp/p4/run-p4.sh) sees the export's copy instead of this one.
CP_X11_STAGE ?= $(HOME)/cp/x11-build/stage/CP/X11
.PHONY: cp-x11-disk
cp-x11-disk: disk.img
	@[ -f "$(CP_X11_STAGE)/lib/libX11.so.6" ] || { echo "[cp-x11] no stage at $(CP_X11_STAGE) (bash tools/cp/x11/build.sh all)"; exit 1; }
	-$(MMD) -i disk.img ::/CP >/dev/null 2>&1
	$(MCOPY) -s -o -i disk.img "$(CP_X11_STAGE)" ::/CP/
	@echo "[cp-x11] staged $$(ls "$(CP_X11_STAGE)/lib" | wc -l) libraries at ::/CP/X11/lib"
# ==== end cp/x2 ====
