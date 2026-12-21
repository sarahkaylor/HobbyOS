# 526870 — Satisfactory

- **Verdict:** PARTIAL
- **Track:** windows
- **Evidence:** [`evidence/games/526870/20261221T0306Z`](../evidence/games/526870/20261221T0306Z)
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

- Evidence: `evidence/games/526870/20261221T0306Z`
- State: install PASS; `global.ucas/utoc` verified vanilla; D3D12Core Agility SDK
  now staged and log reports `Max supported Feature Level 12_0, shader model 6.7`
  but selects `Highest Feature Level of D3D12: SM5`, loads 3657-shader Global
  library and fatals `Missing global shader FMoveWholeIndirectionTextureCS`.
  `-sm6` stalls before RHI logging; `-vulkan` stalls at RHI init; Engine.ini/
  StagedBuild SM6 settings ignored; renamed project root still logs
  `Running engine for game: FactoryGameSteam`.
- Next: instrument `-sm6` stall (thread state/vkd3d debug, test vkd3d without
  NVK/lavapipe), compare a clean Proton/SM6 trace, and check whether the
  3657-shader library is actually SM5-only due target config inside pak.
- Enablers: E3.

