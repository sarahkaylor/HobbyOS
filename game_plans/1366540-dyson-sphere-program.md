# 1366540 — Dyson Sphere Program

## Dedicated VM and software GPU policy

- **Dedicated HobbyOS VM:** create your own HobbyOS VM named `dyson-sphere-program` for the duration of this game's work. Do not run this game on VM 214 or share a VM with another game/agent. Clone the current VM 214 baseline disk/config (new VMID, own writable ext4 game data volume), snapshot before changes, and stop/remove the dedicated VM after capturing evidence.
- **Software GPU only:** do not attach or pass through a hardware GPU (no hostpci/GPU passthrough, no NVK/nouveau hardware ICD). Use a virtual/display device plus Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, and `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Keep the game library on the dedicated VM's writable ext4 data volume, not on the boot image/FAT16; record evidence under `evidence/games/<appid>/<UTC>/` in the shared repo.

- **Verdict:** PARTIAL
- **Track:** windows
- **Evidence:** [`evidence/games/1366540/20261222T004932Z`](../evidence/games/1366540/20261222T004932Z) (dedicated VM 2366540, software GPU; previous VM 214 bundle `20261220T1940Z` not present on this workstation); diagnostics in `evidence/games/1366540/20261222T0500Z`
- **Phases:** install=PASS, launch=PASS (first frame 11.32s = Unity splash), play=FAIL (static splash, 0 distinct frames), save=NOT_RUN, audio=SILENT (PulseAudio null sink only; QEMU audiodev none), perf=PASS (11.32s)

## Phase status

| Phase | Status |
|---|---|
| install | PASS |
| launch | PASS |
| visible/play | FAIL (stays on the Unity "Made with Unity" splash while loading on a cold page cache; once warm it reaches Steamworks init and self-quits on `SteamAPI_Init() failed` — no menu) |
| interactive | NOT_RUN |
| save | NOT_RUN |
| audio | SILENT (PulseAudio running with null sink only; QEMU audiodev none) |
| perf | PASS (11.32s) |

## Diagnosis and next steps

- Evidence: `evidence/games/1366540/20261222T004932Z` (see `diagnosis.md` there).
- State (2026-12-22, dedicated VM 2366540, llvmpipe/lavapipe, no GPU passthrough):
  install PASS (16 checks); launch PASS with a **real rendered frame** (Unity "Made with
  Unity" splash). The old black-screen stall after `<RI> Initialized touch support` was
  a **Wine critical-section deadlock triggered by audio init**: with default
  `mmdevapi → winealsa`, main thread 0024 waits on CS `0x10B003E640` held by 0180 and
  vice versa (`RtlpWaitForCriticalSection ... blocked by 0180` / reverse). Disabling
  `mmdevapi` in `WINEDLLOVERRIDES` (FMOD falls back to emulated no-sound output) removes
  the deadlock and lets the game reach the splash.
- `-force-glcore` and `-force-vulkan` are NOT viable for this build: both log "Forced
  GfxDevice '<X>' was not built from editor, shaders will not be available" /
  `InitializeEngineGraphics failed` and show an in-game Error dialog. D3D11 via DXVK is
  the only built renderer path.
- **Corrected (2026-12-22T04:50Z, Mono runtime trace): the post-splash "stall" is a
  cold-load symptom, not a deadlock.** With a cold guest page cache the game shows the
  Unity splash and takes 20–40+ min to pull its ~4.9 GB working set through the COW
  qcow2 overlay (few MB/s; RSS 1.0 → 4.9 GB, splash bytes static). Once warm, launch →
  `[Steamworks.NET] SteamAPI_Init() failed` → `UIRunner.HandleApplicationQuit()` → clean
  exit takes ~50–70 s (5 consecutive warm launches). `MONO_LOG_LEVEL=debug
  MONO_LOG_MASK=all` shows the full managed bootstrap (`GlobalObject::Initialize` in
  Assembly-CSharp: PARTNER, GameConfig, HighStopwatch/DeepProfiler
  `QueryPerformanceFrequency`, Localization, Resources.Load, ComputeBuffer,
  ReadVersionList) and then `steam_api64.dll` load + `SteamAPI_Init`. Evidence:
  `evidence/games/1366540/20261222T0500Z/` (`diagnosis.md`, `Player.mono-log.log`,
  `dxvk-stdout.log`).
- **Remaining HobbyOS blocker (Steamworks init):** `SteamAPI_Init() failed` with
  `UIRunner.HandleApplicationQuit()`; the game does not show a menu without a reachable
  Steam. `steam_api64.dll` (shipped in `DSPGAME_Data/Plugins/x86_64`) loads, but there
  is no Steam client bridge. Play phase in the 004932Z gate run: 307 s alive, 16 inputs,
  serial clean, 0 distinct screenshots (all identical splash).
- **Shared enabler E1 still required:** HobbyOS Wine 11.0 has no `lsteamclient.dll` PE
  builtin for `steamclient64` and upstream ntdll has no `steamclient64 → lsteamclient`
  redirect (Proton-only loader patch). DSP exits on `SteamAPI_Init() failed`; a Linux
  Steam client alone cannot satisfy a Windows Steamworks title without this bridge.
  Steam startup on the software VM is also very slow/unstable (`Verifying installation...`
  loop, webhelper crash/reexec; appmanifest 1169040/294100 pins applied per prior notes).
  On the guest, Proton's `lsteamclient.dll` + `steam.exe` from `/home/hobby/pbridge`
  were installed as builtins + prefix files (not yet exercised with a logged-in client).
- Next: (1) build E1 (`lsteamclient` PE+unix + loader redirect) and validate with a
  `SteamAPI_Init` probe; (2) get the Linux Steam client past the update-UI verify loop
  and logged in (AutoLogin=1 is set for joekaylor); (3) then rerun play with a scripted
  New Game + save path under
  `AppData/LocalLow/Youthcat Studio/Dyson Sphere Program/save` and run save phase.
- Enablers: E1, E2, E6/E7.

## Execution attempt — 2026-12-22T00:20Z–02:40Z (dedicated VM 2366540)

- VM `dyson-sphere-program`, VMID 1000000+1366540 = **2366540** on c2: 16 vCPU / 32 GiB
  hugepages / q35+OVMF / virtio-sound (audiodev none) / virtio-tablet / vga std, **no
  hostpci**; qcow2 COW overlay `hobbyos-root.qcow2` on VM 214's `hobbyos-512g.raw`
  (internal snapshot `baseline`), own copy of `/EXT` raw, own MAC `BC:24:11:36:65:40`,
  DHCP IP 192.168.0.223, diag `http://192.168.0.223:9999`. VM 214 only read (config + diag
  probes); never started/stopped/reconfigured. Details: evidence `vm-record.md`.
