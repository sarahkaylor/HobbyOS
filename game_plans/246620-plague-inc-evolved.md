# 246620 — Plague Inc: Evolved

- **Verdict:** PASS
- **Track:** native
- **Evidence:** [`evidence/games/246620/20261220T0708Z`](../evidence/games/246620/20261220T0708Z)
- **Phases:** install=PASS, launch=PASS, play=PASS/PASS, save=PASS, audio=SILENT (PulseAudio running with null sink only; QEMU audiodev none), perf=PASS (3.96s)

## Phase status

| Phase | Status |
|---|---|
| install | PASS |
| launch | PASS |
| visible/play | PASS |
| interactive | PASS |
| save | PASS |
| audio | SILENT (PulseAudio running with null sink only; QEMU audiodev none) |
| perf | PASS (3.96s) |

## Status

Full gate PASS recorded in the evidence directory (install, launch, play, save, audio, perf). Keep this title as a regression guard; re-run its gate only after Steam/Wine/X11/GPU/kernel changes that could affect it. See `docs/games-report.md` and the `hobbyos-game-compat` skill for the verified recipe.

## Guardrails

- Do not modify game files or downgrade the recorded wrapper/config without a fresh evidence directory.
- Re-run `tools/games/gate.sh --appid 246620 --phase <phase> --evidence <new UTC dir>` after relevant platform changes.

## Evidence inspection

- Verdict: `evidence/games/246620/20261220T0708Z/verdict.json`
- Keep serial.log, screenshots, replay.jsonl, manifest.json and verdict.json together.
