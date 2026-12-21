# 1983260 — Dungeons of Hinterberg

- **Verdict:** PARTIAL
- **Track:** windows
- **Evidence:** [`evidence/games/1983260/20261220T2025Z`](../evidence/games/1983260/20261220T2025Z)
- **Phases:** install=PASS, launch=PASS, play=PASS/NOT_RUN, save=NOT_RUN, audio=SILENT (PulseAudio running with null sink only; QEMU audiodev none), perf=PASS (92.43s)

## Phase status

| Phase | Status |
|---|---|
| install | PASS |
| launch | PASS |
| visible/play | PASS |
| interactive | NOT_RUN |
| save | NOT_RUN |
| audio | SILENT (PulseAudio running with null sink only; QEMU audiodev none) |
| perf | PASS (92.43s) |

## Diagnosis and next steps

- Evidence: `evidence/games/1983260/20261220T2025Z`
- State: install+launch PASS first frame ~92 s; Player.log stops after
  `DebugConfig:Load()` missing-script warnings; stuck on Curve/Microbird splash;
  clean saved profile did not change; `winegstreamer.so` borrowed from Debian Wine 10 caused a launch
  failure and was removed; retest only after Wine 11 is rebuilt with GStreamer.
- Next: relaunch with gstreamer; try `WINEDLLOVERRIDES="windows.gaming.input=d;xinput9_1_0=d"`;
  inspect thread states.
- Enablers: E2, E7.

