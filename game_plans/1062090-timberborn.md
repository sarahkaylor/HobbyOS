# 1062090 — Timberborn

## Dedicated VM and software GPU policy

- **Dedicated HobbyOS VM:** create your own HobbyOS VM named `timberborn` for the duration of this game's work. Do not run this game on VM 214 or share a VM with another game/agent. Clone the current VM 214 baseline disk/config (new VMID, own writable ext4 game data volume), snapshot before changes, and stop/remove the dedicated VM after capturing evidence.
- **Software GPU only:** do not attach or pass through a hardware GPU (no hostpci/GPU passthrough, no NVK/nouveau hardware ICD). Use a virtual/display device plus Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, and `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Keep the game library on the dedicated VM's writable ext4 data volume, not on the boot image/FAT16; record evidence under `evidence/games/<appid>/<UTC>/` in the shared repo.

- **Verdict:** PARTIAL
- **Track:** windows
- **Evidence:** [`evidence/games/1062090/20261220T1915Z`](../evidence/games/1062090/20261220T1915Z)
- **Phases:** install=PASS, launch=PASS, play=PASS/NOT_RUN, save=NOT_RUN, audio=PULSE_STREAM_PRESENT (sink-inputs: 60	0	52	protocol-native.c	s16le 2ch 48000Hz), perf=PASS (4.01s)

## Phase status

| Phase | Status |
|---|---|
| install | PASS |
| launch | PASS |
| visible/play | PASS |
| interactive | NOT_RUN |
| save | NOT_RUN |
| audio | PULSE_STREAM_PRESENT (sink-inputs: 60	0	52	protocol-native.c	s16le 2ch 48000Hz) |
| perf | PASS (4.01s) |

## Diagnosis and next steps

- Evidence: `evidence/games/1062090/20261220T1915Z`
- State: install+launch PASS via Wine virtual desktop; intro video previously
  `0xc00d36c4`; consent/language dialog ignores all keyboard/mouse input at
  high CPU. Debian Wine 10 `winegstreamer.so` was tested and proved ABI-incompatible
  with Wine 11 (DoH launch failed); removed. Build GStreamer support into the Wine 11 rebuild.
- Next: relaunch after gstreamer module; inspect main-thread futex/wchan and
  test a Win32 click probe in the same desktop; verify `Steam client` message.
- Enablers: E2 (winegstreamer), E7.

