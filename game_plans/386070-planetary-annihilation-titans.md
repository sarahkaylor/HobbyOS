# 386070 — Planetary Annihilation: TITANS

- **Verdict:** PARTIAL
- **Track:** native
- **Evidence:** [`evidence/games/386070/20261220T2155Z`](../evidence/games/386070/20261220T2155Z)
- **Phases:** install=PASS, launch=PASS, play=PASS/PASS, save=NOT_RUN, audio=PULSE_STREAM_PRESENT (sink-inputs: 97	0	52	protocol-native.c	s16le 2ch 48000Hz), perf=PASS (30.55s)

## Phase status

| Phase | Status |
|---|---|
| install | PASS |
| launch | PASS |
| visible/play | PASS |
| interactive | PASS |
| save | NOT_RUN |
| audio | PULSE_STREAM_PRESENT (sink-inputs: 97	0	52	protocol-native.c	s16le 2ch 48000Hz) |
| perf | PASS (30.55s) |

## Diagnosis and next steps

- Evidence: `evidence/games/386070/20261220T2155Z`
- State: install + launch PASS; play gate PASS is a **false positive** (fatal
  `Could not contact Steam client`, error `sage`). With live Steam core it gets
  past `sage` to CEF init/`ClientInterface constructed`, then stalls with
  `KMS: DRM_IOCTL_MODE_CREATE_DUMB failed: Inappropriate ioctl for device`; X
  window exists at 1280x720 but blank. `--cef-paint` values default/off/interop/
  readback tried; interop/readback no UI.
- Next: inspect `PAWebViewHelper` `chrome_debug.log`; try CEF/Chromium flags
  disabling GPU/DRM (`--disable-gpu`, ozone x11/headless, `--use-gl=swiftshader`)
  or add minimal `nv_drm` dumb-buffer KMS stub.
- Enablers: E5.

