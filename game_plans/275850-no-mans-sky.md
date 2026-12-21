# 275850 — No Man's Sky

- **Verdict:** PARTIAL
- **Track:** windows
- **Evidence:** [`evidence/games/275850/20261220T2120Z`](../evidence/games/275850/20261220T2120Z)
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

- Evidence: `evidence/games/275850/20261220T2120Z`
- State: install PASS; launch exits before frame; log has explicit
  `SteamAPI_Init failed. Either Steam isn't running...` and executable has
  `.bind` SteamStub.
- Next: park behind E1; use as acceptance probe for AD-3 bridge once Steam core
  is stable; capture `+seh` log after bridge.
- Enablers: E1.

