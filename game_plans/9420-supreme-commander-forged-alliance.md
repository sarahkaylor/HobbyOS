# 9420 — Supreme Commander: Forged Alliance

- **Verdict:** INCOMPLETE
- **Track:** windows
- **Evidence:** —
- **Phases:** install=NOT_RUN, launch=NOT_RUN, play=NOT_RUN/NOT_RUN, save=NOT_RUN, audio=MISSING, perf=MISSING

## Phase status

| Phase | Status |
|---|---|
| install | NOT_RUN |
| launch | NOT_RUN |
| visible/play | NOT_RUN |
| interactive | NOT_RUN |
| save | NOT_RUN |
| audio | MISSING |
| perf | MISSING |

## Status

No evidence bundle yet; this is one of the 32-bit PE32 titles recorded as out of scope by the user’s decision.

## Plan if scope is reopened

- Rebuild Wine with `--enable-archs=i386,x86_64` (E2) and add i386 PE support to the default Wine runtime and package repo.
- Then run gate install/launch/play/save in a fresh `evidence/games/9420/<UTC>/` directory.
