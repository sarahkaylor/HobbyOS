# 1062090 — Timberborn

- **Verdict:** PARTIAL
- **Track:** windows
- **Evidence:** [`evidence/games/1062090/20261220T1915Z`](../evidence/games/1062090/20261220T1915Z)
- **Phases:** install=PASS, launch=PASS, play=PASS/NOT_RUN, save=NOT_RUN, audio=PULSE_STREAM_PRESENT (sink-inputs: 60	0	52	protocol-native.c	s16le 2ch 48000Hz), perf=PASS (4.01s)

## Phase status

| Phase | Status |
|---|---|
| install | PASS |
| launch | PASS |
| visible/play | PASS |
| interactive | NOT_RUN |
| save | NOT_RUN |
| audio | PULSE_STREAM_PRESENT (sink-inputs: 60	0	52	protocol-native.c	s16le 2ch 48000Hz) |
| perf | PASS (4.01s) |

## Diagnosis and next steps

- Evidence: `evidence/games/1062090/20261220T1915Z`
- State: install+launch PASS via Wine virtual desktop; intro video previously
  `0xc00d36c4`; consent/language dialog ignores all keyboard/mouse input at
  high CPU. Debian Wine 10 `winegstreamer.so` was tested and proved ABI-incompatible
  with Wine 11 (DoH launch failed); removed. Build GStreamer support into the Wine 11 rebuild.
- Next: relaunch after gstreamer module; inspect main-thread futex/wchan and
  test a Win32 click probe in the same desktop; verify `Steam client` message.
- Enablers: E2 (winegstreamer), E7.

