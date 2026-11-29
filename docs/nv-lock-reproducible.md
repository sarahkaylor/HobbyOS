# The locked card is reproducible from a shell — and the unlock is not a register write we can see

2026-11-29, VM 315 (`41:00`, 580.178.04 open module) on r1. Written because ten
HobbyOS boots all died at the same row (`[NV] falcon gsp … fenced`, `stage6a=-19`)
and the state looked unreachable.

## 1. The state is now reproducible without a boot

Inside the guest, with no driver loaded:

```sh
sudo modprobe -r nvidia            # no clients
echo 1 | sudo tee /sys/bus/pci/devices/0000:01:00.0/reset
# -> GSP CAPS2 (0x11012C) reads 0xBADF4100, PMC_ENABLE reads 0x40000000
```

That is byte-for-byte what the HobbyOS boots see. A PCI function reset puts the
card into the state that blocked them — so the unlock can be studied from a shell
in seconds instead of from a 90 s boot each time.

## 2. What does NOT unlock it (each tried, each read back)

| attempt | result |
|---|---|
| `0x10A10C = 0; 0x10A100 = 2;` wait; `0x10A100 = 0` (nouveau's gm200 devinit PMU reset) | unchanged |
| `PMC_ENABLE |= 0x10000000` (the vendor's 0x50000000) | PMC changes, CAPS2 still 0xBADF4100 |
| `WPR2 = 0x07F42000..0x07F42E00` (the vendor's small staging window) | unchanged |
| wait 12 s with no driver | unchanged |

So none of the four "obvious" candidates is the unlock, and the vendor's own
PMC_ENABLE value is not sufficient.

## 3. The vendor unlocks it, and nothing observable changes

With NVIDIA's driver loading from that same locked state, sampled at 4 ms:

- CAPS2: `0xBADF4100` for 4,858 ms, then **`0xC2101136`** (falcon v6) — one step.
- In that same instant the PMU block (`0x10A000..0x10A07C`) goes from `0xBADF4100`
  to `0xBADF5040`.
- **No other change** was observed in PMC (`0x000000..0x0000FC`), priv ring
  (`0x001200..0x0012FC`), `0x001000..0x0010FC`, `0x008000..0x0080FC`, or the PMU
  block before the unlock.

Reads cannot show a *write*. So the next instrument is write-level, and it is
already running: **mmiotrace** captured 1,139,339 MMIO rows (67,273 reads,
778,477 writes) across a load from the locked state (`/tmp/mmio.txt` in the
guest). The unlock is inside that file.

## 4. Where the mmiotrace analysis stands

- Writes in the trace are dominated by VRAM (703,855 distinct addresses in the
  `0xe0000…` framebuffer aperture) — the firmware upload.
- Only **85** writes land in the `0xf0b9…` window that appeared in the first rows,
  and **none** at the GSP/PMU offsets computed from it (`0xf0c9a100`, `0xf0ca1…`),
  so `0xf0b90000` is not the BAR0 base the register path uses.
- Next: derive the true BAR0 base from the trace (the read of `0x110000`-family
  offsets will name it), then read the 50 writes preceding the first
  `CAPS2 = 0xC2101136` read. That sequence is the unlock, and it is the thing to
  port into `nv`.

## 5. Why this matters

`mode 60` (the two-phase WPR2 test) still has never executed: every boot so far
stopped at the falcon probe. Unlocking the card from the host is the precondition
for that test *and* for the whole FSP path, so it is worth the instrument time
even though it is one step removed from the WPR2 question.
