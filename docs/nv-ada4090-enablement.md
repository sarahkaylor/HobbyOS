# AD102 board enablement: the RTX 4090 (`10de:2684`) on the native `nv` driver

The native AD102 driver in this branch was developed against the **RTX 6000 Ada**
(`10de:26b1`). AD102 is one chip — both boards report `PMC_BOOT_42` chipset
`0x192` — so nothing about the *chip* changes for the 4090. What changes is the
**board**: its PCI Device ID, how much FB it has, how many GPC/TPC are enabled,
and the marketing name. This document audits every one of those assumptions,
and records the boot that proves the 4090 reaches the same driver stages.

Measured on r1, `0000:01:00.0` passed through to VM 300, 2026-11-29.

## 1. Result: one boot, the acceptance rows

Run `ada4090-20261129T090029Z-2`, image sha256
`82fd93591f03473a3c2809a482765f58ba497828beb02269893c36f798595ae9`, VM 300,
`/NVIDIA` boot (MODE=test). Quoted from `serial.ada4090-20261129T090029Z-2.log`:

```
[NV] PCI GPU candidate 0x0000000000020000 dev=0x2684 (GeForce RTX 4090)
[NV] board GeForce RTX 4090: FB_SIZE(0x1183A4)=24564 MiB, table=24564 MiB OK
[NV] MSI armed: vec=0x50 lapic=0 64-bit
[NV] AD102 mapped: BAR0=0x0000000080000000 BAR1=0x0000380800000000 BAR3=0x0000381000000000 chipset=0x0x0000000000000192 VRAM=24564 MiB
[NV] VBIOS loaded: size=613888 img0=0x0x000000000000FC00 imgd=0x0x0000000000024A00 BIT=0x0x00000000000001B0 pmu=0x0x0000000000080DE8->0x0x0000000000095BE8 desc=0x0x000000000002F03C->0x0x0000000000043E3C
[NV] WPR2 layout: nonwpr=0x00000005F0900000 wpr2=0x00000005F0A00000 heap=0x00000005F0B00000 heap_sz=0x000000000AA00000
[NV] FWSEC-FRTS OK: WPR2 LO=0x0x0000000005FF2000 HI=0x0x0000000005FF2E00
[NV] HS fuse engid=0x0x0000000000000001 ucode=3 hdr_fuse_ver=1 pmu@824100=0x0000000000000001 sec2@824140=0x0000000000000001 gsp@824180=0x0000000000000001 fpf@8241C0=0x0000000000000001
[NV] HS signature slot=0 of 2 (fuse=0x0000000000000001)
[NV] GSP RISC-V booted, awaiting GSP_INIT_DONE...
[NV] BAR PDBs: bar1=0x00000005EF0BA000 bar2=0x00000005F0892000 b2blk=0x00000000C05F0891
[NV] FB region 0: base=0x0000000006120000 size=0x00000005E5130000
[NV] INTR tableLen=26 gsp_stall=155 nonstall=9
[NV] RUSD telemetry init_rc=0 poll_rc=0
[NV] PCIe link cap=0x0x0000000000457904 sta=0x0x0000000000001104->0x0x0000000000001104 (Gen4x16) spd_rc=0
[NV] PERF_BOOST ac_rc=0 cmd=0x0x0000000020800AA0 rc=0 pstate=0x0x0000000000000001->0x0x0000000000000001 GPCPLL_COEFF=0x0x0000000000014201->0x0x0000000000014201
[NV] CLK(boost): valid=1 pstate=0x0x0000000000000001 gpc=2625MHz mclk=10501MHz sm=2625MHz busy=0% pwr=0mW/450W temp=24C pcie=Gen4x16 bus_gen=0x0x0000000000333000 thr=0x0x0000000000000001
[NV] GSP-RM READY: NVIDIA GeForce RTX 4090 usable_fb=24145 MiB GPC=11 TPC=64 fw=570.144
[NV BAR] BAR2 ok rd0=0x0x00000000CAFEBABE flt_st=0x0
[NV BAR] BAR1 ok wr=0x1BADB002 rd_b1=0x0x000000001BADB002 rd_pram=0x0x000000001BADB002 flt_st=0x0
[NV M3] chan ready eng=11 tok=0x0x0000000000010001 ce=0x0x000000000000C7B5
[NV M3] Copy Engine DMA Sysmem->VRAM->Sysmem + 64-bit sem PASS (msi_delta=2, latency_us=16)
[NV M4] GR golden ctx ready (bufs=9)
[NV M4] GR chan+0xC997+sem PASS (msi_delta=2, latency_us=157)
```

