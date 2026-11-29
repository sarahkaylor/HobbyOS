# What the ADA driver assumes that GB202 is not — static inventory

Status: **analysis only, zero boots of our image.** Written 2026-11-29.

Scope: every place in this tree's NVIDIA driver (`src/kernel/nv*`, `src/include/nv*`)
where a value, address, name or layout is AD102's (`10de:2684`, chipset `0x192`)
and is wrong, unverified, or inapplicable for GB202 (`10de:2b85`, chipset `0x1B2`,
RTX 5090). This is the map the GB202 enablement cards get cut from: each row is
one assumption, the line that carries it, the AD102 value, the GB202 value if it
has been measured, and the evidence.

No register value in this document is guessed. A cell that says **unknown** means
nobody has read that thing on GB202 and the text says what would settle it.

## Evidence classes and legend

| tag | meaning |
|---|---|
| `[CODE]` | this tree, quoted by `file:line` **as of the commit that adds this document** (`git log -1 -- docs/nv-ada-to-gb202.md`) in the checkout at `/home/nvcard/work/HobbyOS`. The working tree currently carries another lane's uncommitted GB202 firmware-set edits, which shift some of these line numbers — if a `file:line` does not match, `git show <that commit>:<file> \| grep -n` is the reference |
| `[L1]` | `/srv/nv5090/work/gb202/docs/nv-gb202-bringup.md` — the 5090 lane tree (external to this repo), measured on `0000:41:00` / VM 313 and `0000:82:00` / VM 314, 2026-11-24/25. Logs under `evidence/nv/` in that tree; §4.3's row names are quoted in the doc |
| `[L2]` | `docs/nv-vendor-gsp-timeline.md` (in-tree) — vendor 580.178.04 bring-up sampled on the 5090, 2026-11-28 |
| `[L3]` | `docs/nv-r1-host-renderer.md:94` (in-tree) — `nvidia-smi` row for the 5090 |
| `[BYTES]` | firmware files on this host, read today: size, sha256, ELF sections. Paths under **Firmware bytes** below |
| `[UNKNOWN]` | not measured; the "evidence" cell names the measurement that would close it |

**Correction to the card body.** `nv_pci.c:672` does not exist (the file is 547
lines) and there is no `PMC_BOOT_42` anywhere in the tree. The chipset field is
decoded from **`PMC_BOOT_0` (BAR0 + 0x000000), bits 20:28, 9-bit mask** —
`src/kernel/nv.c:116` + `src/kernel/nv_regs.h:29,42`. That decode is *not* one of
the differences (both parts encode it the same way); the differences start at
what the decoded value is used for (§1, R4).

---

## 1. Identity and dispatch

