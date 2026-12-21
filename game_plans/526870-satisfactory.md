# 526870 — Satisfactory

## Dedicated VM and software GPU policy

- **Dedicated HobbyOS VM:** create your own HobbyOS VM named `satisfactory` for the duration of this game's work. Do not run this game on VM 214 or share a VM with another game/agent. Clone the current VM 214 baseline disk/config (new VMID, own writable ext4 game data volume), snapshot before changes, and stop/remove the dedicated VM after capturing evidence.
- **Software GPU only:** do not attach or pass through a hardware GPU (no hostpci/GPU passthrough, no NVK/nouveau hardware ICD). Use a virtual/display device plus Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, and `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Keep the game library on the dedicated VM's writable ext4 data volume, not on the boot image/FAT16; record evidence under `evidence/games/<appid>/<UTC>/` in the shared repo.

- **Verdict:** PARTIAL
- **Track:** windows
- **Evidence:** [`evidence/games/526870/20261221T0306Z`](../evidence/games/526870/20261221T0306Z)
- **Phases:** install=PASS, launch=FAIL, play=FAIL/NOT_RUN, save=NOT_RUN, audio=SILENT (PulseAudio running with null sink only; QEMU audiodev none), perf=MISSING

## Phase status

| Phase | Status |
|---|---|
| install | PASS |
| launch | FAIL |
| visible/play | FAIL |
| interactive | NOT_RUN |
| save | NOT_RUN |
| audio | SILENT (PulseAudio running with null sink only; QEMU audiodev none) |
| perf | MISSING |

## Diagnosis and next steps

- Evidence: `evidence/games/526870/20261221T0306Z`
- State: install PASS; `global.ucas/utoc` verified vanilla; D3D12Core Agility SDK
  now staged and log reports `Max supported Feature Level 12_0, shader model 6.7`
  but selects `Highest Feature Level of D3D12: SM5`, loads 3657-shader Global
  library and fatals `Missing global shader FMoveWholeIndirectionTextureCS`.
  `-sm6` stalls before RHI logging; `-vulkan` stalls at RHI init; Engine.ini/
  StagedBuild SM6 settings ignored; renamed project root still logs
  `Running engine for game: FactoryGameSteam`.
- Next: instrument `-sm6` stall (thread state/vkd3d debug, test vkd3d without
  NVK/lavapipe), compare a clean Proton/SM6 trace, and check whether the
  3657-shader library is actually SM5-only due target config inside pak.
- Enablers: E3.