- Fresh evidence `evidence/games/1366540/20261222T004932Z/`: install PASS (16 checks,
  190 s; NAS `/mnt/fast/games` mounted read-only over NFS on the workstation, inventory
  regenerated 31 apps), launch PASS (`--method
  direct`, `--direct "/home/hobby/.local/bin/run-dsp-llvmpipe.sh -screen-fullscreen 1
  -screen-width 1920 -screen-height 1080"`, first frame 11.32 s, 00_launch.png = Unity
  splash; serial clean), play FAIL (300 s, 0 distinct pairs, serial clean), save NOT_RUN.
  `e2fsck.txt` = patched host_e2fsck (qemu-nbd on qcow2) rc=0 after offline `e2fsck -fy`.
- Guest-side workarounds used for the run (not in git): `run-dsp-llvmpipe.sh` wrapper
  (`WINEDLLOVERRIDES="d3d11=n;dxgi=n;d3d10core=n;mmdevapi=d"`, llvmpipe GL, lvp ICD);
  appmanifest 1169040→StateFlags 4/TargetBuildID 27112537/AutoUpdateBehavior 1 and
  294100→StateFlags 4/TargetBuildID 27117547/AutoUpdateBehavior 1; offline `e2fsck -fy`
  on the overlay (hard-killed Wine runs left bitmap/free-count errors, rc 4 → 0).
- Workstation/tooling changes for the integrator: (a) access — c2 root SSH key is only on
  the Mac (`sarahpc:~/.ssh/id_rsa4096_strix_general`); copied to this box as
  `~/.ssh/id_rsa4096_c2` + `Host c2 c2.localdomain 192.168.0.19` in `~/.ssh/config`;
  NAS `/mnt/fast` NFS-mounted read-only from 192.168.5.112:/mnt/Flash/storageds (games
  library); `evidence/games/inventory.json` regenerated (31 apps = 25 games + 6 tools;
  includes 2899050). (b) `tools/games/run_game.py` `host_e2fsck`: qemu-nbd fallback when
  `losetup -r -P` cannot expose partition 2 (qcow2/COW overlay disks) — needed by the
  per-game VM policy; no other shared platform source touched. (c) The VM was stopped
  and removed (`qm destroy 2366540 --purge`; images under
  `/mnt/pve/c2flash/images/2366540/` removed) after evidence capture.
- No PASS/BLOCKED-external verdict was reached: the remaining blocker is the HobbyOS-side
  Steamworks bridge (E1), not an external service refusal.

## Diagnosis run — 2026-12-22T04:00Z–05:00Z (VM 2366540; no gate rerun; VM stopped then destroyed after evidence capture, 2026-12-23T05:00Z)

- The dedicated VM 2366540 was stopped (snapshot `baseline` kept) after each probe round and
  finally removed (`qm destroy 2366540 --purge --destroy-unreferenced-disks 1`) once no
  further per-game step was possible. Recreate identically from the VM 214 baseline COW
  clone + NAS install (~4 min); note the Steam client update to 1797911173 and the
  `Software\Valve\Steam` registry and prefix edits lived only in that overlay.