| # | assumption | file:line | AD102 value | GB202 value | evidence |
|---|---|---|---|---|---|
| R1 | chipset = `PMC_BOOT_0[28:20]`, 9 bits | `nv.c:116`, `nv_regs.h:42` | `0x192`, `boot0=0x192000A1` | `0x1B2`, `boot0=0x1B2000A1`, stepping `0xA1` | AD102: `nv_rm.h:125`; GB202: `[L1]` §1 (log `5090-test-20261124-204118.log` l.127). **Transfers.** |
| R2 | chipset → marketing name | `nv.c:62` | `0x192 → "AD102"` | `0x1B2 → "GB202"` already in the table | `[CODE]`. **Transfers.** |
| R3 | GSP is mandatory from Turing | `nv.c:122` (`chipset >= 0x160`) | required | required | `[L1]` §1 (`gsp=required` row). **Transfers.** |
| R4 | which RM signature section the part authenticates | `nv_fw.c:371-382` | `0x192 → "ad10x"` | `0x1B2 → -ENOTSUP` (**wrong**); the part needs `gb20x` | `[CODE]` switch has only `0x192`/`0x172`; GB202: `[BYTES]` `.fwsignature_gb20x` present (index 6 of 12 sections) in `gsp_ga10x-580.178.04.bin` |
| R5 | the signature section is found by the literal `"ad10x"` | `nv_gsp.c:5949-5962` (substring scan), log text `nv_gsp.c:5965` | finds `ad10x` | nothing matches → the code prints `NOT FOUND (authentication will fail)` | `[CODE]`; `[BYTES]` AD102 RM has `ad10x`, GB202 RM does not (§3) |
| R6 | falcon windows: PMU `0x10A000`, GSP `0x110000`, SEC2 `0x840000` | `nv_regs.h:130-132` | real windows (GSP `caps2=0xCA101136`, `ctl=0x10`) | **all three absent**: `0xBADF4100` at 43 falcon offsets + 64 stride points each, two cold boots; FLR does not open them | `[L1]` §4.3.2, §4.3.4 (row `sweep-falcon-20261125T063049Z`, `wedge-falcon-induction-20261125T055149Z`); AD102: `docs/nv-gsp-firmware.md` §6.1 |
| R7 | there is nothing at `0x8F0000` worth a driver's attention | `nv_regs.h:136-149`, `nv_fsp.c`, probe `nv.c:303-345` (called unconditionally at `nv.c:467`, so it also runs on AD102) | **unknown** — no AD102 boot in `evidence/nv` carries a `[NV-PFSP]` row; the only rows on disk are unit-tier logs reading the fake register file (`ver=0 state=not-a-falcon`) | **PFSP**, ver 6, `caps=0x80420100`, `caps2=0xF2101136`, `ctl=0xBADF5620` (`ctl-fenced`), ucode **4.76** from `SCRATCH_GROUP_3(1)=0x44C`; started by the pre-OS chain | `[L1]` §4.3.3, §4.3.7 (`[NV-PFSP]` row quoted there) |
| R8 | GR/pgraph window `0x400000..0x5FFFFF` and its register set | `nv_engine.c:49-55` (`0x400154`, `0x400160`, `0x409604`, `0x409614`, `0x41a614`, `0x41bcb4`) | addressable on AD102 (source: `ga102_gr_*`) | **unknown** — never read on GB202; the read-only sweep was bounded by its own whitelist and did not include `0x400000` | `[CODE]`; `[L1]` §4.3.6 limits |
| R9 | at most 12 GPCs | `nv.h:102` (`NV_ENG_MAX_GPC 12`) | 12 on the full die | **unknown**; if a GB202 topology word reports >12 the probe refuses as `IMPLAUSIBLE` rather than walking | `[CODE]`; the "12 GPC / 72 TPC" full-die figure is `nv_rm_mock.c:64` |
| R10 | the engine classes a channel offers are ga102's | `nv_shim.c:5408-5414` (`ampere_b_gr`, `ampere_compute_b`, `ampere_dma_copy_a/b`, `kepler_inline_m2mf`, `fermi_twod_a`) | `gr/ga102.c`, `ce/ga102.c` order | **unknown** (RM 580.178.04's class list is not in this tree) | `[CODE]` |
| R11 | RM mock identity: chipset `0x192`, rev `0xa1`, 12 GPC / 72 TPC | `nv_rm_mock.c:63-64,239,249` | AD102-300 (RTX 4090) | **unknown**; a GB202 mock needs `0x1B2` and GB202's own GPC/TPC numbers | `[CODE]` |
| R12 | "BAR0 is 16 MiB on every card from NV40 onwards" | `nv_pci.c:46-48` (comment; the map itself is capped at `NV_BAR0_CAP` 64 MiB) | 16 MiB (`0x1000000`) | **64 MiB** (`0x4000000`) | `[L1]` §1. The cap already maps it; the comment and the 16 MiB-derived constants in §4 (R30) are wrong |

---

## 2. Fuses and authentication inputs

