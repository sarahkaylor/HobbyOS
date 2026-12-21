# 1903340 — Clair Obscur: Expedition 33

- **Verdict:** PARTIAL
- **Track:** windows
- **Evidence:** [`evidence/games/1903340/20261221T0354Z`](../evidence/games/1903340/20261221T0354Z)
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

- Evidence: `evidence/games/1903340/20261221T0354Z`
- State: install PASS; launch FAIL after ~210-230 s PSO compile; vkd3d-proton
  `Unhandled sample count 0`; possible null-deref SIGDUMP in serial.
- Next: compare `-d3d11`; capture `VKD3D_DEBUG=warn` + `WINEDEBUG=+seh`;
  check whether sample-count 0 is from MSAA resource creation before pipeline.
- Enablers: E3, E7.

