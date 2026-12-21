# 945360 — Among Us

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
