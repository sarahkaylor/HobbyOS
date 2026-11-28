# Cyberpunk 2077's own benchmark on the 4090 and the 5090 — platform control

Status: **measured 2026-11-28** on Proxmox `r1`, in a Linux guest with each card passed
through. This is **not** a HobbyOS row and must never be quoted as one: `renderer=` for
every row here is **`nvidia-proprietary-open-guest`**. What it answers is a narrower
question — *does Cyberpunk's own benchmark complete on this silicon, with NVIDIA's own
driver?* — which the project had never had for either NVIDIA part.

## 1. The rows

| card | BDF | guest driver | preset / resolution | average | min | max | frames / time |
|---|---|---|---|---|---|---|---|
| **RTX 5090** (GB202 `10de:2b85`) | `41:00` | 580.178.04 **open** module; the game reports `Nvidia v 58099 [r62115_v0.9.3]` | Low, 1280×720, VSync off, **FSR 2.1 Auto (upscaled to 720p)**, RT off | **171.61 fps** | 125.03 | 231.21 | 11,028 / 64.26 s |
| **RTX 4090** (AD102 `10de:2684`) | `01:00` | 580.178.04; game reports the same driver string | Low, 1280×720, VSync off, **FSR 2.1 Auto (upscaled to 720p)**, RT off | **172.05 fps** | 126.98 | 228.89 | 11,056 / 64.26 s |
| **RTX 4090** — *like-for-like row* (AD102 `10de:2684`) | `01:00` | 580.178.04; game reports the same driver string | Low, 1280×720, VSync off, **FSR 2.1 Off**, RT off — the game labels this combination `presetName "Custom"` (`presetLocalizedName ...-Custom`, Texture Quality still `Low`) | **170.70 fps** | 126.39 | 222.92 | 10,969 / 64.26 s |

Guest: Ubuntu 24.04, kernel 6.8.0-147, VM 315 (a clone of the 580.178.04 reference guest),
16 GiB, 8 vCPU. The guest reports `osName = Windows 10 Pro` because Proton presents that;
the host is Linux and the game runs under **GE-Proton 11-14**.

Evidence: `summary.json` for each run — the two FSR-Auto runs are attached to card
`t_b0e83555`, the FSR-off run to `t_2eaa5f93` (also committed under
`docs/cp-bench-evidence/nvidia-guest-4090-fsr-off/`), plus the results-screen screenshots.
Both FSR-Auto files carry `"FSR2Enabled": true`, `"upscalingType": 2`, `"FSR2Quality": 0`,
and the 4090's results screen prints "AMD FidelityFX Super Resolution 2.1: Auto" — those rows
are upscaled output fps, not native-720p fps. The FSR-off file carries `"FSR2Enabled": false`,
`"upscalingType": 0`, `renderWidth 1280` / `renderHeight 720`, and its results screen prints
"Resolution Scaling: No".

## 2. What the numbers say — and do not

- **The benchmark completes on both cards.** That is the claim, and it is now measured
  rather than assumed.
- **The FSR-Auto and FSR-off 4090 rows are the same speed:** 172.05 vs 170.70 fps
  (−1.34 fps, ratio 0.992 — under 1 %). Turning Resolution Scaling to Off on the same card,
  guest and boot recipe moved the average by about one frame per second, so at 1280×720/Low
  on this CPU the benchmark is CPU-bound and the upscaler's worth here is ~1 fps, not the
  whole gap to a fallback. The FSR-off row is still the like-for-like one, and it is the
  number to quote: the HobbyOS FSR-off row (29.19) is **5.85×** below it (141.5 fps apart).
- The two parts are **within 0.3 % of each other** at identical settings and the same CPU. That is
  an observation about *the instrument*, not about either card's ceiling: at 720p/Low this
  benchmark is not GPU-limited, so it cannot rank a 4090 against a 5090. Do not quote these
  as "the 5090 is as fast as the 4090".
- It is **not** comparable to the Venus/virgl rows (29.19 avg on an AMD host) or to the
  host-native RADV control (139.41 avg): different renderer, different stack, different part.
  It sits beside them as a vendor-driver reference on NVIDIA silicon.
