# 1244090 — Sea of Stars: Sunset Edition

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

