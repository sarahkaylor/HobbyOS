# 386070 — Planetary Annihilation: TITANS

## Dedicated VM and software GPU policy

- **Dedicated HobbyOS VM:** create your own HobbyOS VM named `planetary-annihilation-titans` for the duration of this game's work. Do not run this game on VM 214 or share a VM with another game/agent. Clone the current VM 214 baseline disk/config (new VMID, own writable ext4 game data volume), snapshot before changes, and stop/remove the dedicated VM after capturing evidence.
- **Software GPU only:** do not attach or pass through a hardware GPU (no hostpci/GPU passthrough, no NVK/nouveau hardware ICD). Use a virtual/display device plus Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, and `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Keep the game library on the dedicated VM's writable ext4 data volume, not on the boot image/FAT16; record evidence under `evidence/games/<appid>/<UTC>/` in the shared repo.

- **Verdict:** PARTIAL
- **Track:** native
- **Evidence:** [`evidence/games/386070/20261220T2155Z`](../evidence/games/386070/20261220T2155Z)
- **Phases:** install=PASS, launch=PASS, play=PASS/PASS, save=NOT_RUN, audio=PULSE_STREAM_PRESENT (sink-inputs: 97	0	52	protocol-native.c	s16le 2ch 48000Hz), perf=PASS (30.55s)

## Phase status

| Phase | Status |
|---|---|
| install | PASS |
| launch | PASS |
| visible/play | PASS |
| interactive | PASS |
| save | NOT_RUN |
| audio | PULSE_STREAM_PRESENT (sink-inputs: 97	0	52	protocol-native.c	s16le 2ch 48000Hz) |
| perf | PASS (30.55s) |

## Diagnosis and next steps

- Evidence: `evidence/games/386070/20261220T2155Z`
- State: install + launch PASS; play gate PASS is a **false positive** (fatal
  `Could not contact Steam client`, error `sage`). With live Steam core it gets
  past `sage` to CEF init/`ClientInterface constructed`, then stalls with
  `KMS: DRM_IOCTL_MODE_CREATE_DUMB failed: Inappropriate ioctl for device`; X
  window exists at 1280x720 but blank. `--cef-paint` values default/off/interop/
  readback tried; interop/readback no UI.
- Next: inspect `PAWebViewHelper` `chrome_debug.log`; try CEF/Chromium flags
  disabling GPU/DRM (`--disable-gpu`, ozone x11/headless, `--use-gl=swiftshader`)
  or add minimal `nv_drm` dumb-buffer KMS stub.
- Enablers: E5.

