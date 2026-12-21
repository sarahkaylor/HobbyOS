# 403190 — Planetbase

## Dedicated VM and software GPU policy

- **Dedicated HobbyOS VM:** create your own HobbyOS VM named `planetbase` for the duration of this game's work. Do not run this game on VM 214 or share a VM with another game/agent. Clone the current VM 214 baseline disk/config (new VMID, own writable ext4 game data volume), snapshot before changes, and stop/remove the dedicated VM after capturing evidence.
- **Software GPU only:** do not attach or pass through a hardware GPU (no hostpci/GPU passthrough, no NVK/nouveau hardware ICD). Use a virtual/display device plus Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, and `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Keep the game library on the dedicated VM's writable ext4 data volume, not on the boot image/FAT16; record evidence under `evidence/games/<appid>/<UTC>/` in the shared repo.

- **Verdict:** PARTIAL
- **Track:** windows
- **Evidence:** [`evidence/games/403190/20261220T2210Z`](../evidence/games/403190/20261220T2210Z)
- **Phases:** install=PASS, launch=NOT_RUN, play=NOT_RUN/NOT_RUN, save=NOT_RUN, audio=MISSING, perf=MISSING

## Phase status

| Phase | Status |
|---|---|
| install | PASS |
| launch | NOT_RUN |
| visible/play | NOT_RUN |
| interactive | NOT_RUN |
| save | NOT_RUN |
| audio | MISSING |
| perf | MISSING |

## Diagnosis and next steps

- Evidence: `evidence/games/403190/20261220T2210Z`
- State: install PASS; PE32 executable; HobbyOS Wine is x86_64-only; Debian Wine
  10 win32 prefix hangs (`Bad file descriptor`).
- Next: only unblocked by E2 Wine `--enable-archs=i386,x86_64`; otherwise record
  as accepted out-of-scope.
- Enablers: E2.

