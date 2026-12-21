# Per-game plans for remaining PARTIAL titles

One page per game: current evidence, diagnosis, next experiment(s), enabler dependency.
Shared enablers are tracked at the bottom. Verdicts stay owned by `tools/games/gate.sh`.

## Shared enablers

- **E1 — AD-3 Windows Steam bridge**: live Steam client / SteamStub `.bind` titles
  (Starfield, Oblivion, Avowed, NMS, DSP). Validate with `SteamAPI_Init` probe first.
- **E2 — Wine arch rebuild**: `--enable-archs=i386,x86_64` + GnuTLS `secur32` +
  `winegstreamer` + GnuTLS runtime in rootfs/package repo (PE32 titles, Satisfactory
  VC bootstrap, media playback/TLS).
- **E3 — D3D12/SM6**: Agility SDK `D3D12Core.dll` now staged; resolve why
  `Highest Feature Level of D3D12` stays SM5 and `-sm6` stalls pre-RHI.
- **E4 — IA-32 Linux ABI**: SCM_RIGHTS fixed (`380478bc`); still open: top-down
  compat allocator (<4 GiB for mremap/shm/NV DRM), IA-32 vDSO mapping, futex
  timespec32, DRM ioctl struct sizes, rt signal frame selection, personality.
- **E5 — PA CEF/KMS**: `nv_drm` reports `CAP_DUMB_BUFFER=0`, 0 CRTCs/planes;
  CEF `DRM_IOCTL_MODE_CREATE_DUMB` fails; instead of full KMS, try CEF GPU-off /
  software paint flags first.
- **E6 — X11/GL packaging**: rebuilt XHOBBY (MIT-SHM/DRI3) + i386 Mesa Vulkan;
  fold into default rootfs images.
- **E7 — Diagnostics**: hand SIGSEGV dumps for Linux-ABI processes or standing
  `WINEDEBUG=+seh`/DXVK/VKD3D logs in wrappers.

## 203160 — Tomb Raider (native i386)

- Evidence: `evidence/games/203160/20261220T2130Z`
- State: install PASS; launch currently has no Pulse memfd error or S_API failure
  with Steam up, writes `preferences` and exits cleanly (rc=0) in some runs;
  without Steam it stays alive with S_API failure but no window.
- Next: run `bin/TombRaider` under `LD_DEBUG=libs`/Feral logging with Steam up
  (ptrace unavailable in HobbyOS); inspect Feral preferences/crash dir; verify
  `LD_PRELOAD` thread-stack wrapper resolves (include `$GAME/bin` in
  `LD_LIBRARY_PATH` before preload) and fix `MESA_LOADER_DRIVER_OVERRIDE` env.
- Enablers: E4, E6, E2 (i386 packages).

## 275850 — No Man's Sky (SteamStub `.bind`)

- Evidence: `evidence/games/275850/20261220T2120Z`
- State: install PASS; launch exits before frame; log has explicit
  `SteamAPI_Init failed. Either Steam isn't running...` and executable has
  `.bind` SteamStub.
- Next: park behind E1; use as acceptance probe for AD-3 bridge once Steam core
  is stable; capture `+seh` log after bridge.
- Enablers: E1.

## 386070 — Planetary Annihilation: TITANS (native)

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

## 403190 — Planetbase (PE32, out-of-scope by decision)

- Evidence: `evidence/games/403190/20261220T2210Z`
- State: install PASS; PE32 executable; HobbyOS Wine is x86_64-only; Debian Wine
  10 win32 prefix hangs (`Bad file descriptor`).
- Next: only unblocked by E2 Wine `--enable-archs=i386,x86_64`; otherwise record
  as accepted out-of-scope.
- Enablers: E2.

## 526870 — Satisfactory (UE 5.6.1, D3D12)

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

## 1062090 — Timberborn (Unity 6 D3D11)

- Evidence: `evidence/games/1062090/20261220T1915Z`
- State: install+launch PASS via Wine virtual desktop; intro video previously
  `0xc00d36c4`; consent/language dialog ignores all keyboard/mouse input at
  high CPU. `winegstreamer.so` from Debian Wine 10 has now been copied into
  `/CP/WINE` (test pending).
- Next: relaunch after gstreamer module; inspect main-thread futex/wchan and
  test a Win32 click probe in the same desktop; verify `Steam client` message.
- Enablers: E2 (winegstreamer), E7.

