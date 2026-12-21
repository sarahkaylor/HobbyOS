# 9420 — Supreme Commander: Forged Alliance

## Dedicated VM and software GPU policy

- **Dedicated HobbyOS VM:** create your own HobbyOS VM named `supreme-commander-forged-alliance` for the duration of this game's work. Do not run this game on VM 214 or share a VM with another game/agent. Clone the current VM 214 baseline disk/config (new VMID, own writable ext4 game data volume), snapshot before changes, and stop/remove the dedicated VM after capturing evidence.
- **Software GPU only:** do not attach or pass through a hardware GPU (no hostpci/GPU passthrough, no NVK/nouveau hardware ICD). Use a virtual/display device plus Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, and `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Keep the game library on the dedicated VM's writable ext4 data volume, not on the boot image/FAT16; record evidence under `evidence/games/<appid>/<UTC>/` in the shared repo.

- **Verdict:** INCOMPLETE
- **Track:** windows
- **Evidence:** —
- **Phases:** install=NOT_RUN, launch=NOT_RUN, play=NOT_RUN/NOT_RUN, save=NOT_RUN, audio=MISSING, perf=MISSING

## Phase status

| Phase | Status |
|---|---|
| install | NOT_RUN |
| launch | NOT_RUN |
| visible/play | NOT_RUN |
| interactive | NOT_RUN |
| save | NOT_RUN |
| audio | MISSING |
| perf | MISSING |

## Status

No evidence bundle yet; this is one of the 32-bit PE32 titles recorded as out of scope by the user’s decision.

## Plan if scope is reopened

- Rebuild Wine with `--enable-archs=i386,x86_64` (E2) and add i386 PE support to the default Wine runtime and package repo.
- Then run gate install/launch/play/save in a fresh `evidence/games/9420/<UTC>/` directory.
