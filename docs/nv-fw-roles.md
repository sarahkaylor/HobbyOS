# Firmware roles: one image, two cards, no file name in charge

Status: implemented 2026-11-29 (card t_98cd3414).  Evidence: one boot per card in
`evidence/nv/fwroles-*` — see `evidence/nv/FWROLES-REPORT.md`.

The loader used to name firmware with three literals (`BOOTER.BIN`, `LOADER.BIN`,
`GSPRM.BIN`) and to pick the RM signature section by looking for the substring
`ad10x` in the section names.  Both choices are the 4090's, and both are silent
on a 5090:

* the 5090's set is a different build (bootloader + FMC at 570.144, RM container
  at 580.178.04) and has **no** `booter_load` at all;
* the 580 GB202 container carries ten `.fwsignature_*` sections, including
  `.fwsignature_ad10x`, so the substring match picked `ad10x` on a GB202 boot
  (measured row: `[NV-GSP] meta sig ad10x at …` in a GB202 serial log).

This file records the table that replaced the literals, the names it uses, and
what the containers themselves say about which set is staged.

## 1. The table (`src/kernel/nv_fw.c`, `nv_fw_rows[]`)

| chipset (PMC_BOOT_0) | chip | loader | booter | fmc | rm container | signature section |
|---|---|---|---|---|---|---|
| `0x192` | AD102 (RTX 4090) | `LOADER.BIN` | `BOOTER.BIN` | — | `GSPRM.BIN` | `.fwsignature_ad10x` |
| `0x1B2` | GB202 (RTX 5090) | `GB2LOAD.BIN` | — | `GB2FMC.BIN` | `GB2RM.BIN` | `.fwsignature_gb20x` |

An absent cell is a real absence, not a TODO: linux-firmware ships no
`gb202/gsp/booter_load-*.bin` in any tag this lane has, and Ada's boot chain has
no FSP/FMC stage.

The names are macros in `src/include/nv_fw.h` (`NV_FW_NAME_<chip>_<role>`), and a
role is 8.3 by construction: the image is FAT16 and the kernel's path resolver
does not read long-name entries.  `nv_fw_row_names_83()` asserts it in the unit
tier, and `tools/nv/nvfw-stage.sh` reads the same macros out of the header
(`name_of()`) instead of spelling them again — a rename in the table cannot
leave the image holding files the kernel never opens.

`nv_fw_row_for_chipset()` returns 0 for any chipset without a row, and the
callers print the refusal
(`[NV-FW] row chipset=0x… none (no staged set for this chipset; refusing rather
than opening another card's role names)`).  There is no fallback row on purpose:
a fallback is how one card silently boots another card's firmware.

## 2. What is not in the table

* **The VBIOS.**  There is no `nv_vbios.c`: the probe is `nv_vbios_probe()` in
  `src/kernel/nv_pci.c`, and it reads the card's own PROM aperture
  (`NV_PROM_BASE`), the ROM BAR at config `0x30`, the `NVGI`/IFR header and the
  zero-sum `FF B8 'BIT'` token — no filename is involved, and none can be: the
  bytes live on the card.  So the VBIOS has no role name to stage.
* **Harness-only images.**  `BOOTIMG.BIN`, `BOOT615.BIN`, `BLB.BIN` (the RM boot
  image chosen by `mode` in `nv_fsp_rm_boot`) and `FMCV.BIN`/`FMC615.BIN` (the
  experiment FMC containers of modes 13/63/64/65/66/67) are experiment
  parameters, not chipset policy; they stay mode-driven and are printed as
  overrides in the `files=` row.
* **`booter_unload`.**  It unloads a booter and is not needed to select a set;
  the image may still carry it (`UNLOAD.BIN` in `tools/nv/deploy.sh`).

## 3. The hardcoded names that were replaced

Quoted from the base commit `c6a8c4c7` (`git show c6a8c4c7:<file>`):

| name | where | what it decided |
|---|---|---|
| `BOOTER.BIN` | `src/kernel/nv_gsp.c:1501`, used at `:5743`, `:5749`, `:5765`, `:5768` | which booter_load to load |
| `LOADER.BIN` | `src/kernel/nv_gsp.c:1502`, used at `:5774`, `:5779` | which bootloader to load |
| `GSPRM.BIN` | `src/kernel/nv_gsp.c:1503`, used at `:5792`, `:5794` | which RM container to load |
| `ad10x` substring | `src/kernel/nv_gsp.c:6033-6042` | which signature section the metadata block points at |
| `FMC.BIN` | `src/kernel/nv_fsp_cot.c:841`, `:1977` | the COT rung's and the RM rung's FMC |
| `GSPRM.BIN` | `src/kernel/nv_fsp_cot.c:2006` | the RM rung's container |
| `GSPRM.SIG` | `src/kernel/nv_fsp_cot.c:2015` | a *copy* of the signature section, staged as its own file |
| `BOOTIMG.BIN` / `BOOT615.BIN` / `BLB.BIN` / `FMCV.BIN` / `FMC615.BIN` | `src/kernel/nv_fsp_cot.c:1901-1976` | harness modes (kept as overrides) |
| `BOOTER.BIN` … `UNLOAD.BIN` | `tools/nv/deploy.sh:111-114`, `tools/nv/sec2-boot-lane.sh:120-125` | what the staging scripts wrote into `disk.img` |