## 1151640 — Horizon Zero Dawn (Decima D3D12)

- Evidence: `evidence/games/1151640/20261221T0425Z`
- State: install PASS; launch wrapper lvp + vkd3d overrides; no frame yet.
- Next: one run with NVK ICD + `VKD3D_DEBUG=warn` + `WINEDEBUG=+seh`; capture
  crash/exit line before tuning flags.
- Enablers: E3.

## 1244090 — Sea of Stars (Unity 2022 D3D11)

- Evidence: `evidence/games/1244090/20261220T2000Z`
- State: install PASS; launch PASS earlier but exits/stalls after splash; no
  DXVK fatal captured.
- Next: run with `WINEDEBUG=+seh`, `DXVK_LOG_PATH`, `-force-vulkan` and
  `-force-glcore` A/B; inspect Unity Player.log for missing graphics API.
- Enablers: E6.

## 1366540 — Dyson Sphere Program (Unity 2022 Mono D3D11)

- Evidence: `evidence/games/1366540/20261220T1940Z`
- State: install+launch PASS on lavapipe and NVK, but screen is a single-color
  black frame; Player.log stops at `[Steamworks.NET] SteamAPI_Init() failed` /
  `UIRunner.HandleApplicationQuit` and DSPGAME.exe exits under some runs.
- Next: confirm live Steam core + AD-3 bridge; test Unity `-force-vulkan` /
  `-force-glcore`; capture Player.log during a full menu wait.
- Enablers: E1, E3/E6.

## 1716740 — Starfield (Creation Engine 2, SteamStub `.bind`)

- Evidence: `evidence/games/1716740/20261221T1757Z`
- State: install PASS; launch FAIL no frame; executable has `.bind`; with live
  Steam core process stayed alive >110 s but no window/log under `WINEDEBUG=-all`.
- Next: park behind E1; run `+seh` once with Steam core to confirm clean
  `ExitProcess`; check SteamStub error string after bridge.
- Enablers: E1.

## 1767750 — Wild Life Demo (UE4)

- Evidence: `evidence/games/1767750/20261220T2040Z`
- State: install PASS; launch dies after swapchain creation with no DXVK error;
  Saved/Logs and Crash dirs should contain the actual reason.
- Next: read `Saved/Logs/WildLife*.log`/Crashes; rerun `-log -abslog=` +
  `WINEDEBUG=+seh`; test NVK vs lavapipe.
- Enablers: E3/E7.

## 1903340 — Clair Obscur: Expedition 33 (UE5 D3D12)

- Evidence: `evidence/games/1903340/20261221T0354Z`
- State: install PASS; launch FAIL after ~210-230 s PSO compile; vkd3d-proton
  `Unhandled sample count 0`; possible null-deref SIGDUMP in serial.
- Next: compare `-d3d11`; capture `VKD3D_DEBUG=warn` + `WINEDEBUG=+seh`;
  check whether sample-count 0 is from MSAA resource creation before pipeline.
- Enablers: E3, E7.

## 1983260 — Dungeons of Hinterberg (Unity)

- Evidence: `evidence/games/1983260/20261220T2025Z`
- State: install+launch PASS first frame ~92 s; Player.log stops after
  `DebugConfig:Load()` missing-script warnings; stuck on Curve/Microbird splash;
  clean saved profile did not change; `winegstreamer.so` just copied in (pending
  retest).
- Next: relaunch with gstreamer; try `WINEDLLOVERRIDES="windows.gaming.input=d;xinput9_1_0=d"`;
  inspect thread states.
- Enablers: E2, E7.

## 2457220 — Avowed (UE5 D3D12, SteamStub `.bind`)

- Evidence: `evidence/games/2457220/20261221T0440Z`
- State: install PASS; bootstrap spawned
  `Alabama/Binaries/Win64/Avowed-Win64-Shipping.exe` (`.bind`) and both exited.
- Next: park behind E1; when Steam bridge exists run `+seh` and check UE log.
- Enablers: E1, E3.

## 2623190 — Oblivion Remastered (UE5 D3D12, SteamStub `.bind`)

- Evidence: `evidence/games/2623190/20261221T1804Z`
- State: install PASS; launch FAIL no frame; `OblivionRemastered-Win64-Shipping.exe`
  has `.bind`.
- Next: park behind E1; verify with bridge; then D3D12 Agility/SM6 path.
- Enablers: E1, E3.
