# 1366540 — Dyson Sphere Program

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

