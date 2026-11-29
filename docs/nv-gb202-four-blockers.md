# The four GB202 blockers from `docs/nv-ada-to-gb202.md`, cleared one at a time

Status: **implemented and measured on `0000:41:00` (RTX 5090, GB202), VM 313, 2026-11-29.**
Acceptance is *not* met: the four named blockers are cleared and the boot now reaches the
FMC's gate with WPR2 armed, but GSP-RM itself has not started (`statq_written=0`,
`initdone=0`). No graphics claim is made, and none is implied.

Card: `t_cbef8cb8`. Branch: `nv/gb202-four` off `origin/nv/fw-roles` (`c2343c2d`).
Four commits, one per item, plus this document.

`docs/nv-ada-to-gb202.md` (card `t_cdd21b6d`) is the inventory these rows come from:
R4/R5 (the signature-section switch and the `ad10x` search), R20/R21 (the 64 MiB blob cap
and the 8-section signature cap), R18/R22 (no `booter_load` for GB202), and R6 (the three
falcon windows answering `0xBADF4100`).

## The short version

| item | before this card | after | row |
|---|---|---|---|
| 1. signature section | `nv_fw_elf_sig_for_chipset(0x1B2)` returned `-ENOTSUP`; the section name lived in two places that disagreed | the name comes from `nv_fw_rows[]`, one statement per chipset | `[NV-FW] sig chipset=… row=.fwsignature_gb20x rc=0 section=.fwsignature_gb20x … src=row` |
| 2. blob / section caps | 64 MiB refused the 75,028,464-byte RM with `rc=-22`; 8 slots under-reported ten signature sections | 128 MiB and 12, and every boot prints the encountered size and count against them | `[NV-FW] caps bytes=75028464 blob_max=134217728 blob=within nsig=10 sig_max=12 sigs=within` |
| 3. launch stage | `booter_load` was the launch stage for every card; GB202 has none, so the boot ended before any launch | the row with no booter selects the FSP/FMC COT rung as the boot path (`mode 70`), and the FMC's ELF32 section list is printed | `[NV-FSPRM] start gsp=rm mode=70 …` → `verdict=fmc-or-rm-window-open … m0_last=0x0` |
| 4. `0xBADF4100` | called "the part does not decode this address", and the falcon state was named after that reading | it is the vendor's device-in-reset / decoupler target-locked code (`NV_REG_IN_RESET`); a per-block census prints the decision and its controls | `[NV-BLK] decision pmu+gsp+sec2 = STATE (in-reset): …` |

## 1. The signature section comes from the chipset's role row

`nv_fw_elf_sig_for_chipset()` was a second copy of the chipset→engine mapping:
`0x192 → ad10x`, `0x172 → ga10x`, everything else `-ENOTSUP`.  `nv_fw_rows[]` already
named `.fwsignature_gb20x` for `0x1B2`, so the two statements of the same fact disagreed,
and the one on the launch path was the wrong one.

