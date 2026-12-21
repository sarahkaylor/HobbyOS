# 203160 — Tomb Raider

## Dedicated VM and software GPU policy

- **Dedicated HobbyOS VM:** create your own HobbyOS VM named `tomb-raider` for the duration of this game's work. Do not run this game on VM 214 or share a VM with another game/agent. Clone the current VM 214 baseline disk/config (new VMID, own writable ext4 game data volume), snapshot before changes, and stop/remove the dedicated VM after capturing evidence.
- **Software GPU only:** do not attach or pass through a hardware GPU (no hostpci/GPU passthrough, no NVK/nouveau hardware ICD). Use a virtual/display device plus Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, and `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Keep the game library on the dedicated VM's writable ext4 data volume, not on the boot image/FAT16; record evidence under `evidence/games/<appid>/<UTC>/` in the shared repo.

- **Verdict:** PARTIAL
- **Track:** native
- **Evidence:** [`evidence/games/203160/20261220T2130Z`](../evidence/games/203160/20261220T2130Z)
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

- Evidence: `evidence/games/203160/20261220T2130Z`
- State: install PASS; launch currently has no Pulse memfd error or S_API failure
  with Steam up, writes `preferences` and exits cleanly (rc=0) in some runs;
  without Steam it stays alive with S_API failure but no window.
- Next: run `bin/TombRaider` under `LD_DEBUG=libs`/Feral logging with Steam up
  (ptrace unavailable in HobbyOS); inspect Feral preferences/crash dir; verify
  `LD_PRELOAD` thread-stack wrapper resolves (include `$GAME/bin` in
  `LD_LIBRARY_PATH` before preload) and fix `MESA_LOADER_DRIVER_OVERRIDE` env.
- Enablers: E4, E6, E2 (i386 packages).