| # | assumption | file:line | AD102 value | GB202 value | evidence |
|---|---|---|---|---|---|
| R13 | fused key version for a ucode id lives at `0x8241C0 + (id-1)*4` | `nv_gsp.c:3052,3076-3077` | `0x8241C0..0x1FF` = `13 × 0x1, 0x7F, 0x7FFF, 0x7FFF`; `0x8241E0 = 1` (ucode id 9); `sigvers=0x3` → index 1 | **unknown** — never read on GB202 | AD102: `docs/nv-no-rm-path.md:77` (row 1.8), `tools/nv/no-rm/hs_gate.py:22,34`. GB202: `[UNKNOWN]`, `[L1]` §3.3 says the fuse read itself was not done |
| R14 | the SEC2 ucode-version block is `0x824140` (and the tree reads the GSP block at `0x8241C0` for the booter's check) | not in `src/`; finding recorded in `SWARM-REPORT-WP-A12.md:51-63`; the read the tree performs is `nv_gsp.c:3052` | `0x824140` reads `13 × 0x1, 0x7F, 0x7FFF, 0x7FFF` for ids 1..16 | **unknown** | AD102: `SWARM-REPORT-WP-A12.md` (quotes NVIDIA `dev_fuse.h` `NV_FUSE_OPT_FPF_SEC2_UCODE1_VERSION = 0x00824140` and the `fz1a` row). GB202: `[UNKNOWN]` |
| R15 | `engine_id & 0x400` names the HS-falcon class; SEC2's BROM mask is `1` | `nv_gsp.c:3934` (`0x11119C ← 0x400`), `nv_gsp.c:5001` (`BROM_ENGIDMASK ← 1`); rule stated `docs/nv-pmu-acr-contract.md:167` | GSP/FWSEC `0x400`, SEC2 `1` | **unknown**, and unreachable: no GB202 window accepts the write (R6), and GB202's boot object is an ELF32 `fmc`, not a container with this meta | `[CODE]`, `[L1]` §3.1, §3.3 |
| R16 | `SignatureVersions` / `SignatureCount` come from the VBIOS ucode descriptor | `nv_pci.c:381-389` (descriptor `+0x24`, `+0x27`, `+0x28`) | `engid=1`, `ucode=9`, `sigvers=0x3`, `sigcount=2` | **unknown**; on GB202 the VBIOS chain does not validate at all (`prom[0]=0x0E4C`, PCI ROM image signature is not `0xAA55`), and GB202's boot blobs come from linux-firmware, not the VBIOS FWSEC slot | AD102: `docs/nv-vbios-map.md:251`, `[L1]` §4 table row "VBIOS read / FWSEC ucode location" |
| R17 | the boot-app version written to `FALCON_OS` is `0` | `nv_gsp_glue.h:140` (`NV_GSP_GB202_BOOT_APP_VERSION 0u`) | `0` | `0` — the vendor's own value for the 580.178.04 GB202 image | `[CODE]`, `nv_gsp_glue_test.c:565`. **The one place the tree already carries a GB202 value.** |

---

## 3. Firmware set

### Measured inventory (read today, `[BYTES]`)

Paths: `F1=/srv/nv5090/work/gb202/fw/nvfw`, `F2=/srv/nv5090/work/HobbyOS/third_party/nvfw`.

| file | bytes | sha256 (first 16) | shape |
|---|---|---|---|
| `F1/gb202/gsp/bootloader-570.144.bin` | 200,812 | `d40b48e431d1707d` | HS container, magic `0xDE10`, `bin_size=0x31100`, `data_off=0x6C`, `data_size=0x31000` |
| `F1/gb202/gsp/fmc-570.144.bin` | 199,820 | `cb59a35c1d4bd127` | **signed ELF32**, sections `hash`/`signature`/`publickey`/`image` (`0x30A48`) |
| `F2/gb202/gsp/gsp_ga10x-580.178.04.bin` | 75,028,464 | `3b89a63f2e7a0b49` | ELF64 REL, RISC-V; `.fwimage` off `0x40` size `0x4783000`; `.fwversion` at `0x4783064`; 10 `.fwsignature_*` |
| `F1/ad102/gsp/booter_load-535.113.01.bin` | 55,928 | `7d4ef3258da016f5` | HS container (`data_off=0x378`) |
| `F1/ad102/gsp/bootloader-535.113.01.bin` | 32,876 | `044d3a21eff73eb1` | HS container |
| `F1/ad102/gsp/gsp-535.113.01.bin` | 38,061,600 | `e30231ec0d317021` | ELF64 REL RISC-V, 4 signature sections |
| `F1/ad102/gsp570/{booter_load,bootloader,scrubber}-570.144.bin` | 57,720 / 36,972 / 8,312 | `8b293e19…` / `65ab2e6b…` / `c397358e…` | AD102's 570.144 set — still `booter_load`-shaped |

Signature sections, in file order:

```
AD102/535 (gsp-535.113.01.bin): .fwsignature_cc_gh100 .fwsignature_gh100
                                .fwsignature_ad10x .fwsignature_ga10x
GB202/580 (gsp_ga10x-580.178.04.bin): .fwsignature_gb20y .fwsignature_cc_gb20x
    .fwsignature_gb20x .fwsignature_cc_gb10x .fwsignature_gb10y .fwsignature_gb10x
    .fwsignature_cc_gh100 .fwsignature_gh100 .fwsignature_ad10x .fwsignature_ga10x
```

### Rows

| # | assumption | file:line | AD102 value | GB202 value | evidence |
|---|---|---|---|---|---|
| R18 | three roles: `BOOTER.BIN`=`booter_load`, `LOADER.BIN`=`bootloader`, `GSPRM.BIN`=RM | `nv_gsp.c:1493-1503`, staging `tools/nv/deploy.sh:111-114` | 3 blobs + `booter_unload` | **2 blobs, different objects**: `bootloader` + `fmc` (signed ELF32); no `booter_load`, no `booter_unload`, no `scrubber` under `nvidia/gb202` | `[BYTES]`; `[L1]` §3.1. Measured on the card: `fmc` staged as `BOOTER.BIN` → `parse FAILED` (`[L1]` §3, log `5090-test-fwgb202-20261124-200514.log`) |
| R19 | the set is version `535.113.01` | `docs/nv-gsp-firmware.md` §2, `tools/nv/deploy.sh` | 535.113.01 (AD102 booter + GA102 RM) | boot chain **570.144** (linux-firmware), RM **580.178.04** (driver package) | `[L1]` §3.1-§3.2; `[BYTES]` |
| R20 | a firmware blob above 64 MiB is not a firmware blob | `nv_fw.c:820` (`0x4000000`) | RM is 38,061,600 B — fits | **75,028,464 B → refused `rc=-22` before parse** | `[L1]` §3.4 (log `5090-test-fwgb202-20261124-200904.log`). Still the value in this tree |
| R21 | at most 8 signature sections are recorded | `nv_fw.h:143` (`NV_FW_SIG_MAX 8`) | 6 sections | **12** → reported as `sigs=8`; `gb20x` is index 2 (inside), `ad10x`/`ga10x` fall off the end | `[L1]` §3.4; `[BYTES]` section list above |
| R22 | the RM must carry this part's signature | `nv_fw.c:378`, `nv_gsp.c:5949` | `.fwsignature_ad10x` | **`.fwsignature_gb20x`** (plus `cc_gb20x`, `gb20y`) | `[BYTES]`; `[L1]` §3.2-§3.3 (an AD102-signed image "has nothing this part can accept" — labelled inference there, and the section list is the measurement behind it) |
| R23 | the RM container's per-chip build is the AD10x one | implicit in R4/R22 | `ad10x` | **`gb20x`** signature section is the measured equivalent of "the RM must carry `kernel_gb20x`". The literal string `kernel_gb20x` was **not** found in any file on this host | `[BYTES]`; `[UNKNOWN]` for the literal build-name |

---

## 4. MMU / PTE, VRAM layout, BARs, instance memory

| # | assumption | file:line | AD102 value | GB202 value | evidence |
|---|---|---|---|---|---|
| R24 | the booter's page tree is radix3: 4 KiB pages, 512 entries/level, and an entry is a **plain 64-bit bus address** (no valid bit, no kind) | `nv_fw.h:298-299`, `nv_fw.c:674-724` (PTE write at `:710` is `image_bus + i*4096`) | 4 KiB / 512 / 3 levels | **unknown** — the tree parses the 75 MB GB202 RM and builds its radix3 successfully (`[L1]` §4), but no engine ever walked it, so the PTE encoding is unverified on GB202 | `[CODE]`, `[L1]` §4 ("radix3 tree built" but nothing observable) |
| R25 | RPC block: 129 PTEs, cmdq at `+0x1000`, statq at `+0x41000`, 4 KiB slots, block `0x81000` | `nv_rpc.h:38-54` | derived from the AD102/535 queue | **unknown** for RM 580.178.04 on GB202 | `[CODE]`; `[UNKNOWN]` — settle by diffing the vendor's queue setup on the 5090 (the same method as `[L2]`) |
| R26 | BAR1 offset == VRAM offset (1:1 aperture) | `nv_vram.c:49-57` (maps `bar1_base + vram_off`) | inferred; exercised at `0x5FE2F8000` (~24 GiB) | 32 GiB aperture, VRAM 32607 MiB = **31.843 GiB** → fits; host patterns at `0x5FE2F8000` were written and read back on GB202 | `[L1]` §1 (BAR1), §3.3 (`0x2000/0x2000` words of the host's `0xA5A5A5A5`); `[L3]`. Above ~24 GiB: `[UNKNOWN]` |
| R27 | map a 1 GiB BAR1 window at boot | `nv_pci.c:45` (`NV_BAR1_WINDOW`) | 32 GiB aperture | 32 GiB aperture | `[L1]` §1. **Transfers** (`nv_vram_open` re-ioremaps at `base+off`; the 1 GiB figure is only the bootstrap map) |
| R28 | usable FB is `0x5FF400000` = 24,564 MiB | `nv_gsp.c:1500` (`NV_AD102_FB_SIZE`), `:5882` | 24,564 MiB | **32607 MiB total** measured; **usable FB unknown** | AD102: the constant's own comment ("nvidia-smi total 24564 MiB"); GB202: `[L3]`. The constant would lay a 24.5 GiB card's WPR onto a 31.8 GiB one |
| R29 | `wpr_start = fb_size − 0x6D00000` | `nv_gsp.c:5884` | `0x6D00000` = 109 MiB = 93 MiB span + 16 MiB PRAMIN | **unknown**; the 16 MiB term is BAR0-sized and GB202's BAR0 is 64 MiB | `[CODE]` (the 93 MiB span is `nv_fw.h:333-346`'s tiling); R12 |
| R30 | the top-of-VRAM reserve is 16 MiB, "the size of BAR0's own window" | `nv_fw.h:333,372` (`NV_WPR_PRAMIN_RESERVE`) | 16 MiB | BAR0 **64 MiB** → the reserve, read as "BAR0's window", is 64 MiB | `[CODE]`, `[L1]` §1 |
| R31 | WPR layout: frts 1 MiB, bootloader reserve `0x80000`, non-WPR heap 1 MiB, image page-aligned, tiled top-down so the pieces sum exactly (`0x5F8700000..0x5FE400000`) | `nv_fw.h:330-346`, `nv_fw.c:600-648` | tiles exactly for 24,564 MiB | **unknown** for the booter path. Note the tree already carries a *second*, vendor-derived GB202 layout for the FSP path: `RM_PMU_RESERVED_BYTES 0x1920000`, `RM_FBEND_RESERVE 0x220000`, `RM_FRTS_VID_OFF 0x1C00000`, FRTS 1 MiB | `[CODE]` `nv_fsp_cot.c:1351-1369` (quotes `kern_pmu.c`, `mem_mgr_gb100.c`) |
| R32 | WPR2 is `0x1FA824/0x1FA828` (start/end, 4 KiB units) and is read-protected | `nv_gsp.c:1298-1313` | `0x1FFFFE00` / `0x0` | `0x7FFFFE00` / `0x0` | `[L1]` §4.1 (measured both); `[L2]` shows the vendor driving it in two phases on GB202 (`0x07F42000..0x07F42E00`, then `0x07E73200..0x07F49200`) |
| R33 | the pair that moves is `0x1FA804/0x1FA808` | `nv_gsp.c:1317` (`NV_PFB_MOVES_A`) | `0x041B3000` / `0x05CF3000` | `0x7FFFF000` / `0x0` | `[L1]` §4.1 |
| R34 | `BCR_CTRL` is reachable at `<falcon base> + 0x1668` | `nv_gsp.c:1331,4777` | contradicted as a BAR0 address (`0x001668` reads the unreadable word) | **unknown** | `docs/nv-gsp-firmware.md` §6.1 (row "CONTRADICTED as a BAR0 address") |
| R35 | instance memory is BAR3, recorded but never mapped | `nv_pci.c:19-21`, `nv_pci.c:446-447` | 32 MiB | 32 MiB | `[L1]` §1. **Transfers; the driver carries no instmem offset to be wrong** |

---

## 5. GR, L2 and ZCULL geometry

The honest summary: **the driver carries almost no cache/geometry constant to
port.** It probes; it does not program. What it does carry is listed here so the
next card does not go looking for something that is not there.

| # | assumption | file:line | AD102 value | GB202 value | evidence |
|---|---|---|---|---|---|
| R36 | pgraph is at `0x400000`, with `ga102_gr_*` offsets inside it | `nv_engine.c:49-55` | addressable | **unknown** (never read) | same as R8 |
| R37 | ZBC clear-colour register is `0x41bcb4` | `nv_engine.c:55` | `ga102_gr_zbc_clear_color` | **unknown** | `[CODE]`; `[UNKNOWN]` |
| R38 | L2/LTC geometry: **no constant in the driver.** The only L2-adjacent word is a 5-bit `fbp_or_ltc` field decoded from `0x409604[20:16]` | `nv_engine.c:154-156` | 5-bit field, source `gf100_gr_oneinit` | **unknown**; nothing here to be AD102-specific except the register address | `[CODE]`. A grep of `src/` for `L2`/`LTC`/`0x17E000` finds no L2 base, size or partition constant |
| R39 | ZCULL geometry: **no constant.** `GET_ZCULL_INFO` is refused `-ENOSYS` | `nv_drm_uapi.h:667`, `nv_shim.c:1857`, test `nv_shim_drm_test.c:259` | never implemented | **unknown**; on a working stack it comes from RM's `GET_ZCULL_INFO`, i.e. from the RM image, not from this driver | `[CODE]` |
| R40 | GPC/TPC topology: `0x409604[4:0]` and `GPC_UNIT(i,0x2608)` | `nv_engine.c:145-190` | 12 GPC max | **unknown** | `[CODE]`, R9 |

---

## 6. The short list, in the order the enablement cards should take it

1. **Authenticate the right image.** `nv_fw.c:378` returns `-ENOTSUP` for `0x1B2`
   and `nv_gsp.c:5949` searches for the string `ad10x`. GB202's RM carries
   `.fwsignature_gb20x` (`[BYTES]`). Until both are fixed, no GB202 RM can be
   handed to anything, however the rest of the boot is arranged. *(R4, R5, R22)*
2. **Stop treating `booter_load` as the boot object.** GB202's chain is
   `bootloader` (200,812 B) + `fmc` (signed ELF32), and the FSP at `0x8F0000` is
   already running and is the boot master. `BOOTER.BIN` has no GB202 counterpart.
   *(R18, R19, R7)*
3. **Lift the two instrument caps.** 64 MiB blob cap (`nv_fw.c:820`) refuses the
   75 MB RM outright; `NV_FW_SIG_MAX 8` (`nv_fw.h:143`) truncates a 12-section
   file. Both are one-line changes with a measured failure behind them. *(R20, R21)*
4. **Re-point the falcon map.** `0x10A000`/`0x110000`/`0x840000` do not decode on
   GB202; `0x8F0000` does. Every AD102 register write in the launch path targets
   an address the part does not implement. *(R6, R7)*
5. **Replace the VRAM layout inputs.** 24,564 MiB FB size, a 109 MiB top reserve
   whose 16 MiB term means "BAR0's window", and a 1 MiB FRTS are AD102 numbers;
   GB202 has 32,607 MiB total, a 64 MiB BAR0, and a vendor FSP layout that is
   already written down in `nv_fsp_cot.c:1351-1367`. *(R28-R31)*
6. **Keep the WPR2 shape, re-read the values.** The pair is read-protected on both
   parts and the vendor drives it in two phases; the driver's single back-to-back
   write is a different input. *(R32, R33, `[L2]` §2)*
7. **Read the fuses on GB202 before believing any of §2.** `0x824140`/`0x8241C0`
   have never been read on GB202, and the tree already reads the GSP block where
   the booter's check wants the SEC2 one. *(R13-R16)*
8. **Do not port GR/L2/ZCULL constants — there are none.** Port the *probe
   addresses* when a GB202 GR window is located, and take geometry from RM. *(§5)*

## 7. Unknowns register (what would close each)

| unknown | the measurement |
|---|---|
| GB202 fused ucode-version words (`0x824140`, `0x8241C0` families) | one read per dword on a cold 5090; same method as `fz1a` (`SWARM-REPORT-WP-A12.md`) |
| GB202 usable FB (not the 32,607 MiB total) | `nvidia-smi -q -d MEMORY` on the 5090 (`[L3]` gives total only), or the RM's FB_SIZE after a vendor init |
| radix3 PTE encoding accepted by GB202's boot path | requires a boot in which something walks the tree; the parse/build on GB202 is not evidence |
| GB202 GR window base and whether `0x400000` decodes | one bounded read-only sweep of `0x400000..0x41FFFF` (the `[L1]` §4.3 instrument already does this shape) |
| GB202 GPC/TPC topology | same sweep, `0x409604` + `GPC_UNIT(i,0x2608)` |
| GB202 L2/LTC size, partition count, ZCULL geometry | RM `GET_ZCULL_INFO` / `GET_PARAM` on a vendor-initialised card; nothing readable statically |
| GB202 RPC queue layout for RM 580.178.04 | the `[L2]` sampling method applied to the queue region after `rm_init_adapter` |
| whether `kernel_gb20x` is the exact build name (vs. only the `gb20x` signature) | inspect the 580.178.04 package's firmware directory names (the `.run` was not on this host) |

## 8. Reproduce these static checks

```sh
# identity decode (no hardware needed)
grep -n "PMC_BOOT_0_CHIPSET\|NV_PMC_BOOT_0 " src/kernel/nv_regs.h
grep -n "chipset" src/kernel/nv.c | head

# every chipset equality branch in the driver
grep -rn "0x192\|0x1B2" src/kernel/*.c src/include/*.h | grep -v _test

# GB202 firmware shapes and signature sections
cd /srv/nv5090/work/gb202/fw/nvfw
sha256sum gb202/gsp/*.bin ad102/gsp/*.bin
readelf -SW /srv/nv5090/work/HobbyOS/third_party/nvfw/gb202/gsp/gsp_ga10x-580.178.04.bin \
  | grep -E "\.fw(image|version|signature)"
od -A x -t x4 -N 32 gb202/gsp/bootloader-570.144.bin      # magic 0xDE10, bin_size, data_off

# the constants the rows above quote
grep -n "NV_AD102_FB_SIZE\|0x6D00000\|NV_WPR_PRAMIN_RESERVE" src/kernel/nv_gsp.c src/include/nv_fw.h
grep -n "NV_BAR1_WINDOW\|NV_BAR0_CAP" src/kernel/nv_pci.c
```

## 9. What this document does not claim

- It does not say GB202 cannot be driven from this tree — only which specific
  values are AD102's.
- It does not resolve the PFSP↔RM handshake, the GB202 VBIOS chain, or whether
  the 570.144 boot chain and the 580.178.04 RM are a matched pair; `[L1]` §3.2 and
  §4.3.6 already flag those as open and they are not re-litigated here.
- No value marked **unknown** is a placeholder for a guess: each one is in §7
  with the measurement that would fill it.