The lookup now reads the row's `sig` member.  A chipset with no row is `-ENOTSUP` (there
is no staged set and no name to look up); a row whose section the image does not carry is
`-ENOENT` (right row, other card's build, never a range guess).

[NV-FW] rm version=580.178.04 nsig=10 sigs=.fwsignature_gb20y,.fwsignature_cc_gb20x,.fwsignature_gb20x,.fwsignature_cc_gb10x,.fwsignature_gb10y,.fwsignature_gb10x,.fwsignature_cc_gh100,.fwsignature_gh100,.fwsignature_ad10x,.fwsignature_ga10x

The row is produced from the staged bytes by the same function the launch uses, so it
cannot agree with the file and disagree with the boot.

## 2. The caps, and the size that was refused

Both caps were sized for the 535/GA10x build.  On the first GB202 boot that asked for the
580.178.04 container, the 64 MiB guard answered `-EINVAL` before the parse
(`[NV-GSP] fw GB2RM.BIN load FAILED rc=-22`, card `t_98cd3414`), and `NV_FW_SIG_MAX 8`
reported `nsig=8` for a ten-section file.  They are 128 MiB and 12 now — but a cap whose
value lives only in a guard cannot be checked against a log, so every boot prints the
numbers it met:

[NV-DMA] map phys=0x00000002125F2000 bus=0x00000002125F2000 pages=18318 identity=1

`NV_FW_BLOB_MAX_BYTES` is the guard's own constant (`src/include/nv_fw.h`), so the row and
the refusal read the same number.

## 3. The launch stage: the FMC, not a booter that does not exist

There is no `booter_load` for GB202 in any tag, and no SEC2 window that accepts a write;
the previous boot said so and stopped before launching anything.  On this part the FMC is
the launcher: the FSP authenticates it under one COT and the FMC loads the RM image into
WPR2.

The chipset's row now decides the launch stage.  A row with no booter role calls the COT
rung as its *boot path* (`nv_fsp_rm_boot_by_row`, mode 70 = the row's own bootloader plus
the FRTS pair every normal vendor boot sends, 64 MiB / 1 MiB).  `/RM.CFG` still selects a
mode on a chipset that does have a booter.

[NV-FSPCOT] rung=gsp-rm launcher=fmc chosen-by=[NV-FSPCOT] row(no booter role)[NV-FSPCOT]  chip=GB202[NV-FSPCOT]  fmc=GB2FMC.BIN[NV-FSPCOT]  -- this part has no booter_load, so the host has no SEC2 write to make; the FMC is started by the FSP under an authenticated COT

Two defects came out of running it, and both are now fixed:

**a. `fat16_open()` creates a missing file.**  The old `fat16_open("RM.CFG") == 0` gate
fired on an image with no `RM.CFG`, created an empty one, read mode 1 out of it, and sent
no COT (`verdict=no-bootimg-file`).  The gate now resolves the file and requires a
non-zero size, so an image without `/RM.CFG` takes the row path.

**b. The row's loader is an nvfw container; the metadata block wants the image inside it.**
Handing the container over whole puts `0x6C` header bytes in front of every offset the
descriptor names, and the FMC refuses the descriptor: `MAILBOX0=0x1C`, WPR2 never armed
(boot `four5090c` reproduced it with the 570.144 RM as well, so the RM release was not the
cause).  The rung now parses the container and slides the data region down — the ADA
path's `bl_hdr->data_offset/data_size` rule applied to the same file.

With the image handed over, the FMC's descriptor gate passes:

[NV-FSPCOT] bootimg container data_off=0x000000000000006C[NV-FSPCOT]  data_size=0x0000000000031000[NV-FSPCOT]  -> image only (offsets are relative to it)

[NV-FSPRM] verdict=fmc-or-rm-window-open mode=70 cot_error=0 lock_released=1 statq_written=0 linked=0 initdone=0 hwcfg2_last=0x000000008187A7F7 m0_last=0x0000000000000000 m1_last=0x0000000000000000 os_last=0x0000000000000000 rm_last=0x0000000000000000 fmcerr_last=0x0000000000000000 radix3=1 logs=1

and the window stays armed for the whole sample window:

[NV-FSPCOT] rm tl t_ms=150 hwcfg2=0x000000008187A7F7 m0=0x0000000000000000 m1=0x0000000000000000 os=0x0000000000000000 rm=0x0000000000000000 rvctl=0x00000000BADF5620 gmb0=0x0000000000000000 s2_0=0x000000000000009F s2_1=0x0000000000000000 s2_2=0x0000000000000000 s2_3=0x000000000000000A mb1=0x0000000000000000 mb2=0x0000000000000000 mb3=0x0000000000000000 i2cs=0x00000000000000FF wpr2_lo=0x0000000007E56200 wpr2_hi=0x0000000007F1EE00 fmcerr=0x0000000000000000

[NV-FSPCOT] rm tl t_ms=27000 hwcfg2=0x000000008187A7F7 m0=0x0000000000000000 m1=0x0000000000000000 os=0x0000000000000000 rm=0x0000000000000000 rvctl=0x00000000BADF5620 gmb0=0x0000000000000000 s2_0=0x000000000000009F s2_1=0x0000000000000000 s2_2=0x0000000000000000 s2_3=0x000000000000000A mb1=0x0000000000000000 mb2=0x0000000000000000 mb3=0x0000000000000000 i2cs=0x00000000000000FF wpr2_lo=0x0000000007E56200 wpr2_hi=0x0000000007F1EE00 fmcerr=0x0000000000000000

`MAILBOX0 = 0` is the FMC having accepted the descriptor; the earlier measures on this
part were `0x1C` (no usable descriptor), `0x5` (descriptor accepted, FRTS pair 0/0) and
`0x0B` (ACR aborted, WPR2 torn down).  This boot is past all three: nothing is torn down
and no error code is written.  What is *not* true is that the RM started — `rvctl` still
answers the running-secure fence, `FALCON_OS`/`FALCON_RM` are 0, and the status queue's
first eight dwords are zero:

[NV-RPC] stage=link linked=0 peer=none (status header still zero: RM has not started; doorbell withheld, doorbells=0)

## 4. `0xBADF4100` is a state, and the census says which block is in it

The tree called it `NV_REG_BLOCK_SENTINEL` — "the part does not decode this address" — and
named the falcon state after that reading.  It is the vendor's device-in-reset /
decoupler target-locked code (`NV_REG_IN_RESET`, `nv_is_in_reset()`,
`NV_FALCON_ST_IN_RESET`), and `_kfspIsGspTargetMaskReleased` clears exactly this value
with `& 0xFFFFFF00` to ask whether GSP's target is released.  A window recorded as
"undecoded" is never re-probed; these windows decode once the target is released.

`nv_block_census()` reads the three primary windows plus the PFSP in one pass and prints a
verdict per block with the two controls that decide it — the PFSP decoding in the same
pass, and the vendor's own init on this card releasing the same window:

[NV-BLK] census pmu base=0x000000000010A000 caps=0x00000000BADF4100 caps2=0x00000000BADF4100 ctl=0x00000000BADF4100 busy=0x00000000BADF4100 => in-reset (state: device-in-reset / decoupler target locked; the block decodes, it is held)

[NV-BLK] census gsp base=0x0000000000110000 caps=0x00000000BADF4100 caps2=0x00000000BADF4100 ctl=0x00000000BADF4100 busy=0x00000000BADF4100 => in-reset (state: device-in-reset / decoupler target locked; the block decodes, it is held)

[NV-BLK] census sec2 base=0x0000000000840000 caps=0x00000000BADF4100 caps2=0x00000000BADF4100 ctl=0x00000000BADF4100 busy=0x00000000BADF4100 => in-reset (state: device-in-reset / decoupler target locked; the block decodes, it is held)

[NV-BLK] census pfsp base=0x00000000008F0000 caps=0x0000000080420100 caps2=0x00000000F2101136 ctl=0x00000000BADF5620 busy=0x00000000BADF5620 => decodes (ctl-fenced)

[NV-BLK] decision pmu+gsp+sec2 = STATE (in-reset): all three answer 0xBADF4100 masked by 0xFFFFFF00, which is the vendor's NV_REG_IN_RESET/nv_is_in_reset and the word _kfspIsGspTargetMaskReleased clears to test GSP release; the PFSP above decoded in the same pass, and under 580.178.04's own init the same GSP window decodes once the target is released. Verdict: held by state, NOT undecoded -- re-probe after release

The row is read-only on purpose.  A write sentinel does not separate the two answers (a
held window and an undecoded address both drop writes), so nothing is written into a
window that may be live.

## What is still missing, named rather than implied

The acceptance asked for `GSP-RM READY` with a non-zero `usable_fb`, the GB202 GPC/TPC
from the card, and the status-queue row.  None of those exists in this boot, and the tree
has no `GSP-RM READY` row at all: that row is the ADA driver's (`origin/main`,
`src/kernel/nv/nv_gsp.c`), a different driver that boots AD102 through the SEC2 booter and
has no FSP path.  This tree's equivalent is `GSP_INIT_DONE` over RPC, and it is 0.