After this change `src/kernel/nv_gsp.c` has no firmware literal at all, and
`nv_fsp_cot.c` names a file only for the harness overrides.

## 4. What the containers themselves say (the check that is not a file name)

Measured on the staged files (`tools/nv/nvfw_identity.py`, which walks the same
ELF section table `src/kernel/nv_fw.c` walks):

```
identity role=AD102_RM image=GSPRM.BIN bytes=38061600 sha256=e30231ec0d317021770e16c81ae2c0553f728d0344248827582f78132c9447d4
  kind=elf fwversion=535.113.01
  sigs=.fwsignature_cc_gh100,.fwsignature_gh100,.fwsignature_ad10x,.fwsignature_ga10x
  kernels=kernel_cc_gh100.elf:absent,kernel_gh100.elf:present,kernel_ad10x.elf:absent,kernel_ga10x.elf:present

identity role=GB202_RM image=GB2RM.BIN bytes=75028464 sha256=3b89a63f2e7a0b496113d6e727564e902456fd81017b21d35d3eaba76b24dab2
  kind=elf fwversion=580.178.04
  sigs=.fwsignature_gb20y,.fwsignature_cc_gb20x,.fwsignature_gb20x,.fwsignature_cc_gb10x,.fwsignature_gb10y,.fwsignature_gb10x,.fwsignature_cc_gh100,.fwsignature_gh100,.fwsignature_ad10x,.fwsignature_ga10x
  kernels=kernel_gb20y.elf:present,kernel_cc_gb20x.elf:absent,kernel_gb20x.elf:present,kernel_cc_gb10x.elf:absent,kernel_gb10y.elf:present,kernel_gb10x.elf:present,kernel_cc_gh100.elf:absent,kernel_gh100.elf:present,kernel_ad10x.elf:absent,kernel_ga10x.elf:present
```

Two corrections to the obvious reading:

1. **`kernel_ad10x.elf` does not exist in the AD102 container.**  The 535.113.01
   container is the GA102 build (`/lib/firmware/nvidia/ad102/gsp/gsp-535.113.01.bin`
   is a symlink to `../../ga102/gsp/gsp-535.113.01.bin` on r1) and its payload
   embeds `kernel_ga10x.elf` and `kernel_gh100.elf`.  AD102's RM kernel is the
   `ga10x` one; the `ad10x` name appears only as a `.fwsignature_ad10x` section.
2. **`.fwsignature_ad10x` is present in BOTH containers.**  The section that
   distinguishes the sets is `.fwsignature_gb20x` (and its payload module
   `kernel_gb20x.elf`): the GB202 container has it, the AD102 container does not.
   That is why the check is `row->sig` present *and* `kernel_<engine>.elf`
   present, not "does the file name mention the chip".

The boot path prints its own version of these rows (from the staged bytes, not
from this file):

```
[NV-FW] row chipset=0x1B2 chip=GB202 loader=GB2LOAD.BIN booter=none fmc=GB2FMC.BIN rm=GB2RM.BIN sig=.fwsignature_gb20x (keyed by PMC_BOOT_0 chipset; 8.3 names, one set per chipset)
[NV-FW] rm version=580.178.04 nsig=10 sigs=.fwsignature_gb20y,.fwsignature_cc_gb20x,...,.fwsignature_ga10x
[NV-FW] check chip=GB202 sig=.fwsignature_gb20x present=1 module=kernel_gb20x.elf=present
```

## 5. Staging and booting

```
make ARCH=intel MODE=test LO_ON_DISK= TOOLS_SKIP=1 -j8 disk.img
tools/nv/nvfw-stage.sh disk.img            # both sets, six files, ~113 MB
```

`tools/nv/nvfw-stage.sh` stages, reads every file back out of `disk.img` and
hashes it, then prints each container's identity.  It never "skips a missing
file": a boot with half a set is the failure it exists to prevent.  The firmware
tree defaults to `third_party/nvfw` when the tree has it and to
`/srv/nv5090/work/HobbyOS/third_party/nvfw` otherwise (`--fw-root` overrides).

`tools/nv/sec2-boot-lane.sh` now calls it (with `--ad102-booter "$BOOTER"` so a
pinned candidate still occupies the row's `booter` role) and keeps its
read-back/sha gate on `BOOTER.BIN`.  The 5090 lane pushes the same image to VM
313.

## 6. Adding a chipset

1. Add the row to `nv_fw_rows[]` with 8.3 role names and the `.fwsignature_*`
   section its RM container carries; if the chain has no FMC/booter stage,
   leave the member 0 rather than pointing it at a file.
2. Add `NV_FW_NAME_<chip>_<role>` macros; `nv_fw_row_names_83()` and the unit
   tier will refuse a long name on the next run.
3. Add the sources to `tools/nv/nvfw-stage.sh` and let it print the identity
   rows; check `fwversion` and the `kernel_<engine>.elf=present` word before
   spending a boot.