- **The FSR-Auto rows are not like-for-like with rows captured at FSR off.** Resolution Scaling
  was `AMD FidelityFX Super Resolution 2.1: Auto` (`"FSR2Enabled": true`, `"upscalingType": 2`,
  `"FSR2Quality": 0`), so the internal render target was below 1280×720 and upscaled to it.
  `docs/cp-bench.md`'s HobbyOS row (29.19 avg) is captured with Resolution Scaling **Off**, as is
  this doc's like-for-like 4090 row (170.70): quote those two against each other, and label the
  172.05/171.61 rows "upscaled output" wherever they appear.

## 3. How it was run (reproduce)

1. `qm clone 301 315 --full 1` (a 4090 guest with NVIDIA 580.178.04 already in it), then
   `qm set 315 --hostpci0 0000:<bdf>,pcie=1`. A 5090 **requires the open kernel module**
   (`nvidia-driver-580-open`); the closed module refuses GB202 by design
   (`docs/nv-r1-host-renderer.md` §1.1).
2. Xorg on `:99` with `Option "AllowEmptyInitialConfiguration" "true"` and `Virtual 1280 720`,
   plus openbox (no window manager means no input focus for the game).
3. The game comes from the harness's own copy — `/srv/nfs/cp-game` on r1, 156 files /
   66,820,176,214 bytes, byte-identical to the census the earlier waves used — exported
   read-only to the guest subnet and mounted at `/mnt/cp`.
4. **Transplant the harness guest's Proton prefix** (`~/compat/1091500`, 315 MB, extracted
   from `guest.qcow2` with `qemu-nbd`). It carries the answered first-run state *and* the P0
   settings (Low preset, 1280×720, FSR2 Auto, RT off, VSync off, borderless). Nothing else
   got past the first-run consent dialog.
5. Drive it with **QMP `input-send-event`** from the hypervisor — an absolute move plus a
   button press, i.e. real HID into the guest — **not** XTest. The game ignores synthetic X
   clicks on its menus entirely; the `at()`-style relative-motion recipe works for `xdotool`
   only where the guest has a relative pointer, and even then not on the consent screen.
   Sequence: menu → SETTINGS (159,364) → GRAPHICS tab (497,36) → `b` → **Return**. The `b`
   opens the "Run Benchmark — any unsaved setting changes will be reset" dialog; that dialog
   takes the keyboard `Return` to confirm, while a QMP click on its CONFIRM button did not
   register. The run then takes ~64 s and lands on the results screen.
6. **The Resolution Scaling value does not take QMP clicks** (the chevrons ignore both single
   and double clicks while the menu, tabs and dialog all respond). For a FSR-off row set it in
   the prefix before launch instead: `UserSettings.json`, option `ResolutionScaling`, `"value":
   "Off"`, `"index": 0`. Restore from a good copy of the file — a game killed without a clean
   exit rewrites the dynamic `string_list` options to `""`/`index -1`, which drops preset,
   resolution, window mode and VSync, so keep a backup.
7. The game writes `benchmarkResults/<stamp>/summary.json` under
   `Documents/CD Projekt Red/Cyberpunk 2077/` in the prefix. Note that the game reports
   `presetName "Custom"` whenever Resolution Scaling is Off (the Low preset includes FSR 2.1
   Auto), so a FSR-off row reads `"presetName": "Custom"`, `textureQualityPresetLocalizedName
   ...-Low`.

## 4. What this unlocks, and what it does not

- It gives the Cyberpunk work an **NVIDIA-side reference**: the same title, the same
  benchmark, the same resolution and preset, on both parts the rack actually has — plus one
  4090 row captured at FSR 2.1 **Off**, i.e. at the settings `docs/cp-bench.md`'s rows use.
- It does **not** move the native ladder. `nv` still has no 3-D engine; these rows are the
  vendor driver in a guest, and the plan's `renderer=` discipline exists precisely so this
  row cannot be mistaken for the driver's.