These are the same stage rows the 6000 Ada reaches: PCI accept → BAR0/BAR1/BAR3
map → VBIOS → WPR2 layout → FWSEC-FRTS → SEC2 `booter_load` → `GSP_INIT_DONE`
→ BAR PDBs → FB regions → INTR table → RUSD telemetry → P0 clocks → `GSP-RM
READY` → BAR1/BAR2 self-tests → CE DMA (M3) → GR channel + semaphore (M4).

Provenance (from the lane harness's `SEC2-RECORD`, which only keeps a log whose
inode, image sha and captured bytes all belong to this run):

```
SEC2-RECORD|tag=ada4090|runid=ada4090-20261129T090029Z-2|vmid=300|lock_wait=0|
img_sha=82fd93591f03473a3c2809a482765f58ba497828beb02269893c36f798595ae9|
img_sha_inplace=82fd9359…|img_inode=64513:5769480|img_inode_end=64513:5769480|
log=…/serial.ada4090-20261129T090029Z-2.log|log_inode=64513:5769483|
serial_inode=64513:5769483|cap_sha=fb749b5ed22abc5e1f2247d83295bdc64afe7e80e4f497df8d96722991b330bc|
cap_bytes=115955|stage5=0|boot_s=226|vm_end=status:_stopped|contaminated=0|fault=none
```

`stage5=0` is the *other* stack's marker (`[NV-SEC2]` SEC2 probe); this driver
has no such row, so the harness waits out its poll window and stops the VM. The
capture therefore ends inside the MODE=test userland wave, after every `[NV]`
row above (see §6 for the unrelated wave wedge it ends on).

Two boots were taken. The first (`…T085016Z-1`, image sha `1650fe09…`) reached
`GSP-RM READY` with the same rows but printed
`FB_SIZE(0x1183A4)=24564 MiB, table expect=24576 MiB … MISMATCH`: the board table
had the 48/24 GB *nominal* value where the register holds the *reportable* total.
The row is what caught it; §2(3) is the fix.

## 2. The audit: what was assumed about the board

| # | Assumption | Where (before) | Board-specific? | Fix |
|---|---|---|---|---|
| 1 | Only `0x26B1` is a GPU | `src/kernel/nv/nv_pci.c:555` `if (dev == NV_DEV_AD102_RTX6000_ADA)` | yes — Device ID is per SKU, the chip is shared | **`src/kernel/nv/nv_pci.c:120`**: `g_ad102_boards[]` table + `nv_board_lookup()` (`:153`); the probe gate accepts any row (`:600`, prints `dev=0x2684`) and names the row it matched |
| 2 | DRM fallback identity is the 6000 Ada | `src/kernel/nv/nv_drm.c:121-125` (`DEFAULT_DEVICE_ID = NV_DEV_AD102_RTX6000_ADA`, GPC 12 / TPC 71) and `:1351-1355` (`default_chip[]="AD102"`, `default_name[]="RTX 6000 Ada"`) | yes — name, GPC/TPC and FB size are board facts | `nv_drm.c:124-131` (chip constant + AD102 *full-chip* maxima only), `:544` `nv_drm_board()` resolves the row from `hw->device_id`, `:558`/`:564`/`:1385` use it, `:1400` copies `sizeof(di->name)` |
| 3 | 48 GB of VRAM | `src/kernel/nv/nv_vram.c:2,385`, `src/kernel/nv/nv_core.h:7`, `src/host/nv_core_test.c:121,132` | yes — 24564 MiB on this card, 49140 MiB on the 6000 Ada | nothing was *functionally* hardcoded (see below); comments de-boarded, and the boot row now cross-checks the register against the table (`nv_pci.c:746-761`) |
| 4 | ZCULL geometry, clocks, VBIOS, GSP fuse selection | `nv_drm.c:162-190`, `nv_gsp.c:1821…`, `nv_vbios.c`, `nv_gsp.c:116-130` | ZCULL and the fuse map are **chip** facts; clocks/VBIOS are runtime reads | every one now cites the register/field it uses, and the fuse blocks are printed per boot (`nv_gsp.c:1142-1170`) |
| 5 | `0x26B1` / `26b1` literals | tree-wide | mixed — board table legitimately holds it | remaining literals: the board table, its docs, and the libdrm fallback (now env-overridable); `src/user/cp/vkenum.c:100` no longer pins the ID |

