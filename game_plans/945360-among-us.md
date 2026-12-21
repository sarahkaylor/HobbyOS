# 945360 — Among Us

## Dedicated VM and software GPU policy

- **Dedicated HobbyOS VM:** create your own HobbyOS VM named `among-us` for the duration of this game's work. Do not run this game on VM 214 or share a VM with another game/agent. Clone the current VM 214 baseline disk/config (new VMID, own writable ext4 game data volume), snapshot before changes, and stop/remove the dedicated VM after capturing evidence.
- **Software GPU only:** do not attach or pass through a hardware GPU (no hostpci/GPU passthrough, no NVK/nouveau hardware ICD). Use a virtual/display device plus Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, and `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Keep the game library on the dedicated VM's writable ext4 data volume, not on the boot image/FAT16; record evidence under `evidence/games/<appid>/<UTC>/` in the shared repo.

- **Verdict:** PASS
- **Track:** windows
- **Evidence:** [`evidence/games/945360/20261220T0800Z`](../evidence/games/945360/20261220T0800Z)
- **Phases:** install=PASS, launch=PASS, play=PASS/PASS, save=PASS, audio=PULSE_STREAM_PRESENT (sink-inputs: 13	0	10	protocol-native.c	s16le 2ch 48000Hz), perf=PASS (7.32s)

## Phase status

| Phase | Status |
|---|---|
| install | PASS |
| launch | PASS |
| visible/play | PASS |
| interactive | PASS |
| save | PASS |
| audio | PULSE_STREAM_PRESENT (sink-inputs: 13	0	10	protocol-native.c	s16le 2ch 48000Hz) |
| perf | PASS (7.32s) |

## Status

Full gate PASS recorded in the evidence directory (install, launch, play, save, audio, perf). Keep this title as a regression guard; re-run its gate only after Steam/Wine/X11/GPU/kernel changes that could affect it. See `docs/games-report.md` and the `hobbyos-game-compat` skill for the verified recipe.

## Guardrails

- Do not modify game files or downgrade the recorded wrapper/config without a fresh evidence directory.
- Re-run `tools/games/gate.sh --appid 945360 --phase <phase> --evidence <new UTC dir>` after relevant platform changes.

## Evidence inspection

- Verdict: `evidence/games/945360/20261220T0800Z/verdict.json`
- Keep serial.log, screenshots, replay.jsonl, manifest.json and verdict.json together.
