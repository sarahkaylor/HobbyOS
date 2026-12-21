# 1767750 — Wild Life Demo

- **Verdict:** PARTIAL
- **Track:** windows
- **Evidence:** [`evidence/games/1767750/20261220T2040Z`](../evidence/games/1767750/20261220T2040Z)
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

- Evidence: `evidence/games/1767750/20261220T2040Z`
- State: install PASS; launch dies after swapchain creation with no DXVK error;
  Saved/Logs and Crash dirs should contain the actual reason.
- Next: read `Saved/Logs/WildLife*.log`/Crashes; rerun `-log -abslog=` +
  `WINEDEBUG=+seh`; test NVK vs lavapipe.
- Enablers: E3/E7.

