# 1983260 — Dungeons of Hinterberg

## Dedicated VM and software GPU policy

- **Dedicated HobbyOS VM:** create your own HobbyOS VM named `dungeons-of-hinterberg` for the duration of this game's work. Do not run this game on VM 214 or share a VM with another game/agent. Clone the current VM 214 baseline disk/config (new VMID, own writable ext4 game data volume), snapshot before changes, and stop/remove the dedicated VM after capturing evidence.
- **Software GPU only:** do not attach or pass through a hardware GPU (no hostpci/GPU passthrough, no NVK/nouveau hardware ICD). Use a virtual/display device plus Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, and `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Keep the game library on the dedicated VM's writable ext4 data volume, not on the boot image/FAT16; record evidence under `evidence/games/<appid>/<UTC>/` in the shared repo.

- **Verdict:** PARTIAL
- **Track:** windows
- **Evidence:** [`evidence/games/1983260/20261220T2025Z`](../evidence/games/1983260/20261220T2025Z)
- **Phases:** install=PASS, launch=PASS, play=PASS/NOT_RUN, save=NOT_RUN, audio=SILENT (PulseAudio running with null sink only; QEMU audiodev none), perf=PASS (92.43s)

## Phase status

| Phase | Status |
|---|---|
| install | PASS |
| launch | PASS |
| visible/play | PASS |
| interactive | NOT_RUN |
| save | NOT_RUN |
| audio | SILENT (PulseAudio running with null sink only; QEMU audiodev none) |
| perf | PASS (92.43s) |

## Diagnosis and next steps

- Evidence: `evidence/games/1983260/20261220T2025Z`
- State: install+launch PASS first frame ~92 s; Player.log stops after
  `DebugConfig:Load()` missing-script warnings; stuck on Curve/Microbird splash;
  clean saved profile did not change; `winegstreamer.so` borrowed from Debian Wine 10 caused a launch
  failure and was removed; retest only after Wine 11 is rebuilt with GStreamer.
- Next: relaunch with gstreamer; try `WINEDLLOVERRIDES="windows.gaming.input=d;xinput9_1_0=d"`;
  inspect thread states.
- Enablers: E2, E7.