### 3. VRAM sizing and BAR mapping: what is *not* hardcoded

Checked line by line; the 4090 boot confirms each on real silicon:

- **Total FB is read, not assumed.** `nv_pci.c` reads
  `NV_FB_SIZE_MB_REG = 0x1183A4` and shifts by 20 (`nv_pci.c:735`). On the 4090
  that register reads **24564 MiB** (boot row `FB_SIZE(0x1183A4)=24564 MiB`),
  equal to `nvidia-smi`'s "Total" — 24 GB class, not 48.
- **The VM/PRAMIN layout is derived from it.** `nv_gsp.c` packs WPR2 top-down
  from `fb_size = hw->vram_total`
  (`nonwpr=0x5F090000 wpr2=0x5F0A0000 heap=0x5F0B0000 heap_sz=0xAA00000` sit
  just under 24 GiB), and `meta->fbSize = fb_size`. Nothing assumes 48 GiB.
- **The buddy allocator is seeded from GSP-RM's usable extents.** Boot row:
  `FB region 0: base=0x6120000 size=0x5E5130000` (≈ 24.5 GiB), which becomes
  `usable_fb=24145 MiB` after the reserved carveouts. The 64 GiB span limit
  (`nv_vram.c:73`) covers either board.
- **BAR caps are aperture caps, not VRAM.** BAR0 16 MiB, BAR1 mapped up to
  256 MiB (`NV_BAR1_MAP_CAP_BYTES`, `nv_pci.c:159`), BAR3 up to 32 MiB; the
  probe sizes each BAR from PCI config (`probe_bar`), and the 4090 reports
  `BAR1=0x380800000000` (32 GiB decode), of which the first 256 MiB is mapped and
  `[NV BAR] BAR1 ok` proves the WC window works. Same code path, same caps, on
  both boards.

### 4. Item 4 in detail: quote the register or field each value comes from

- **ZCULL geometry** (`nv_drm.c:162-190`) is **chip**, not board: both boards
  are chipset `0x192` and run the same ZCULL block, so a board split would be a
  bug. Provenance per field is in the comment (AD102 GR ZCULL descriptor as
  nouveau exposes it to NVK: 64-pixel tile align, `0x400` pixels/aliquot,
  `0x800` aliquots/subregion, `0x20` bytes/aliquot, `0xC0`-byte subregion
  header, 16 subregions, `0x1000/0x100` ctxsw). No PCI register or VBIOS field
  feeds these; the check that they are right is NVK's own ZCULL/occlusion
  self-test, not a boot-time register read. Nothing to change for the 4090.
- **Clocks / P-state / power** (`nv_gsp.c:1821`) come from GSP-RM RUSD shared
  data (`NV00DE`), never from the VBIOS: `clkPublicDomainInfos.targetClkMHz[]`,
  `perfCurrentPstate.currentPstate`, `clkThrottleReason.reasonMask`,
  `perfDevUtil.*`, `instPowerUsage`/`avgPowerUsage`. Boot row:
  `gpc=2625MHz mclk=10501MHz sm=2625MHz pstate=0x1 pwr=0mW/450W temp=24C` — the
  **450 W** module limit is the board's own, read at runtime. The power-field
  fallback (module → GPU) is board-neutral by design; a GeForce part also
  reports TBP in the module fields.
- **VBIOS** (`nv_vbios.c`) is read through the PROM window / PRAMIN fallback
  (`NV_PROM_BASE 0x300000`, `NV_PBUS_PCI_ROM_SHADOW 0x088050`), walking PCIR /
  NPDE images and locating the IFR `NVGI`/`RFRD` directory and the FWSEC
  descriptor. Nothing in that walk is board-specific; the 4090's VBIOS gives
  `size=613888 img0=0xFC00 imgd=0x24A00 BIT=0x1B0`, `desc=0x2F03C->0x43E3C`.
