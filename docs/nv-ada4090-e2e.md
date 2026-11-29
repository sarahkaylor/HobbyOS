# 4090 end-to-end on `nv/ada-base`: R1–R5 pass, R6 passes (NVK + vkcube), RimWorld names zink/nvk then dies at `rip=0x0`

Card t_57782d60, 2026-11-29, r1 `0000:01:00` (RTX 4090, `10de:2684`) in VM 300.
Every row below is from a boot this card ran; each log's sha256 is stated.

## 1. The merge

`nv/ada-base` (created at `origin/main` `c06b4623`) merged `nv/card-4090-enable`
(`b12e51fc` / `f671b00c` / `bd35a9e1`):

```
091ee064635bf3cbdb46bf7153c96716b76260fb  Merge nv/card-4090-enable into nv/ada-base:
                                          the 4090 is a board row, not a second chip
```

Fast-forward-free merge, no conflicts: the three card commits touch `src/kernel/nv/*`,
`src/host/nv_core_test.c`, `src/user/cp/vkenum.c`, `tools/mesa/nvk/patch_mesa.py`
and `docs/nv-ada4090-*`; the base had not moved since `c06b4623`.

## 2. R1–R5 on the merged image (MODE=test)

Image sha256 `8132bc9a8ea5bb928830d7b5e29f74dd6727f99253aa8ee2064050f9f7e701ba`,
runid `ada-base-20261129T184225Z`, serial log 149,652 B,
sha256 `9248987477b634abee9be844af9c9226e149ae1fb977ac47ac52391c405e7033`,
`vm_end=stopped`, `stray_qemu=0`, one `Mode: TEST` banner, exit of the /EXT
namespace: `[EXT2] mounted /EXT bs=4096 blocks=262144`.

```
[NV] PCI GPU candidate 0x0000000000020000 dev=0x2684 (GeForce RTX 4090)
[NV] board GeForce RTX 4090: FB_SIZE(0x1183A4)=24564 MiB, table=24564 MiB OK
[NV] MSI armed: vec=0x50 lapic=0 64-bit
[NV] AD102 mapped: BAR0=0x0000000080000000 BAR1=0x0000380800000000 BAR3=0x0000381000000000 chipset=0x0x0000000000000192 VRAM=24564 MiB
[NV] GSP-RM READY: NVIDIA GeForce RTX 4090 usable_fb=24145 MiB GPC=11 TPC=64 fw=570.144
[NV M3] chan ready eng=11 tok=0x0x0000000000010001 ce=0x0x000000000000C7B5
[NV M3] Copy Engine DMA Sysmem->VRAM->Sysmem + 64-bit sem PASS (msi_delta=2, latency_us=33)
[NV M4] GR golden ctx ready (bufs=9)
[NV M4] GR chan+0xC997+sem PASS (msi_delta=0, latency_us=141)
```

`msi_delta` on the M4 row is 0 in this boot and 2 in the 09:00Z acceptance boot of
`t_c8690949`; the semaphore half passed in both (the row prints `PASS` only after
the sem value moved), so the difference is interrupt-observation timing, not a
dropped submit. The boot still ends in the documented MODE=test userland wedge
(`[YLOCK-STALL] site=fat_lock`, `[BLKTOK] wait>2s … fat_wr_lock`, `[WATCHDOG]
console silent for more than 20s`) — the same rows the control boot of the
unmodified tree prints.

## 3. R6 — a frame, `renderer=nvk`: PASS

Image sha256 `7d3bdc78381c98993fa2e1e83e4c86613f65fb81c3a0e544caebaed4fb31e35c`
(MODE=desktop DESKTOP=icewm; **no** `Mode: TEST` banner — desktop images print the
driver rows without it), runid `r6-nvk-20261129T201409Z`, log 88,115 B,
sha256 `8663ef37c70ed307adcc2b90fab415ee2cab7765ddb7ad0db4b7142903ed1168`.

Driver rows are present in the same boot (`PCI GPU candidate … dev=0x2684`,
`GSP-RM READY … fw=570.144`) and the DRM nodes exist:

```
[X] [RTX] DEV /dev/dri/renderD128 present
[X] [RTX] DEV /dev/dri/card0 present
```

`vkenum` (the `vulkaninfo --summary` equivalent):

```
[X] [VK] Vulkan Instance Version: 1.4.363
[X] [VK] vkEnumeratePhysicalDevices: 1 device(s) in 92.5 ms
[X] [VK]   VK_KHR_xcb_surface                       : extension revision 6
[X] [VK]       VK_KHR_swapchain                             yes
[X] [VK]     apiVersion         = 1.4.354
[X] [VK]     deviceName         = NVIDIA GeForce RTX 4090 (NVK AD102)
[X] [VK]     driverName         = NVK
[X] [VK]     driverInfo         = Mesa 26.2.6
```

`vkcubex`, windowed 640×480 FIFO:

```
[X] [VK] RESULT frames=26475 wall=12000.2 ms fps=2206.20 | per-frame total median 0.39 p90 0.59 worst(after frame 0) 19.42 ms | swapchain 640x480 4 images FIFO | recreated=0 suboptimal=0
[X] [VK] done rc=0
```

`vkcubex`, fullscreen scanout 1920×1080 IMMEDIATE:

```
[X] [VK] RESULT frames=14329 wall=12000.5 ms fps=1194.04 | per-frame total median 0.69 p90 1.43 worst(after frame 0) 7.00 ms | swapchain 1920x1080 4 images IMMEDIATE | recreated=0 suboptimal=0
[X] [VK] done rc=0
```

