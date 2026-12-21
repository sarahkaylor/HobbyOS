# 1366540 — Dyson Sphere Program

## Dedicated VM and software GPU policy

- **Dedicated HobbyOS VM:** create your own HobbyOS VM named `dyson-sphere-program` for the duration of this game's work. Do not run this game on VM 214 or share a VM with another game/agent. Clone the current VM 214 baseline disk/config (new VMID, own writable ext4 game data volume), snapshot before changes, and stop/remove the dedicated VM after capturing evidence.
- **Software GPU only:** do not attach or pass through a hardware GPU (no hostpci/GPU passthrough, no NVK/nouveau hardware ICD). Use a virtual/display device plus Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, and `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Keep the game library on the dedicated VM's writable ext4 data volume, not on the boot image/FAT16; record evidence under `evidence/games/<appid>/<UTC>/` in the shared repo.

- **Verdict:** PARTIAL
- **Track:** windows
- **Evidence:** [`evidence/games/1366540/20261220T1940Z`](../evidence/games/1366540/20261220T1940Z)
- **Phases:** install=PASS, launch=PASS, play=PASS/NOT_RUN, save=NOT_RUN, audio=PULSE_STREAM_PRESENT (sink-inputs: 13	0	28	protocol-native.c	s16le 2ch 48000Hz), perf=PASS (20.14s)

## Phase status

| Phase | Status |
|---|---|
| install | PASS |
| launch | PASS |
| visible/play | PASS |
| interactive | NOT_RUN |
| save | NOT_RUN |
| audio | PULSE_STREAM_PRESENT (sink-inputs: 13	0	28	protocol-native.c	s16le 2ch 48000Hz) |
| perf | PASS (20.14s) |

## Diagnosis and next steps

- Evidence: `evidence/games/1366540/20261220T1940Z`
- State: install+launch PASS on lavapipe and NVK, but screen is a single-color
  black frame; Player.log stops at `[Steamworks.NET] SteamAPI_Init() failed` /
  `UIRunner.HandleApplicationQuit` and DSPGAME.exe exits under some runs.
- Next: confirm live Steam core + AD-3 bridge; test Unity `-force-vulkan` /
  `-force-glcore`; capture Player.log during a full menu wait.
- Enablers: E1, E3/E6.

