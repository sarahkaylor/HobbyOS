# 1716740 — Starfield

- **Verdict:** PARTIAL
- **Track:** windows
- **Evidence:** [`evidence/games/1716740/20261221T1757Z`](../evidence/games/1716740/20261221T1757Z)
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

- Evidence: `evidence/games/1716740/20261221T1757Z`
- State: install PASS; launch FAIL no frame; executable has `.bind`; with live
  Steam core process stayed alive >110 s but no window/log under `WINEDEBUG=-all`.
- Next: park behind E1; run `+seh` once with Steam core to confirm clean
  `ExitProcess`; check SteamStub error string after bridge.
- Enablers: E1.