Zero `[LCOMPAT] fault`, `FATAL` or `panic` rows in that log.

Artifact: QMP `screendump` of the X session during each run (`r6win-a/b.ppm`,
`r6fs-a/b.ppm`, same run, second boot of the same image sha
`r6art-20261129T202135Z`): the 640×480 client area is exactly the clear colour
`(15,18,28)`, 2,068,882 non-black pixels, 72,327 pixels differ between the two
windowed shots; the fullscreen pair shows the cube at two angles (magenta and
yellow faces), 360,695 pixels differ. `r6win-crop.png` / `r6fs-a.png` are the
converted artifacts.

## 4. R7 — RimWorld: the renderer is named, then the game dies at `rip=0x0`

Image sha256 `b0d7b6da79e0b57b1314f5ebe6f9e144042e369135440a58e4b4687430af9ad4`
(same desktop image plus `MESA_LOADER_DRIVER_OVERRIDE=zink` and the game tree on
`/EXT/RimWorld`; VM 300 has **no NIC**, so the game travelled on the ext2 second
namespace instead of NFS), runid `rw-20261129T203548Z`, serial 2,858 lines.

The game reached the GL device on this driver:

```
Display 0 'HOBBYFB 23"': 1920x1080 (primary device).
Desktop is 1920 x 1080 @ 60 Hz
[HBNVK] async present: images=3 mode=0
Initialize engine version: 2022.3.35f1 (011206c7a712)
Forcing GfxDevice: OpenGL Core
Renderer: zink Vulkan 1.4(NVIDIA GeForce RTX 4090 (NVK AD102) (MESA_NVK))
Vendor:   Mesa
Version:  4.6 (Core Profile) Mesa 26.2.6
```

and then:

```
- Finished resetting the current domain, in  0.001 seconds
Default vsync count 1
requesting resize 1920 x 1080
Using native desktop resolution 1920 x 1080
requesting fullscreen 1920 x 1080 at 0/1 Hz
Desktop is 1920 x 1080 @ 60 Hz
UnloadTime: 8.608000 ms
[SIGDUMP] SIGSEGV code=1 addr=0x0 live=37 created=37 tid=17
[SIGDUMP] rip=0x0 (no module: JIT chunk, stack, or freed mapping) rsp=0x17ffffb318 rbp=0x0 rflags=0x210246 err=0x14 trapno=0xe cr2=0x0
```

and the kernel's row for the same fault:

```
[LCOMPAT] fault sig=11 pid=17 tgid=17 tls=0x108021D740 live_fs=0x0x108021D740
[LCOMPAT] fault-no-handler pid=17 sig=11 ipc=0x0 rsp=0x0x17FFFFB318 vec=14 cr2=0x0x0 live=38 -> default action
[KERNEL] Process 17: /EXT/RimWorld/RimWorldLinux exited unexpectedly or gracefully.
[EXITPC] pid=17 last_user_pc=0x1080045099 code=0x4000000B
```

So: `renderer=zink/nvk` is named by the title itself, the fullscreen window was
created (`[P7] scanout X fullscreen window/size 4194660 125830200`), and the game
then called through a NULL pointer (`rip=0x0`, `cr2=0x0`) from inside
`UnityPlayer.so` after it had already built its GL device. No frame, no fps: the
median-fps half of R7 is **not** claimed.

The full `Player.log` (241 lines, sha256
`57f97e3c9f8368dd1337d96e97f22ab27d38c7f2a6dc2a4e0491911c7cb6937e`) is the artifact.

## 5. R7 — Cyberpunk 2077: not runnable here (blocked, not measured)

- `/srv/nfs/cp-game` on r1 is empty (4.0 KiB); the 62 GB Steam build the plan
  names is not on the host any more, so the game cannot be launched at all.
- VM 300 has no network device (`qm config 300` has no `netN`), and the Wine
  11.0 + vkd3d-proton stage is not built for this base.

No Cyberpunk row exists, and none is inferred from the vendor-driver control runs
(`renderer=nvidia-proprietary-open-guest`) — those are not this ladder.

## 6. Reproduce (build side)

R6's ICD is Mesa 26.2.6 built for the pinned glibc 2.31 class with NVK + the X11
WSI. `tools/mesa/nvk/build.sh` needs three host tools that this card had to build
from source because the image's build host has no LLVM/clang dev packages:

1. LLVM 21.1.8 from `third_party/llvm-21.1.8` (`tools/cp/vk/build.sh llvm`),
2. SPIRV-LLVM-Translator 21.1.0 + SPIRV-Tools against it (Mesa's `mesa_clc`
   cannot be configured without both, and NVK's `nvkcl.spv` step is
   unconditional),
3. clang's static libraries (`-DLLVM_ENABLE_PROJECTS=clang` in the same LLVM
   build tree) for `libclangBasic`/`libclangFrontend`,
4. flex + bison (Mesa wants both whenever any OpenGL/gallium target is on).

Everything C++ must be built against the vendored **libc++** (the LLVM build is
`-stdlib=libc++`); mixing a libstdc++ SPIRV-Tools into the same link fails on
`std::__cxx11` symbols.

The desktop image also needs a host `xkbcomp` (the X server embeds
`US.XKM`); this host had none, so `xkbcomp` 1.4.7 + `libxkbfile` 1.2.0 were built
against the tree's glibc-2.31 X11 dev tree.

Nothing in this section changes the driver: it is the renderer's build, and the
rows above are what it produced.
