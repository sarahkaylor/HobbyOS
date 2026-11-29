# Why every boot since the vendor guest answers the decoupler, and what would unlock it

Measured 2026-11-29 on `41:00` (RTX 5090), nine boots in one sitting, all identical.
This is the answer to "find the first row where today diverges from rm67/rm68".

## 1. The divergence is at falcon probe, before any of our writes

```
[NV-PROBE] write-lands baseline=0x00000000BADF4100 ... wrote 0xa5a51234 -> 0x00000000BADF4100
[NV-GSP] stage6a (gsp reset) result=-19
```

- `nv_falcon_probe_one()` (`nv.c:364`) reads `CAPS/CAPS2/CTL` at the GSP base
  (`0x110000`). All three answer `0xBADF4100`, so the falcon is marked **`fenced`,
  `present = 0`** — the code already names this state ("a fenced window is a real
  engine that has never been initialised").
- `nv_gsp_fwsec_reset()` then returns `-ENODEV` on its first line
  (`if (!d->falcon[NV_FALCON_IDX_GSP].present) return -ENODEV;`), which is
  `stage6a = -19`.
- Everything downstream is skipped: no booter launch, no metadata write, no
  mailbox code, and the mode-60 WPR2 block never executes. `verified=0` is a
  consequence of the booter never running, not a cause.

`0xBADF4100` is not our sentinel: it is the **decoupler's `privErrTargetLocked`**
answer (`nv_regs.h:69`), i.e. the GPU refusing a host access to a target the
security processor considers private. `nv_fsp_cot.c:149` already records the fact:
"BAR0 decoupler's PRIV target mask is locked to the FSP".

## 2. What it is not

Ruled out by measurement, one action each:

| hypothesis | test | result |
|---|---|---|
| bad firmware set | extracted `.fwsignature_gb20x` (4096 B at `0x3c9906c`) and staged `GSPRM.SIG` | identical |
| card wedged at the host | `lspci` clean, no AER, vfio resets "done", vendor driver initialises the 5090 | identical |
| device left in D3hot | `setpci … CAP_PM+4.w=0` → `Status: D0`, `COMMAND=0x0006` → `BusMaster+` | identical |
| needs a pre-initialised card | vendor-init → in-guest `poweroff` → cold start, with and without a vfio reset | identical |
| host/PCIe state | **full reboot of r1** (power-cycles PCIe, GPU stays powered) | identical |

The last row is the important one: a host reboot does not clear it, so the lock lives
in GPU state that survives PERST# — the vendor driver leaves the decoupler locked when
it shuts down, and the only things that clear it are a real GPU power cycle or
re-programming the PRIV target mask.

## 3. What would move it

Program the decoupler's PRIV target mask so the host may reach the GSP/SEC2 targets —
what nouveau's `privring` code does (`privring_allow`-style writes: the target mask
registers plus the ring's own enable), then re-probe the falcon. Success is visible
immediately and cheaply:

1. `[NV] falcon gsp ... caps2=<version>` with `present=1` (not `fenced`), and
2. `stage6a (gsp reset) result=0`.

Neither costs a GPU boot to check the first — the falcon probe runs before any
firmware work, so a boot that shows those two rows has already answered it.

## 4. Boots spent

Nine boots on this question before the cause was named; two of the eight new ones
(`ta8`, `ta10`) plus the host reboot. Six remain. **No result is claimed for mode 60:
it has never executed.**