The measured state is: COT accepted (`errorCode=0`), FMC running, `MAILBOX0=0`, WPR2 armed
at `0x07E56200..0x07F1EE00` and still armed at 27 s, GSP core still fenced, status queue
untouched.  The next question is whether the RM needs longer than the 27 s sample window
(this rung's timeline is bounded), or whether the FMC is waiting on an artifact the
descriptor does not carry.  That is a boot with a longer window and a second probe, not a
proof of anything.

## The unit tier

`TOOLS_SKIP=1 SKIP_KVM=1 ./run_unit_tests_intel.sh` on the tip that produced the boot
(`58471ba0`, before the tier log was committed): **625 run, 2 failed**, and both are the
pre-existing reds this lane already documented at `c6a8c4c7`
(`src/kernel/nv_test.c:439 fg.nwrites == 0`, `:601 trail[0] == 0x110048`) — the PMU reset
writes added by `c6a8c4c7` did not touch that file.  The tier log is
`evidence/nv/four5090-four-blockers-tier-intel.log`.

The tier did catch one of this card's own edits, which is why it ran: with the switch gone,
`0x172` (GA102) has no role row, so the chipset lookup answers `-ENOTSUP` rather than the
old `-ENOENT`; commit `58471ba0` records the corrected expectation.

## Provenance

Every boot below is the `fwroles-boot.sh` window: one flock, the image sha verified on r1
before and after the swap, the serial inode captured, and the VM stopped at the end.

| tag | image sha256 | what it measured |
|---|---|---|
| `four5090a` | `ec76436f…` | the `/RM.CFG` gate bug: chosen-by `/RM.CFG`, `mode=1`, `verdict=no-bootimg-file` |
| `four5090b` | `73fe581d…` | the GB202 role row + mode 70, container handed over whole → `MAILBOX0=0x1C`, no WPR2 |
| `four5090c` | `18733dbd…` | same with the 570.144 RM (same-release chain) → still `0x1C`: the RM release is not the cause |
| `four5090d` | `bd3efee2…` | image (not container) handed over → `m0=0`, WPR2 armed, RM window open, statq unwritten |

The logs are committed under `evidence/nv/fwroles-four5090*.log` with their `.meta`
receipts.  Hex is printed by `uart_print_hex()` as `0x` plus 16 digits, so rows in the logs
carry `0x000000000000001C` where this text writes `0x1C`; the quoted rows above are pulled
from the logs by `tools/nv/check_four_blockers.py`, not retyped.
