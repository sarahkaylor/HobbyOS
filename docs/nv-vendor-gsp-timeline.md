# The vendor's GSP bring-up on GB202, sampled — what they do that we don't

Measured 2026-11-28 on `41:00` (RTX 5090, `10de:2b85`) in VM 315, `nvidia-driver-580-open`
580.178.04, by polling BAR0 at ~2 ms (`gsp_trace.py`, in this directory) across
`nvidia-smi -r` (GPU reset) followed by `nvidia-smi` (which runs `rm_init_adapter` and loads
GSP firmware). Raw trace: `2026-11-28-5090-vendor-bringup.csv`. `t=0` is the sampler's start;
the init was triggered at `t≈3000 ms`, so subtract ~3 s for init-relative times.

## 1. The sequence, as sampled

| init-relative | register | value | what it is |
|---|---|---|---|
| −3.0 s | `WPR2_LO` / `WPR2_HI` | `0x7FFFFE00` / `0x00000000` | reset defaults, after `nvidia-smi -r` |
| −3.0 s | `MB0` | `0x80000000` | reset default — **bit 31 set** |
| −3.0 s | `CPUCTL`, `SEC2_840000` | `0xBADF5620` | fenced/unreadable in reset |
| **+0.09 s** | `WPR2_LO` / `WPR2_HI` | **`0x07F42000` / `0x07F42E00`** | **a 3,584-byte window** — the whole window at once |
| +0.13 s | `MB0`, `MB1`, `CPUCTL`, `409604`, `840094`, `840000` | `0xBADF4100` | **device-level reset fence** (distinct from `0xBADF5620`) |
| +0.14 s | `WPR2_LO` | `0x07E73200` | big window start; `MB0 = 0` |
| +0.36 s, 0.48, 0.50, 0.66, 0.68, 0.73, 0.76, 0.86, 0.87 s | `CPUCTL` | `0xBADF5620` ↔ `0xBADF5720` (9 transitions) | **the GSP core is halted and released repeatedly**, not once |
| +0.47 s | `WPR2_HI` | **`0x07F49200`** | the big window is only valid 328 ms after its `LO` |
| +1.28 s | `MB0` | `0x80000000` | a mailbox write with bit 31 set |
| +1.29 s | `WPR2_LO` / `WPR2_HI` | `0x7FFFFE00` / `0` | window torn down as `nvidia-smi` exits |

**Units — unresolved, and every extent in this table depends on it.** This table reads the
pair as *bytes*. The tree disagrees with itself: `src/kernel/nv_gsp.c:1375-1377` computes the
span as `(hi - lo) * 4` (a **4 KiB** unit), and the mode-60 path reads the same registers as
**256-byte units** (`src/kernel/nv_fsp_cot.c:1659-1662` carries both readings side by side
and calls the 256-byte one the "PFB grain"). Only one of the three puts `0x07E73200` inside
this part's 32 GiB of FB: 256-byte units → **31.62 GiB**; as bytes → 126.4 MiB; 4 KiB units
→ 541 GiB, outside the part. The same pair is therefore **856 KiB** as bytes, **214 MiB**
at the 256-byte grain and **3.34 GiB** at 4 KiB. `src/include/nv_gsp_glue.h:160` says as much
in code — `SPAN` means "decodes; the pair's meaning is unproven". Do not quote an extent from
this table, or pick a window size for an experiment, until a decoded source (an NVIDIA
register header, or `drivers/gpu/drm/nouveau`) settles the encoding.

## 2. The four things this says that our implementation does not do

1. **Two window phases, not one.** Before the real window exists, the vendor writes a
   **3,584-unit** window at `0x07F42000`–`0x07F42E00` (896 KiB at the 256-byte grain, 0.81 MiB
   read as bytes; ~207 MiB into the region at the grain, 0.81 MiB in at bytes), and only later
   the real pair (`0x07E73200`–`0x07F49200`) — whose size depends on the encoding above.
   Ours sets one pair and hands the FSP the big region immediately.
2. **`WPR2_LO` then `WPR2_HI` 328 ms apart**, with the pair therefore *half-formed* for a
   third of a second. If the FSP validates the pair at `LO`-write time, a pair written
   back-to-back (or `HI` first) is a different input than the one NVIDIA gives it.
3. **`CPUCTL` is toggled nine times** (`0xBADF5620` ↔ `0xBADF5720`) across ~0.50 s. That
   pattern is halt → release → halt → release, i.e. the FSP is being restarted repeatedly
   while it comes up — not "release once and wait". Our code writes the halt bit once.
4. **`0xBADF4100` is a device-level fence** in the same family as `0xBADF5040` (PGRAPH) and
   `0xBADF5620` (per-register), and it means *the device is in reset*, not "zero". It appears
   for one sample at the moment the driver re-asserts reset, and any code that reads a
   register in that window will record a fabricated value.

## 3. What this does not say

- It does **not** say the fence on the AD102 BROM is our fault: `0x840094 = 0x002B0009` is a
  signature verdict, measured at the same point by four separate containers.
- It does **not** yet say which of the four differences matters. It ranks them: (2) and (3)
  are cheap one-boot tests on GB202, (1) needs a second window in our allocator, (4) is a
  decoder fix that costs nothing and should be done regardless.
- The 1.29 s teardown is `nvidia-smi`'s exit path, not a bring-up step; a second capture with
  a client held open would separate "init" from "cleanup". The steady state is already known
  from the earlier snapshot: `WPR2 = [0x07E73200, 0x07F49200)`, `0x14DC = 0`.

## 4. Reproduce

```sh
# in the guest, with nothing holding the card:
sudo systemctl stop nvidia-persistenced
sudo modprobe -r nvidia_drm nvidia_modeset      # the framebuffer console is a client
sudo nvidia-smi -r                              # "successfully reset"
sudo python3 gsp_trace.py 45 /tmp/trace.csv &
sleep 3; nvidia-smi --query-gpu=name --format=csv,noheader   # triggers bring-up
```
Without removing `nvidia_drm` the reset is refused ("In use by another client"); without the
prior `nvidia-smi -r` the driver is already initialised and the sampler sees no transitions.