- `MONO_LOG_LEVEL=debug MONO_LOG_MASK=all` run: full startup trace in
  `evidence/games/1366540/20261222T0500Z/Player.mono-log.log`; the game goes splash scene
  load → `GlobalObject::Initialize` (Assembly-CSharp; HighStopwatch + DeepProfiler
  `QueryPerformanceFrequency`, Localization, Resources.Load, ComputeBuffer) →
  `steam_api64.dll` load → `SteamAPI_Init() failed` → `UIRunner.HandleApplicationQuit()`
  → normal shutdown (1658 mono-log lines). `dxvk-stdout.log` has the DXVK device/swapchain
  lines (llvmpipe, 1920x1080, 4 images, 165 cached shaders).
- Timing: cold page cache 20–40+ min to load ~4.9 GB (why earlier play-phase snapshots
  were all the same splash); 5 warm launches each ~50–70 s from launch to self-quit.
  DXVK cache removal did not change the warm timing. A SIGSEGV poke during the cold load
  was followed by the run completing normally (not needed — cold boot without signal
  behaves the same).
- Steam client: `/usr/local/bin/hobbyos-launch-steam` starts `steamrt64/steam` +
  `-child-update-ui`, but update UI stays on `Verifying installation...` (no webhelper
  log update); `loginusers.vdf` has joekaylor/AutoLogin=1/RememberPassword=1.
- Steam client, 05:04Z boot (`evidence/games/1366540/20261222T0500Z/steam-client-attempt.md`):
  session services took ~7 min on boot (slow `chown -R` over the Steam tree) and before
  the session D-Bus/env existed the SteamRT re-exec died (`Can't find session bus`);
  with the env sourced + llvmpipe overrides and `-noverifyfiles -skipsystemcheck` the
  verify loop is skipped (`Verification skipped`) and the client comes up: Steam window
  at 05:24:45, **auto-login OK** 05:27:13 (`[Logged On] RecvMsgClientLogOnResponse() :
  'OK'`, U:1:63087596). It then hits the known software-GPU crash: CEF GPU process exit +
  `Segmentation fault` (05:27:16), `std::bad_function_call` → `ReexecSteamLinux: exiting`
  at 05:28:16 — i.e. the client lives ~1 min after logon. DSP was not launched in that
  boot (page cache cold again, ~20–40 min load).
- Race test 2026-12-23T03:26Z (`evidence/games/1366540/20261223T0326Z/race-attempt.md`):
  Steam installed a pending update (client 1797451042 → 1797911173, ~11 min
  `Extracting package...`), logged on 03:40:21; a guest watcher fired the `steam.exe`
  bridge DSP launch at `[Logged On]` (03:40:25, warm page cache → `UnloadTime` in
  seconds). The Steam client died **11–20 s after logon** this time
  (`stalled cross-thread pipe` → `clientdll/steamclient.cpp (892)` → CEF
  `frame_impl.cc(819) BROWSER_FRAME_DISCONNECT` → `ReexecSteamLinux: exiting` 03:40:41),
  so DSP still ended on `SteamAPI_Init() failed`. `user.reg` still has no Valve Steam
  keys (bridge `steamclient_init_registry` fails without a live connection), and the
  `+loaddll` trace shows the game never loads `steamclient64.dll` — the copies of
  `lsteamclient.dll` as `steamclient64.dll`/`steamclient.dll` (+ `.so` in
  `x86_64-unix`) do not by themselves wire the bridge.
- Wiring probe 2026-12-23T03:44Z (`evidence/games/1366540/20261223T0326Z/wiring-probe.md`):
  with `HKCU`/`HKLM Software\Valve\Steam` set to `SteamClientDll64` = the system32
  `steamclient64.dll` etc., a `+reg,+loaddll` warm run shows the SDK *reads* those
  values and `ActiveProcess\pid` (written by the bridge) but then returns false
  without ever `LoadLibrary`-ing `steamclient64.dll`. A `rundll32` probe proves Wine
  loads our `steamclient64.dll` builtin fine and `CreateInterface` executes (the
  `Steam_*` legacy exports are stubs). So manual registry is not enough — E1 still
  needs the loader redirect / live-client `steamclient_init_registry` setup.
- Flags test 2026-12-23T04:53Z (`evidence/games/1366540/20261223T0326Z/steam-flags-0453Z.md`):
  `-cef-disable-gpu -cef-disable-gpu-compositing` removes the `viz_main_impl` GPU
  process exit lines but not the crash — logon 3.5 min after launch, then
  `std::bad_function_call` → `ReexecSteamLinux: exiting` ~18 s after `[Logged On]`.
- Guest files added: `/CP/WINE/lib/wine/x86_64-windows/lsteamclient.dll`,
  `~/.wine-au2/drive_c/windows/system32/{lsteamclient.dll,steam.exe}`,
  `~/.wine-au2/drive_c/Program Files (x86)/Steam/{lsteamclient.dll,steam.exe}` (from
  `/home/hobby/pbridge`); DXVK cache `.bak` backups in `.../AppData/Local/dxvk/`.
