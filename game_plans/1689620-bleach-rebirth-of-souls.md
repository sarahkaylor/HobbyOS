# 1689620 — BLEACH Rebirth of Souls

## Dedicated VM and software GPU policy

- **Dedicated HobbyOS VM:** create your own HobbyOS VM named `bleach-rebirth-of-souls` for the duration of this game's work. Do not run this game on VM 214 or share a VM with another game/agent. Clone the current VM 214 baseline disk/config (new VMID, own writable ext4 game data volume), snapshot before changes, and stop/remove the dedicated VM after capturing evidence.
- **Software GPU only:** do not attach or pass through a hardware GPU (no hostpci/GPU passthrough, no NVK/nouveau hardware ICD). Use a virtual/display device plus Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, and `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Keep the game library on the dedicated VM's writable ext4 data volume, not on the boot image/FAT16; record evidence under `evidence/games/<appid>/<UTC>/` in the shared repo.

- **Verdict:** BLOCKED (external)
- **Track:** windows
- **Evidence:** [`evidence/games/1689620/20261220T2225Z`](../evidence/games/1689620/20261220T2225Z)
- **Phases:** install=PASS, launch=FAIL, play=FAIL/NOT_RUN, save=NOT_RUN, audio=PULSE_STREAM_PRESENT (sink-inputs: 95	0	52	protocol-native.c	s16le 2ch 48000Hz), perf=MISSING

## Phase status

| Phase | Status |
|---|---|
| install | PASS |
| launch | FAIL |
| visible/play | FAIL |
| interactive | NOT_RUN |
| save | NOT_RUN |
| audio | PULSE_STREAM_PRESENT (sink-inputs: 95	0	52	protocol-native.c	s16le 2ch 48000Hz) |
| perf | MISSING |

## Blocker

EasyAntiCheat CDN rejects the Linux module request with HTTP 403 (`Curl Code: 403`); the bootstrapper falls back to launching with null client, result code 506, and no game process starts. Per Sarah, anti-cheat-blocked titles are skipped going forward.

## Evidence

- `evidence/games/1689620/20261220T2225Z/blocker-eac.txt` (raw `anticheatlauncher.log`)
- `verdict.json` has the validated `blockers` entry.

## Retest trigger

EAC serves a valid module for this title to the HobbyOS/Wine environment without HTTP 403 refusal. Do not bypass anti-cheat.