- **GSP firmware + fuse selection.** Firmware version is chosen by file
  presence: `vers[] = {"570.144", "535.113.01", ""}` (`nv_gsp.c:2117`), and the
  4090 picked **570.144** (boot row `fw=570.144`). The signature slot comes from
  the blob's hash header plus the FPF ucode-version fuse. Because the header
  declares `engine_id=1` (PMU) while the slot that verifies is the SEC2
  ucode-version block, `run_booter_on_sec2()` now prints **all four** FPF blocks
  per boot (`nv_gsp.c:1142-1170`):

  ```
  [NV] HS fuse engid=0x1 ucode=3 hdr_fuse_ver=1 pmu@824100=0x1 sec2@824140=0x1 gsp@824180=0x1 fpf@8241C0=0x1
  [NV] HS signature slot=0 of 2 (fuse=0x1)
  ```

  (Both rows are verbatim except that `uart_print_hex`'s 16-digit width is
  elided; the full lines are in `docs/nv-ada4090-evidence/boot2-…log`.)

  On this part all four blocks read `1` for ucode 3, so the slot is 0 either
  way; the row makes a future part where they differ visible instead of
  inferring it. The constants in `nv_gsp.c:116-130` carry an explicit warning
  that NVIDIA's `dev_fuse.h` names the blocks differently
  (PMU `0x824100`, SEC2 `0x824140`, GSP `0x824180`, generic FPF `0x8241C0`) and
  that the mapping must not be "cleaned up" without a boot to prove it.

### 5. Remaining `0x26B1` literals

```
src/kernel/nv/nv_priv.h:17    NV_DEV_AD102_RTX6000_ADA = 0x26B1U   (board table row)
src/kernel/nv/nv_pci.c:121    {NV_DEV_AD102_RTX6000_ADA, 49140, 12, 71, "RTX 6000 Ada"}
tools/mesa/nvk/patch_mesa.py  libdrm fallback default (now HB_PCI_DEVICE_ID overridable)
src/user/cp/vkenum.c          comment only (the match is vendor-only now)
```

The libdrm fallback synthesizes a `drmDevice` only when `/sys/class/drm` is
absent, and NVK re-queries chipset/device id through nouveau `GETPARAM`, so it
must not be used to claim a board; `HB_PCI_DEVICE_ID=0x2684` /
`HB_PCI_SUBSYSTEM_ID=…` now override it for a non-6000-Ada board.

## 6. What this does and does not claim

- **Claimed:** the driver accepts `0x2684`, and brings the 4090 through GSP-RM
  to P0 with working BAR apertures, CE DMA and a GR channel. That is driver
  bring-up, quoted above.
- **Not claimed:** any graphics/Vulkan result on the 4090 from this image. No
  renderer is named here because none was exercised, and none should be until
  Mesa's NVK PCI-ID table is built for `0x2684` and a `vkenum`/`vulkaninfo` row
  names the renderer.
- **Unrelated:** the MODE=test userland wave wedges about 20 s after the GPU is
  up, on the file-heavy programs (`[BLKTOK] wait>2s … held_ms=2000+` then
  `[WATCHDOG] console silent for more than 20s`; on this run also
  `[YLOCK-STALL] site=fat_lock` — the documented stall reporter,
  `docs/lock-scope.md:79`). The control boot of the **unmodified** tree — same
  image recipe, driver rejects `0x2684` and never reaches GSP-RM — wedges the
  same way (`docs/nv-ada4090-evidence/control.log`), so it is a wave/filesystem
  defect, not this enablement.

## 7. Reproduce

```sh
# build (warm: ~1 min; PGK deps cold: ~10 min)
make ARCH=intel MODE=test LO_ON_DISK= TOOLS_SKIP=1 -j16 disk.img

# /EXT (ext2, NVMe nsid=2) with the AD102 GSP firmware the driver reads
tools/cp/mkcpdata.sh cpdata.img 1G          # then populate fw/… (see the lane script)

# boot on r1: VM 300 already passes through 01:00; add the second namespace
qm set 300 --args "$(qm config 300 | sed -n 's/^args: //p' \
  | sed 's#-serial file:#-drive file=/root/hobbyos-nv/cpdata.img,format=raw,if=none,id=cpdata -device nvme-ns,drive=cpdata,nsid=2 -serial file:#')"
# …boot, capture serial.log, then restore the original args
```
