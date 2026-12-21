# 1151640 — Horizon Zero Dawn™ Complete Edition

- **Verdict:** PARTIAL
- **Track:** windows
- **Evidence:** [`evidence/games/1151640/20261221T0425Z`](../evidence/games/1151640/20261221T0425Z)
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

- Evidence: `evidence/games/1151640/20261221T0425Z`
- State: install PASS; launch wrapper lvp + vkd3d overrides; no frame yet.
- Next: one run with NVK ICD + `VKD3D_DEBUG=warn` + `WINEDEBUG=+seh`; capture
  crash/exit line before tuning flags.
- Enablers: E3.

