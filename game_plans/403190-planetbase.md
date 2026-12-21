# 403190 — Planetbase

- **Verdict:** PARTIAL
- **Track:** windows
- **Evidence:** [`evidence/games/403190/20261220T2210Z`](../evidence/games/403190/20261220T2210Z)
- **Phases:** install=PASS, launch=NOT_RUN, play=NOT_RUN/NOT_RUN, save=NOT_RUN, audio=MISSING, perf=MISSING

## Phase status

| Phase | Status |
|---|---|
| install | PASS |
| launch | NOT_RUN |
| visible/play | NOT_RUN |
| interactive | NOT_RUN |
| save | NOT_RUN |
| audio | MISSING |
| perf | MISSING |

## Diagnosis and next steps

- Evidence: `evidence/games/403190/20261220T2210Z`
- State: install PASS; PE32 executable; HobbyOS Wine is x86_64-only; Debian Wine
  10 win32 prefix hangs (`Bad file descriptor`).
- Next: only unblocked by E2 Wine `--enable-archs=i386,x86_64`; otherwise record
  as accepted out-of-scope.
- Enablers: E2.

