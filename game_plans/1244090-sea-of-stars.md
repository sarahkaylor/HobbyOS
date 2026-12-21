# 1244090 — Sea of Stars: Sunset Edition

## Dedicated VM and software GPU policy

- **Dedicated HobbyOS VM:** create your own HobbyOS VM named `sea-of-stars` for the duration of this game's work. Do not run this game on VM 214 or share a VM with another game/agent. Clone the current VM 214 baseline disk/config (new VMID, own writable ext4 game data volume), snapshot before changes, and stop/remove the dedicated VM after capturing evidence.
- **Software GPU only:** do not attach or pass through a hardware GPU (no hostpci/GPU passthrough, no NVK/nouveau hardware ICD). Use a virtual/display device plus Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, and `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Keep the game library on the dedicated VM's writable ext4 data volume, not on the boot image/FAT16; record evidence under `evidence/games/<appid>/<UTC>/` in the shared repo.

- **Verdict:** PARTIAL
- **Track:** windows
- **Evidence:** [`evidence/games/1244090/20261220T2000Z`](../evidence/games/1244090/20261220T2000Z)
- **Phases:** install=PASS, launch=PASS, play=PASS/NOT_RUN, save=NOT_RUN, audio=PULSE_STREAM_PRESENT (sink-inputs: 42	0	37	protocol-native.c	s16le 2ch 48000Hz), perf=PASS (28.5s)

## Phase status

| Phase | Status |
|---|---|
| install | PASS |
| launch | PASS |
| visible/play | PASS |
| interactive | NOT_RUN |
| save | NOT_RUN |
| audio | PULSE_STREAM_PRESENT (sink-inputs: 42	0	37	protocol-native.c	s16le 2ch 48000Hz) |
| perf | PASS (28.5s) |

## Diagnosis and next steps

- Evidence: `evidence/games/1244090/20261220T2000Z`
- State: install PASS; launch PASS earlier but exits/stalls after splash; no
  DXVK fatal captured.
- Next: run with `WINEDEBUG=+seh`, `DXVK_LOG_PATH`, `-force-vulkan` and
  `-force-glcore` A/B; inspect Unity Player.log for missing graphics API.
- Enablers: E6.

