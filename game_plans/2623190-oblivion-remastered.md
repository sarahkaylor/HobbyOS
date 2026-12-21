# 2623190 — The Elder Scrolls IV: Oblivion Remastered

- **Verdict:** PARTIAL
- **Track:** windows
- **Evidence:** [`evidence/games/2623190/20261221T1804Z`](../evidence/games/2623190/20261221T1804Z)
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

- Evidence: `evidence/games/2623190/20261221T1804Z`
- State: install PASS; launch FAIL no frame; `OblivionRemastered-Win64-Shipping.exe`
  has `.bind`.
- Next: park behind E1; verify with bridge; then D3D12 Agility/SM6 path.
- Enablers: E1, E3.

