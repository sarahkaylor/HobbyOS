# 1689620 — BLEACH Rebirth of Souls

- **Verdict:** BLOCKED (external)
- **Track:** windows
- **Evidence:** [`evidence/games/1689620/20261220T2225Z`](../evidence/games/1689620/20261220T2225Z)
- **Phases:** install=PASS, launch=FAIL, play=FAIL/NOT_RUN, save=NOT_RUN, audio=PULSE_STREAM_PRESENT (sink-inputs: 95	0	52	protocol-native.c	s16le 2ch 48000Hz), perf=MISSING

## Phase status

| Phase | Status |
|---|---|
| install | PASS |
| launch | FAIL |
| visible/play | FAIL |
| interactive | NOT_RUN |
| save | NOT_RUN |
| audio | PULSE_STREAM_PRESENT (sink-inputs: 95	0	52	protocol-native.c	s16le 2ch 48000Hz) |
| perf | MISSING |

## Blocker

EasyAntiCheat CDN rejects the Linux module request with HTTP 403 (`Curl Code: 403`); the bootstrapper falls back to launching with null client, result code 506, and no game process starts. Per Sarah, anti-cheat-blocked titles are skipped going forward.

## Evidence

- `evidence/games/1689620/20261220T2225Z/blocker-eac.txt` (raw `anticheatlauncher.log`)
- `verdict.json` has the validated `blockers` entry.

## Retest trigger

EAC serves a valid module for this title to the HobbyOS/Wine environment without HTTP 403 refusal. Do not bypass anti-cheat.
