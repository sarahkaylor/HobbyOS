# 203160 — Tomb Raider

- **Verdict:** PARTIAL
- **Track:** native
- **Evidence:** [`evidence/games/203160/20261220T2130Z`](../evidence/games/203160/20261220T2130Z)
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

- Evidence: `evidence/games/203160/20261220T2130Z`
- State: install PASS; launch currently has no Pulse memfd error or S_API failure
  with Steam up, writes `preferences` and exits cleanly (rc=0) in some runs;
  without Steam it stays alive with S_API failure but no window.
- Next: run `bin/TombRaider` under `LD_DEBUG=libs`/Feral logging with Steam up
  (ptrace unavailable in HobbyOS); inspect Feral preferences/crash dir; verify
  `LD_PRELOAD` thread-stack wrapper resolves (include `$GAME/bin` in
  `LD_LIBRARY_PATH` before preload) and fix `MESA_LOADER_DRIVER_OVERRIDE` env.
- Enablers: E4, E6, E2 (i386 packages).

