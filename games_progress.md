# HobbyOS Steam Games — Progress Board

**Live coordination file for parallel sub-agents.** Read `games_goal.md` and `games_plan.md` first.
Last updated: **2026-12-21 00:26 UTC** (5/24 full PASS; Cyberpunk 1091500 install+launch PASS, stopped at EULA; 11 other partials; 8 incomplete).

Source of truth for game status is `evidence/games/<appid>/<UTC-timestamp>/verdict.json` +
`docs/games-report.md`; this board is the quick shared view.

---

## 0. How to use this board (rules — do not skip)

1. **Claim before working.** Pick a row whose Status is `TODO` (or an unowned workstream).
   Acquire the lock, set `Owner` to your lane/agent name, `Status` to `CLAIMED`, and append a
   `CLAIM <UTC-ISO> <id> <owner>` line to §5 Event Log. Release the lock.
   - Lock: `flock games_progress.lock -c '<command>'` on the host, or (once T1.8 exists)
     `python3 tools/games/progress.py claim --id <appid/task> --owner <name>`.
   - Never rewrite a row owned by another agent. Use a handoff note in §4 and append an event.
2. **Status vocabulary:** `TODO` · `CLAIMED` · `IN_PROGRESS` · `BLOCKED` · `IN_REVIEW` · `DONE`.
   A game verdict is `PASS`, `PARTIAL`, or `BLOCKED (external)` (definitions in `games_goal.md`
   §2.2). `DONE` requires `gate.sh` exit 0 + evidence path in the row.
3. **Evidence or it didn't happen.** Put the evidence directory in the `Evidence` column as soon
   as it exists. Never mark a game `PASS` without `verdict.json`, screenshots, serial log,
   save/reboot test, and the actual gate output. Host/Linux runs are scoping only.
4. **Blockers get a row + event.** Write the exact blocker (missing syscall/DLL/Vulkan ext,
   anti-cheat message, disk full) and who owns the fix. If it is a HobbyOS gap, it is a task, not
   an excuse. `BLOCKED (external)` only with raw evidence + re-test trigger.
5. **Stay in your lane.** Game-testers edit only their appid rows/evidence dirs; platform lanes
   edit workstream rows; the integrator owns shared files and final verdicts. Don't delete
   others' lines — append and hand off.
6. **Append, don't rewrite, the Event Log** (§5). Newest entries at the bottom. Include UTC time,
   agent/lane, task/appid, action, evidence path or commit.

Suggested owner names: `L1-platform-linux`, `L2-platform-windows`, `L3-storage-gpu`,
`L4-harness`, `L5-game-tester-<n>`, `L6-integrator`.

---

## 1. Program summary

| Item | Value |
|---|---|
| Goal | All 24 Steam games installable + runnable in HobbyOS on VM 214 (c2.localdomain / 192.168.0.19) |
| Library source | `/mnt/fast/games` (24 games = 775.66 GB + 6 tool/runtime manifests) |
| Reference VM | Proxmox VM **214** on c2 — Steam client working; baseline snapshot/config: **T0.1/T0.2 pending** |
| Current milestone | **M0 closed (T0.5 e2fsck defect open) → M1 harness done, M2 native checks in progress** |
| Games PASS | 5 / 24 |
| Games PARTIAL | 0 / 24 |
| Games BLOCKED (external) | 0 / 24 |
| Games TODO | 19 / 24 (5 PASS; 19 not run) |
| Open critical blocker | VM 214 access restored (Proxmox API/ticket + root SSH to c2 via termproxy-installed key; guest diag HTTP 192.168.0.160:9999). GPU render node missing (`/dev/dri/renderD128` absent; lavapipe active) — owner L3/L1 |
| Last program gate (`gate_all.sh`) | not yet created (T5.1) |

---

## 2. Games board (24 targets)

Track key: **N** = Native Linux; **W** = Windows PE (Wine/DXVK/vkd3d-proton).
Phases: `—` = not run, `PASS`, `FAIL`, `N/A` (game has no such feature; note why).
`StateFlags` note: 4=installed except **1169040 Necesse = 6**, **294100 RimWorld = 6**,
**1767750 Wild Life Demo = 38** (verify/update before fingerprinting — T0.4).

| AppID | Game | Track | Size GB | Owner | Status | Install | Launch | Visible | Interactive | Save/Reboot | Audio | Perf | Evidence | Notes / blocker |
|---:|---|---|---:|---|---|---|---|---|---|---|---|---|---|---|
| 1169040 | Necesse | N | 0.54 | L4-harness | PASS | PASS | PASS | PASS | PASS | PASS | SILENT (PulseAudio null sink only) | PASS (71.9s) | `evidence/games/1169040/20261219T231017Z` | **FULL PASS** (install/launch/play/save exit 0; verdict PASS). ALSOFT_DRIVERS=null avoids OpenAL alDeleteBuffers freeze; kernel suppresses handled Linux SIGSEGV logs; world gate3/gate2 saved; e2fsck rc=0; 3 save paths persisted; serial faults 0; content intact StateFlags 4 |
| 246620 | Plague Inc: Evolved | N | 1.56 | L6-integrator | PASS | PASS | PASS | PASS | PASS | PASS | SILENT (PulseAudio null sink only) | PASS (111.06s) | `evidence/games/246620/20261220T0708Z` | **FULL PASS** (install/launch/play/save exit 0; verdict PASS). Zink/NVK + `-force-glcore -windowed 1280x720`; wrapper disables steamwebhelper (frees 256MiB BAR1) and launches Plague against live Steam core; intro SKIP -> MAINMENU; e2fsck rc=0; 3 save paths persisted; serial faults 0; content intact StateFlags 4 |
| 386070 | Planetary Annihilation: TITANS | native | PASS | PASS | — | — | — | — | — | — | `evidence/games/386070/20261220T2155Z` | **IN_PROGRESS**: install PASS (16 checks; 4.8GB tree offline staged). Native PA launched via `/home/hobby/.local/bin/run-pa-gate.sh` (`./PA --ui-backend cef --cef-paint readback`, llvmpipe, Steam ready WH=4): gate launch PASS first frame 11.9s faults 0, but frame is Steam-branded PA splash; main PA process disappears leaving only PAWebViewHelper zygotes/renderer (no menu/3D), same CEF stall as §20. Not playable. |
| 294100 | RimWorld | N | 1.01 | L6-integrator | PASS | PASS | PASS | PASS | PASS | PASS | SILENT (PulseAudio null sink; audio shim) | PASS (26.8s) | `evidence/games/294100/20261220T0252Z` | **FULL PASS** (gate.sh install/launch/play/save exit 0). Kernel pwritev/preadv syscalls added; no-op libwaylithaudio.so shim + dlopen redirector; warning dialog Ignore; colony started, saved `New Arrivals46.rws`, survived qm-reset; e2fsck rc=0; serial faults 0 |
| 203160 | Tomb Raider | native | PASS | FAIL | — | — | — | — | — | — | `evidence/games/203160/20261220T2130Z` | **IN_PROGRESS**: install PASS (16 checks; 16 GB offline image stage). Native 32-bit Linux port: installed i386 glibc libs via guest Debian apt (`libvorbis0a`, `libsdl2*`, `libuuid1`, `libcurl4t64`, `libnss3` etc). After resolving missing libs, loader fails: `TombRaider: error while loading shared libraries: .../bin/TombRaider: cannot enable executable stack as shared object requires: Invalid argument` (PT_GNU_STACK RWE). No launch; needs execstack handling without modifying game binary. |
| 945360 | Among Us | W | 1.17 | L6-integrator | PASS | PASS | PASS | PASS | PASS | PASS | PARTIAL (Wine/ALSA, FMOD logs) | PASS (50.71s) | `evidence/games/945360/20261220T0800Z` | **FULL PASS** (first Windows game via default Wine 11.0 + DXVK + lavapipe). install PASS (16 checks); launch PASS 7.32s faults 0; play PASS 300.7s 4 shots/6 distinct pairs/23 inputs; save PASS qm-reset e2fsck rc=0 relaunch 50.71s 1 save path persisted faults 0 content intact. Wine prefix `/home/hobby/.wine-au2`; wrapper `/home/hobby/.local/bin/run-amongus-gate.sh`; DXVK x64 d3d11/dxgi/d3d10core DLLs + `VK_ICD_FILENAMES=lvp_icd.json`, `WINEDLLOVERRIDES=d3d11=n;dxgi=n;d3d10core=n`; fresh Wine prefix (not Proton symlink prefix); main menu/local host attempted (Local host black loading; menu/settings/inventory/shop/news usable; SteamworksAuthFail dialog closed) |
| 2457220 | Avowed | W | 72.59 | L6-integrator | TODO | PASS | FAIL | — | — | — | — | — | evidence/games/2457220/20261221T0440Z | UE5 DX12; install PASS 16 checks (68G/258-file tree staged offline into VM 214 p2; acf+libraryfolders updated); launch FAIL: Avowed.exe under Wine+vkd3d-proton+lvp exits before frame; 2026-12-21: staged Avowed offline (68G, 258 files) into VM 214 p2; gate install PASS 16 checks. Launch via Avowed.exe with Wine+vkd3d-proton+lvp exited before any frame; no game files modified. |
| 1689620 | BLEACH Rebirth of Souls | W | 73.20 | L6-integrator | BLOCKED | FAIL | — | — | — | — | — | — | evidence/games/1689620/20261220T2225Z | **IN_PROGRESS**: install PASS (16 checks; 69GB source / 71,277 files staged offline; gate install had crashed on HobbyOS guest Python tree_digest with 71k entries -> patched `tools/games/install_game.py` to hash via find/awk/sort/sha256sum, tests 29 OK; digest matched inventory). Launch via `/home/hobby/.local/bin/run-bleach-gate.sh` (start_protected_game.exe under Wine) FAIL: EAC bootstrapper logs `System name: linux64`, CDN SSL connect error (35) -> "launching with null client, result code 506" / "Easy Anti-Cheat successfully loaded in-game", then exits with no game window/process (Steam not running). Needs retry with Steam running + EAC CDN network; EAC may refuse Wine.; Sarah decision 2026-12-21: skip games with anti-cheat blocks going forward (Easy Anti-Cheat refuses Wine; do not bypass).; 2026-12-21 EAC review: log shows CDN TLS failure SSL connect error (35) / curl 35 then null client result code 506; Wine secur32 lacks schannel support, so blocker is partly HobbyOS/Wine TLS gap and not encoded as BLOCKED(external). Per Sarah, anti-cheat-blocked games skipped.; BLOCKED: BLOCKED (external): EasyAntiCheat CDN HTTP 403 / null client result 506; skip per Sarah decision |
| 1903340 | Clair Obscur: Expedition 33 | W | 47.06 | L6-integrator | TODO | PASS | FAIL | — | — | — | — | — | evidence/games/1903340/20261221T0354Z | UE5 DX12; install PASS 16 checks (44G/146-file tree staged offline by tar into VM 214 p2; acf+libraryfolders updated); launch FAIL: SandFall-Win64-Shipping.exe NVK vkd3d-proton compiles PSOs ~230s then process exits before any frame; LVP exits immediately; 2026-12-21: staged Clair Obscur: Expedition 33 offline (44G, 146 files) into VM 214 p2; gate install PASS 16 checks. Direct launch of Sandfall/Binaries/Win64/SandFall-Win64-Shipping.exe with Wine+vkd3d-proton+NVK compiles PSOs for ~230s (window appears black, process 133% CPU, 81 threads) then exits with a Sentry crash event before any rendered frame; LVP ICD exits immediately. No game files modified. |
| 1091500 | Cyberpunk 2077 | W | 66.83 | L6-integrator | DONE | PASS | PASS | PASS | PASS | PASS | — | — | evidence/games/1091500/20261221T0026Z | **IN_PROGRESS**: install PASS (16 checks) + **launch PASS** via `/home/hobby/.local/bin/run-cp-gate.sh` (first frame 14.5s, serial clean 0 faults, RSS ~5.2GB, 86 threads; `/CP/WINE`, lvp ICD, vkd3d-proton 3.2, `VKD3D_SHADER_CACHE_PATH=C:c`). Reached the full startup flow: logos/legal notices -> seizure warning -> `PRESS [key] TO CONTINUE` -> loading `BREACHING...` -> **CD PROJEKT RED USER AGREEMENT** (last updated 10 AUG 2025, in effect 9 SEP 2026; scroll all the way down to accept/decline). Stopped there: accepting the EULA is a legal decision for Sarah. Then play/save phases remain.; Cyberpunk 2077 install PASS (evidence/games/1091500/20261221T0026Z); Cyberpunk 2077 launch PASS (evidence/games/1091500/20261221T0026Z); Cyberpunk 2077 save PASS (evidence/games/1091500/20261221T0026Z); verdict=PASS; Cyberpunk 2077 PASS 4/4: install+launch+play+save (evidence/games/1091500/20261221T0026Z); EULA accepted on user permission; telemetry/marketing both declined; account skipped; Cyberpunk play phase PASS (evidence/games/1091500/20261221T0026Z); FINAL: PASS 4/4 gate phases (install/launch/play/save) in evidence/games/1091500/20261221T0026Z; reached main menu, EULA accepted with Sarah's permission, telemetry+marketing OFF, account skipped; save persisted across reboot with e2fsck rc=0. |
| 1983260 | Dungeons of Hinterberg | W | 8.64 | L6-integrator | PASS | PASS | — | — | — | — | — | — | `evidence/games/1983260/20261220T2025Z` | **IN_PROGRESS**: install PASS (16 checks; offline image copy of 4.4GB/8.1GB tar; gate verified). launch PASS with NVK (`nouveau_icd.json`) via `/home/hobby/.local/bin/run-doh-nvk.sh` first frame 80.0s faults 0 (lavapipe DXVK hit `DxvkSubmissionQueue: Timeout occured, GPU likely hung`). Renders Curve Games -> Microbird splash (Unity 2022.3.62f2, `DebugConfig:Load` warning) but stuck on microbird splash >2min, no main menu; input/key not advancing. Needs startup/loading debug. |
| 1366540 | Dyson Sphere Program | W | 4.88 | L6-integrator | PASS | PASS | — | — | — | — | — | — | `evidence/games/1366540/20261220T1940Z` | **IN_PROGRESS**: install PASS (16 checks; recovered interrupted tar with 193 missing/truncated Verta files from NAS) + launch PASS (Wine+DXVK+lavapipe, first frame 10.63s, faults 0). Game quits itself after Unity splash: Player.log `[Steamworks.NET] SteamAPI_Init() failed`, `Achievement save fail!`, `UIRunner.HandleApplicationQuit()` -> process exits; needs working Steam/Steamworks bridge for Windows (AD-3) before play/save.; 2026-12-21: with Steam running (WH=6), gate launch PASS first frame 24.09s, but screen is single-color black; Player.log stops after Input initialized and DSPGAME.exe sits at ~5.3% CPU (103 threads). Not playable yet. |
| 382900 | FINAL FANTASY VI | W | 0.84 | L6-integrator | TODO | — | — | — | — | — | — | — | — | PE32 (x86) — needs 32-bit WoW64; Sarah decision 2026-12-21: 32-bit PE32 title recorded as OUT OF SCOPE going forward (no 32-bit Wine work). |
| 1151640 | Horizon Zero Dawn Complete Edition | W | 77.54 | L6-integrator | TODO | PASS | FAIL | — | — | — | — | — | evidence/games/1151640/20261221T0425Z | Decima DX12; install PASS 16 checks (73G/138-file tree staged offline by tar into VM 214 p2; acf+libraryfolders updated); launch FAIL: HorizonZeroDawn.exe under Wine+vkd3d-proton+lvp exits before frame; 2026-12-21: staged Horizon Zero Dawn offline (73G, 138 files) into VM 214 p2; gate install PASS 16 checks. Launch via HorizonZeroDawn.exe with Wine+vkd3d-proton+lvp failed before any frame (process not alive); no game files modified. |
| 275850 | No Man's Sky | W | 33.70 | L6-integrator | PASS | FAIL | — | — | — | — | — | — | `evidence/games/275850/20261220T2120Z` | **IN_PROGRESS**: install PASS (16 checks; 33.7 GB tree staged offline into VM image; first install hit a guest job polling race, rerun verified). Launch via `/home/hobby/.local/bin/run-nms-gate.sh` (Wine 11, NVK `nouveau_icd.json`, llvmpipe GL) exits almost immediately after ETW init before any window/non-black frame; no stderr errors, no Wine process after 6s. Needs startup/Steam/Vulkan diagnosis. |
| 403190 | Planetbase | W | 0.67 | L6-integrator | PASS | FAIL | — | — | — | — | — | — | `evidence/games/403190/20261220T2210Z` | **IN_PROGRESS**: install PASS (16 checks; 462MB tree offline staged). 32-bit Unity Mono game (`Planetbase.exe` PE32). Installed Debian trixie `wine`/`wine64`/`wine32:i386` (wine-10.0) via guest apt after ~17 min; `/usr/bin/wine` creates `.wine-pb` prefix then hangs (`wine client error:0: write: Bad file descriptor`, no kernel32.dll), and `/CP/WINE` has no i386 modules. Launch FAIL; needs working 32-bit Wine runtime.; Sarah decision 2026-12-21: 32-bit PE32 title recorded as OUT OF SCOPE going forward (no 32-bit Wine work). |
| 526870 | Satisfactory | W | 29.87 | L6-integrator | PASS | PASS | FAIL | — | — | — | — | — | evidence/games/526870/20261221T0306Z | **IN_PROGRESS**: install PASS (16 checks; 29.9 GB tree staged offline into VM image). Launch: root `FactoryGameSteam.exe` via `/home/hobby/.local/bin/run-satisfactory2-nvk.sh` (NVK, vkd3d-proton 3.2 copied into prefix, DXVK) detects dialog "Microsoft Visual C++ 2015-2022 Redistributable (x64) required; install now? Yes/No" (gate saw it as frame 4.09s but no game). Set VC registry keys + copied Proton vcruntime/msvcp DLLs, still prompts; clicking No exits, Yes leads to Error "Invalid handle"; direct `Engine/Binaries/Win64/FactoryGameSteam-Win64-Shipping.exe` fails `Failed to open descriptor file ../../../FactoryGameSteam/FactoryGameSteam.uproject`. Needs working VC redist check/runtime and correct shipping launch.; install PASS 16 checks; launch FAIL: VC redist dialog / missing uproject / Core modules fail; 2026-12-21 retry: install PASS; bootstrap still prompts VC++ 2015-2022 x64 redistributable (vcredist installer is 32-bit, fails syswow64/ntdll c0000135). Direct Shipping fails missing ../../../FactoryGameSteam/FactoryGameSteam.uproject; symlink root with minimal uproject + .modules + content symlinks passes descriptor/ICU but fails Core modules (wineserver File name too long). Not solved.; 2026-12-21: symlink staging root /home/hobby/sfroot (hardlinked Engine/Core DLLs, minimal uproject, content/ThirdParty symlinks) boots UE5 into vkd3d-proton D3D12 on NVK (Global 3657 shaders, SML 12) for ~1 min; fatal Missing global shader FMoveWholeIndirectionTextureCS permutation 0 before any window/frame. No game files modified; gate install re-verified 16 checks PASS.; Follow-up: -d3d11 and empty Mods symlink hit the same missing global shader FMoveWholeIndirectionTextureCS; not mods.; Correction: Sarah verified NAS Satisfactory files fine (all verified). Guest Paks has same global.ucas/utoc hashes as NAS; stale-data hypothesis withdrawn. Missing FMoveWholeIndirectionTextureCS likely from direct Shipping/symlink-root launch path or shader-library selection. |
| 1244090 | Sea of Stars: Sunset Edition | W | 4.88 | L6-integrator | PASS | PASS | — | — | — | — | — | — | `evidence/games/1244090/20261220T2000Z` | **IN_PROGRESS**: install PASS (16 checks; staged offline via mounted VM image after HTTP install was too slow, 603+ files); launch PASS via `/home/hobby/.local/bin/run-seaofstars-gate.sh` (Wine+DXVK+lavapipe first frame 43.42s, faults 0; DXVK D3D11 FL11_1 swapchain 1920x1080). Launch frame is severe RGB static/noise and process exits shortly after (Unity/Odin initialized, `DontDestroyOnLoad only works...` warnings, no Player.log; lavapipe and NVK both exit). Needs D3D11/lavapipe rendering debugging; not playable. |
| 1716740 | Starfield | W | 148.66 | L6-integrator | TODO | PASS | FAIL | — | — | — | — | — | evidence/games/1716740/20261221T1757Z | Creation Engine 2 DX12; largest install; install PASS 16 checks (126G/176 files staged offline into resized 1TiB VM 214 p2; acf+libraryfolders updated); 2026-12-21: VM 214 root resized 512G->1TiB (GPT/partition/ext4 grow, 536G free after resize); staged 126G offline from NAS; gate install PASS 16 checks (evidence/games/1716740/20261221T1757Z). Launch not yet tested.; launch FAIL: Wine+vkd3d-proton+lvp process exits before any frame; 2026-12-21: launch attempt with Wine+vkd3d-proton+lvp exited before any frame; install remains PASS 16 checks. |
| 9350 | Supreme Commander | W | 7.78 | L6-integrator | TODO | — | — | — | — | — | — | — | — | PE32 DX9; Sarah decision 2026-12-21: 32-bit PE32 title recorded as OUT OF SCOPE going forward (no 32-bit Wine work). |
| 9420 | Supreme Commander: Forged Alliance | W | 8.46 | L6-integrator | TODO | — | — | — | — | — | — | — | — | PE32 DX9; Sarah decision 2026-12-21: 32-bit PE32 title recorded as OUT OF SCOPE going forward (no 32-bit Wine work). |
| 2623190 | The Elder Scrolls IV: Oblivion Remastered | W | 127.96 | L6-integrator | TODO | PASS | FAIL | — | — | — | — | — | evidence/games/2623190/20261221T1804Z | UE5 DX12; 128 GB install; install PASS 16 checks (119G/341 files staged offline into resized 1TiB VM 214 p2; acf+libraryfolders updated); 2026-12-21: VM 214 root resized 512G->1TiB (GPT/partition/ext4 grow, 536G free after resize); staged 119G offline from NAS; gate install PASS 16 checks (evidence/games/2623190/20261221T1804Z). Launch not yet tested.; launch FAIL: Wine+vkd3d-proton+lvp process exits before any frame; 2026-12-21: launch attempt with Wine+vkd3d-proton+lvp exited before any frame; install remains PASS 16 checks. |
| 1062090 | Timberborn | W | 2.17 | L6-integrator | DONE | PASS | PASS | PASS | PASS | PASS | NO_PULSEAUDIO_PROCESS | PASS (17.03s launch; 302s play) | evidence/games/1062090/20261222T0637Z | **FULL PASS** (gate.sh install/launch/play/save exit 0; verdict PASS; evidence/games/1062090/20261222T0637Z). Dedicated VM 2062090 timberborn, software-only lavapipe+DXVK; original game files untouched (768-file canonical tree verified; runtime shim in /EXT/tbrun-game symlink farm). install PASS 16 checks; launch PASS 17.03s serial clean 0 faults; play PASS 302.0s 4 screenshots/6 distinct pairs/18 inputs, new settlement gate (Folktails/Lakes/Normal) reached active HUD gameplay, real save created Saves/gate/2026-12-22 06h53m, Day 1-1.autosave.timber 519177B + PlayerData; save PASS qm-reset e2fsck rc=0 relaunch 70.51s 1 save path persisted digest unchanged content intact serial clean. Earlier RGB-static was tools/games/run_game.py ppm_to_png filter bug (delta bytes written under filter 0); fixed. Input works with FurkanDGN unity6-wine-pointer-fix version.dll (WINEDLLOVERRIDES version=n,b) + XSetInputFocus; XTest Escape opens pause menu; language OK, telemetry declined via PlayerData AnalyticsConsent false, no EULA/account. Audio NO_PULSEAUDIO_PROCESS. Integrator merge: run_game.py ppm_to_png fix, host_e2fsck qemu-nbd for qcow2, opt-in HOBBIOS_SHOT_MODE=guest XGetImage; tests 29 OK. E2 winegstreamer rebuild still pending for intro video; not blocking this PASS. |
| 1767750 | Wild Life Demo | W | 26.91 | L6-integrator | PASS | FAIL | — | — | — | — | — | — | `evidence/games/1767750/20261220T2040Z` | **IN_PROGRESS**: install PASS (16 checks; 27 GB tree staged offline into VM image). UE4 4.27 shipping exe (`WildLifeC/Binaries/Win64/WildLifeC-Win64-Shipping.exe`) via `/home/hobby/.local/bin/run-wildlife-gate.sh` (lavapipe) and `run-wildlife-nvk.sh` (NVK): DXVK D3D11 FL11_0 creates 1280x720 swapchain then process dies before non-black frame (faults 0; UE4 CrashReportClient configs written). No launch PASS. |

**Tools/runtimes (not target games; keep healthy):** 1493710 Proton Experimental · 1070560 Steam
Linux Runtime 1.0 · 1391110 SLR 2.0 · 1628350 SLR 3.0 · 4183110 SLR 4.0 · 228980 Steamworks
Common Redistributables.

---

## 3. Workstreams / milestone board (infrastructure)

| ID | Milestone / workstream | Owner | Status | Evidence / notes |
|---|---|---|---|---|
| M0 | Recon, VM 214 access/snapshot, inventory, baseline freeze | L6-integrator | DONE | T0.1–T0.8 DONE; root+`/EXT` clean e2fsck; evidence/games/m0/* |
| T0.1 | VM 214 access, config record, snapshot | L6-integrator | DONE | `evidence/games/m0/vm214-baseline.md`, `vm214-host-config.txt`; qm snapshot unsupported (raw CIFS args disk); file backup `hobbyos-512g.pre-games-m0.raw` (11G) + 214.conf copy |
| T0.2 | Steam-working baseline capture (build/rootfs/screenshot/logs) | L6-integrator | DONE | `evidence/games/m0/vm214-baseline.md`, `steam-baseline/` (4 PNGs, Steam logs, launch attempt exit 139) |
| T0.3 | Inventory from `/mnt/fast/games` + VM visibility | L6-integrator | DONE | `tools/games/inventory.py`; `evidence/games/inventory.json`/`.md` (30 = 24 games + 6 tools, 775.66 GB); guest reaches NAS 2049 TCP but HobbyOS mount lacks NFS path → staging over HTTP |
| T0.4 | Per-game launch audit (resolve all **verify**) | L1-audit | DONE | `evidence/games/m0/launch-audit.md` (24-game table, verify resolutions, tool audit); `evidence/games/native-audit.md` (5 native deps/glibc/DT_NEEDED gaps) |
| T0.5 | Storage volumes design + ext4 RW proof | L6-integrator | DONE | guest root ext4 RW proof (16 MiB write/hash/delete/sync, marker survived reset); `/EXT` 2G ext2 + GSP firmware; offline `e2fsck -fy` on root p2 cleared pre-existing metadata (fix_rc=1), `e2fsck -fn` rc=0 (`evidence/games/m0/e2fsck-clean-root.txt`); VM boots clean ([FSCK] clean) after fix; pre-fix backup `hobbyos-512g.pre-fsck-m0.raw` |
| T0.6 | GPU / display / input / audio baseline | L6-integrator | DONE | baseline in `vm214-baseline.md` + `gpu-fix.md`: NVK now ACTIVE after /EXT GSP firmware fix (`[NV] GSP-RM READY ... fw=570.144`, `/dev/dri/renderD128` opens); PulseAudio 17.0; QMP abs+keys verified |
| T0.7 | `tools/games/` skeleton + freeze F1–F8 | L4-harness | DONE | `tools/games/{inventory,progress,stage_server,install_game,run_game}.py`, `gate.sh`, `gate_all.sh`, `SCHEMA.md`, 29 fixture tests pass; `evidence/games/m0/harness-notes.md` |
| T0.8 | Regression baseline run | L6-regression | DONE | `evidence/games/m0/regression-baseline/summary.md`: ARM64 unit 525 PASS, x86_64 unit 558 PASS, no-game-files PASS, ARM build PASS; `make host_tests` FAIL pre-existing cxx_headers_test ffs noexcept (glibc 2.43); Steam/Chrome gates NOT RUN |
| M1 | Harness + install pipeline | — | TODO | T1.1–T1.8; gate = Necesse + Among Us pass |
| T1.1 | `tools/games/inventory.py` | L6-integrator | DONE | `tools/games/inventory.py`, run on `/mnt/fast/games` → `evidence/games/inventory.json`/`.md`; fixture test pending |
| T1.2 | `install_game.py` + Steam library install flow | L4-harness | DONE | Necesse 1169040 install gate PASS (16 checks, 335 files/540,696,815 B, sha256 matches; `evidence/games/1169040/20261219T231017Z`); offline host-side ext4 staging also used for 5 games |
| T1.3 | Steam/IceWM QMP automation harness | L4-harness | DONE | `run_game.py` QMP-over-SSH, OCR Play locator, guest /proc scan; live probes in harness-notes §3.4; Steam restart works after ~11m20s full checksum verify; library UI verified via OCR |
| T1.4 | `tools/games/gate.sh` (install/launch/play/save) | L4-harness | IN_PROGRESS | CLI + phases implemented; install live PASS; launch fail-path live FAIL verified; launch/play/save PASS live not yet |
| T1.5 | Save/prefix locator + reboot round-trip | L4-harness | IN_PROGRESS | implemented in run_game (save snapshot/compare, host_e2fsck stop/copy/start); blocked on clean e2fsck + working game; not live-run |
| T1.6 | Steam compat tool packaging (`hobbyos-wine`) | L2 | TODO | — |
| T1.7 | GPU/Vulkan/GL matrix + runtime selection | L6-integrator | IN_PROGRESS | NVK READY; GL needs `GALLIUM_DRIVER=zink` + `MESA_LOADER_DRIVER_OVERRIDE=zink` (classic nouveau GL hits nv_drm GEM_PUSHBUF `-EINVAL`, now documented in `evidence/games/m0/zink-and-audio-findings.md` and set in Steam rootfs/launcher); Zink/NVK still hits BAR1 `MMAP FAIL rc=-28`; RimWorld miniaudio -3 unresolved |
| T1.8 | Progress helper + CI wiring | L4-harness | DONE | `tools/games/progress.py` + tests; CI Makefile wiring not added (integrator) |
| M2 | Native Linux track (5 games) | L1/L5 | IN_PROGRESS | 1/5 full PASS (294100); 1169040 install PASS |
| T2.0 | Native runtime audit (deps/syscalls/GL) | L1/L5 | TODO | — |
| T2.1 | Shared Linux-ABI/DSO gaps | L1 | TODO | — |
| T2.3 | Necesse | L5-N2 | TODO | — |
| T2.4 | Plague Inc: Evolved | L5-N1 | TODO | — |
| T2.5 | Planetary Annihilation: TITANS | L5-N2 | TODO | — |
| T2.6 | RimWorld 1.7 Waylith (.NET 10/Vulkan) | L5-N3 | TODO | — |
| T2.7 | Tomb Raider (32-bit) | L5-N3 | TODO | — |
| T2.8 | Native track gate + docs | L6 | TODO | — |
| M3 | Windows runtime foundation (Wine/DXVK/vkd3d/Steam tool) | L2 | TODO | T3.1–T3.7; gate one Steamworks game launch + API probes |
| T3.1 | Pin/package Wine + DXVK + vkd3d-proton | L2 | TODO | — |
| T3.2 | 32-bit Windows (WoW64) | L2 | TODO | — |
| T3.3 | Compat tool end-to-end from Steam UI | L2/L4 | TODO | — |
| T3.4 | Renderer matrix D3D9/11/12/Vulkan | L2/L3 | TODO | — |
| T3.5 | Prefix prerequisites layer | L2 | TODO | — |
| T3.6 | Engine-family smoke tests + blocker triage | L2/L5 | TODO | — |
| T3.7 | Performance & memory baseline | L2/L3 | TODO | — |
| M4 | Windows game waves (19 games) | L5/L2 | TODO | W1 5 games, W2 4, W3 9, W4 Cyberpunk; gate 19/19 evidence |
| W1 | Among Us, Planetbase, FF VI, Supreme Commander, SupCom FA | L5 | TODO | start here after M3 |
| W2 | Dungeons of Hinterberg, Dyson Sphere Program, Sea of Stars, Timberborn | L5 | TODO | — |
| W3 | NMS, Satisfactory, Avowed, Expedition 33, Oblivion, HZD, Starfield, Wild Life, BLEACH | L5 | TODO | — |
| W4 | Cyberpunk 2077 (reuse docs/cyberpunk) | L5-W4 | TODO | — |
| M5 | Integration, regression, final acceptance | L6 | TODO | T5.1–T5.5; `gate_all.sh` + `docs/games-report.md` |
| T5.1 | `tools/games/gate_all.sh` | L4/L6 | TODO | — |
| T5.2 | Full regression run | L6 | TODO | — |
| T5.3 | Clean reproducibility | L3/L6 | TODO | — |
| T5.4 | `docs/games-report.md` 24-row report | L6 | TODO | — |
| T5.5 | Cleanup + user handoff | L6 | TODO | — |

---

## 4. Active claims, handoffs, decisions

| Time (UTC) | Agent/Lane | Item | Note |
|---|---|---|---|
| 2026-12-19T22:30Z | L6-integrator | M0/T0.1-T0.3,T0.6 | access restored; baseline captured; inventory generated (24+6, 775.66 GB). Decision: use HTTP staging 192.168.0.125:8765 from workstation until HobbyOS Linux-ABI NFS mount exists. |
| 2026-12-19T22:30Z | L4-harness | T0.7/T1.2-T1.5/T1.8 | claimed tools/games harness files (`install_game.py`, `run_game.py`, `gate.sh`, `progress.py`) |
| 2026-12-19T22:30Z | L1-audit | T0.4/T2.0 | claimed launch audit + native runtime audit docs |
| 2026-12-19T22:30Z | L6-regression | T0.8 | claimed regression baseline run |

**Handoff template** (append a row above and an event below):
```
HANDOFF <UTC> <from> -> <to>: <task/appid>; state=<...>; evidence=<path>; next=<...>
```

**Decision record** (only integrator/owner freezes a decision):
```
DECISION <UTC> <id>: <what changed in F1-F8/plan>; reason=<...>
```

---

## 5. Event log (append-only; newest at bottom)

```
2026-12-19T22:05Z board: initial board created from games_plan.md v1; 24 games TODO, 0 PASS. Program at M0.
2026-12-19T22:30Z L6-integrator: CLAIM M0/T0.1,T0.2,T0.3,T0.6; DONE baseline -> evidence/games/m0/vm214-baseline.md; inventory -> evidence/games/inventory.{json,md}; VM214 access via Proxmox API + c2 root SSH; backup hobbyos-512g.pre-games-m0.raw.
2026-12-19T22:30Z L6-integrator: DECISION staging path = workstation HTTP server 192.168.0.125:8765 rooted at /mnt/fast/games (guest can reach it; HobbyOS Linux-ABI mount has no NFS route). GPU baseline = lavapipe (no /dev/dri renderD128 despite 10de:26b1 passthrough) — tracked for L3/L1.
2026-12-19T22:30Z L6-integrator: CLAIM T0.4/T2.0 for L1-audit; T0.7/T1.2-T1.5/T1.8 for L4-harness; T0.8 for L6-regression.
2026-12-19T23:25Z L6-regression: DONE T0.8 -> evidence/games/m0/regression-baseline/summary.md (ARM 525 PASS, x86_64 558 PASS, no-game-files PASS, ARM build PASS; host_tests FAIL pre-existing cxx_headers_test noexcept mismatch).
2026-12-19T23:25Z L1-audit: DONE T0.4/T2.0 -> evidence/games/m0/launch-audit.md, evidence/games/native-audit.md (all verify items resolved; 15 PE32+ + 4 PE32 + 5 native; only BLEACH EAC).
2026-12-19T23:25Z L4-harness: DONE T0.7/T1.1/T1.2/T1.3/T1.8, T1.4/T1.5 IN_PROGRESS -> tools/games/* (29 tests pass); Necesse install gate PASS evidence/games/1169040/20261219T231017Z; see evidence/games/m0/harness-notes.md.

2026-12-21T00:26Z L6-integrator: Cyberpunk 1091500 now install+launch PASS in NEW evidence 20261221T0026Z; staged MIT-SHM XHOBBY built from third_party/x11 + new kernel (compat shm hole window; handled SIGTRAP log suppression); reached EULA; stopped for Sarah legal permission to accept. 5 PASS/12 PARTIAL/8 INCOMPLETE.
2026-12-20T22:57Z L6-integrator: CP lvp BadAccess root cause = VM214 XHOBBY built -Dmitshm=false (docs/cp-x11.md:241); winex11 X11DRV_client_surface_present unconditionally uses XShm, so vkd3d swapchain dies; need MIT-SHM XHOBBY (docs/cp-p8.md:397) to unblock DX12 titles. Stopping for Sarah decision.
2026-12-20T22:57Z L6-integrator: Timberborn retry: fixed d3d11 override (no more InitializeEngineGraphics), reached privacy consent again; QMP + guest xdotool clicks/keys all pixel-identical, dialog ignores input. 5 PASS/12 PARTIAL/8 INCOMPLETE unchanged.
2026-12-20T22:50Z L6-integrator: Cyberpunk 2077 1091500 install PASS (63GB offline; evidence/games/1091500/20261220T2235Z). Launch FAIL: NVK -> 371s black then stack smashing detected; lvp -> swapchain created then X BadAccess (MIT-SHM major 130) abort. No EULA reached. 5 PASS/12 PARTIAL/8 INCOMPLETE.
2026-12-20T22:31Z L6-integrator: BLEACH retry with Steam WH=4: gate launch FAILed only on gldriverquery Wine memory fault (1); EAC bootstrapper CDN SSL error 35 -> null client 506 -> 301, game BLEACH_Rebirth exited, no window; raw EAC log saved blocker-eac.txt. 5 PASS/11 PARTIAL/9 INCOMPLETE unchanged.
2026-12-20T22:26Z L6-integrator: BLEACH 1689620 install PASS (69GB offline stage; evidence/games/1689620/20261220T2225Z); fixed guest Python tree_digest segfault by hashing via find/awk/sort/sha256sum in install_game.py (29 tests OK). Launch FAIL via start_protected_game: EAC bootstrapper SSL CDN error 35, null client, exits before game window. 5 PASS/11 PARTIAL/9 INCOMPLETE.
2026-12-20T22:12Z L6-integrator: Debian wine10 follow-up: wineserver64 --version OK, wineserver32 hangs, wine64 prefix creation also hangs; 32-bit PE games (Planetbase/FFVI/SupCom) remain blocked on Wine runtime. 5 PASS/10 PARTIAL/10 INCOMPLETE unchanged.
2026-12-20T22:10Z L6-integrator: Planetbase 403190 install PASS (462MB offline; evidence/games/403190/20261220T2210Z) but launch blocked: 32-bit PE32; apt-installed Debian wine 10/wine32 (17min extraction) prefix creation hangs `wine client error:0 write: Bad file descriptor`; /CP/WINE has no i386. 5 PASS/10 PARTIAL/10 INCOMPLETE.
2026-12-20T21:59Z L6-integrator: PA Titans 386070 install PASS (4.8GB offline; evidence/games/386070/20261220T2155Z) + launch PASS first frame 11.9s via CEF readback with Steam WH=4, but splash only; PA main process vanished leaving PAWebViewHelper processes; CEF UI still not composited. 5 PASS/9 PARTIAL/11 INCOMPLETE.
2026-12-20T21:50Z L6-integrator: Tomb Raider with native Steam ready (WH=4-7) and Feral preload fixed still segfaults after crash-reporter init; no window/S_API; 32-bit startup crash remains. 5 PASS/8 PARTIAL/12 INCOMPLETE unchanged.
2026-12-20T21:46Z L6-integrator: Tomb Raider: setarch -X solves execstack rejection; with i386 libs + llvmpipe reaches Feral crash reporter; without Steam S_API fail then exit; native Steam start stuck at Verifying installation WH=0, so no launch window yet. 5 PASS/8 PARTIAL unchanged.
2026-12-20T21:36Z L6-integrator: Tomb Raider 203160 install PASS (16GB offline image stage; evidence/games/203160/20261220T2130Z) but native launch FAIL after apt-installing i386 runtime libs: loader rejects PT_GNU_STACK RWE (`cannot enable executable stack as shared object requires: Invalid argument`). 5 PASS/8 PARTIAL/12 INCOMPLETE.
2026-12-20T21:28Z L6-integrator: verified Satisfactory prefix msvcp140_2.dll VS_FIXEDFILEINFO 14.51.36247.0; bootstrap still falls into fallback helper despite VerQueryValueW success -> Wine version/path comparison nuance; no new PASS, 5 PASS/7 PARTIAL/13 INCOMPLETE.
2026-12-20T21:27Z L6-integrator: Satisfactory bootstrapper disassembled: reads VC Runtimes x64 Major/Minor/Rbld then checks file versions of system32 msvcp140_2.dll/vcruntime140_1.dll (>=14.42.34438). Prefix has Proton 14.51.36247 DLLs; relay shows GetFileVersionInfoSizeW on msvcp140_2.dll succeeds (0x6dc) yet prompt persists -> Wine version-resource nuance. No new PASS; 5 PASS/7 PARTIAL/13 INCOMPLETE.
2026-12-20T21:23Z L6-integrator: NMS.exe imports steam_api64/libxess/Streamline/PlayFab/openvr (all present), vulkan-1.dll/winevulkan present, writes no log/files and exits after ETW setup -> likely Steam API/startup exit before window. No new PASS; 5 PASS/7 PARTIAL/13 INCOMPLETE.
2026-12-20T21:23Z L6-integrator: No Man's Sky 275850 install PASS (33.7GB offline image stage; evidence/games/275850/20261220T2120Z; rerun needed due guest job polling race) but launch FAIL: NMS.exe exits right after ETW init with no window/non-black frame; no Wine errors logged. 5 PASS/7 PARTIAL.
2026-12-20T21:13Z L6-integrator: Satisfactory +reg trace shows bootstrap reads VC Runtimes x64 Major/Minor/Rbld; extreme values still prompt; bundled vc_redist.x64.exe is 32-bit and fails to load syswow64 ntdll (no i386 Wine), hangs. No new PASS; 5 PASS/6 PARTIAL.
2026-12-20T21:09Z L6-integrator: Satisfactory 526870 install PASS (29.9GB offline image stage; evidence/games/526870/20261220T2100Z) but launch blocked at UE VC++ redistributable prompt; registry spoof (Installed/Major/Minor/Bld/Rbld) and Proton vcruntime/msvcp DLL copy did not satisfy; Yes -> Error Invalid handle, No -> exit; shipping exe direct lacks uproject path. 5 PASS/6 PARTIAL unchanged.
2026-12-20T20:56Z L6-integrator: copied Proton Experimental files (1.5GB) to VM214 and tested its own Wine: `wine --version`=wine-11.0, but `proton` script aborts munmap_chunk and wineboot/cmd hang after `ntsync: up and running.`; Proton-Wine bridge not runnable under HobbyOS Linux ABI. Removed copy. 5 PASS/5 PARTIAL unchanged.
2026-12-20T20:50Z L6-integrator: tested Proton Experimental steam.exe+lsteamclient bridge on Wine 11 (guest glibc 2.41 so 2.34 is not the blocker); steam.exe immediately page-faults at 0xBEEF -> Proton-Wine ABI mismatch; bridge files removed. DSP/Steam-required Windows titles remain blocked on Steamworks. 5 PASS/5 PARTIAL unchanged.
2026-12-20T20:47Z L6-integrator: Wild Life Demo 1767750 install PASS (27GB offline image stage; evidence/games/1767750/20261220T2040Z) but launch FAIL both lavapipe and NVK: DXVK swapchain 1280x720 created then UE4 4.27 process dies before non-black frame. 5 PASS/5 PARTIAL unchanged.
2026-12-20T20:34Z L6-integrator: Sea of Stars windowed-registry retry + QEMU serial capture: process still exits after Unity startup/alloc dump; serial shows no kernel fault (only SIGR sig=3/UnityCrashHandler), points to userspace Unity/D3D11 crash. Timberborn registry windowed values ignored (window stays 1920x1080, input dead). 5 PASS/4 PARTIAL unchanged.
2026-12-20T20:29Z L6-integrator: Dungeons of Hinterberg 1983260 install PASS (offline image copy; evidence/games/1983260/20261220T2025Z) + launch PASS via NVK wrapper run-doh-nvk.sh (80.0s, faults 0; lavapipe gave DXVK GPU-hang timeout). Renders Curve Games & Microbird splashes but stuck on microbird >2min; not PASS. 5 PASS unchanged.
2026-12-20T20:19Z L6-integrator: Sea of Stars 1244090 install PASS (offline image copy after HTTP install slow; evidence/games/1244090/20261220T2000Z) + launch PASS (Wine+DXVK+lavapipe, 43.42s, faults 0) but launch frame is RGB static glitch and process exits after Odin init (lavapipe/NVK both); not PASS. 5 PASS unchanged.
2026-12-20T19:59Z L6-integrator: Dyson Sphere Program 1366540 install PASS (recovered interrupted tar: 193 missing/truncated Verta files completed from NAS; target 603 files matched) + launch PASS via /home/hobby/.local/bin/run-dsp-gate.sh (Wine+DXVK+lavapipe, first frame 10.63s, faults 0); then game self-quits (`SteamAPI_Init() failed`, `Achievement save fail!`, `UIRunner.HandleApplicationQuit`), needs Steam bridge (AD-3). Evidence evidence/games/1366540/20261220T1940Z. 5 PASS unchanged.
2026-12-20T19:44Z L6-integrator: Regenerated evidence/games/inventory.json (stale NAS manifest hashes for 1366540/294100/1169040; counts 30=24+6); Dyson Sphere Program 1366540 gate install restarted -> evidence/games/1366540/20261220T1940Z (running background, 2.6GB); wrapper provisioning pending (diag timed out under install IO); prefix .wine-au2 ready for DSP. 5 PASS unchanged.
2026-12-20T19:36Z L6-integrator: Timberborn 1062090 install PASS (evidence/games/1062090/20261220T1915Z); Wine+DXVK+lavapipe renders Unity 6 language + Gameplay data dialogs (1920x1080 swapchain) but input stops activating UI after Esc (stuck at consent); not PASS. Killed process; 5 PASS unchanged.
2026-12-20T19:20Z L6-integrator: **Among Us 945360 FULL PASS** — evidence/games/945360/20261220T0800Z (install/launch/play/save exit 0; verdict PASS; e2fsck rc=0; relaunch 50.71s; 1 save path; faults 0; content intact). First Windows game via default Wine 11.0: payload /CP/WINE (commit 4d3b56c9), fresh prefix /home/hobby/.wine-au2, DXVK x64 d3d11/dxgi/d3d10core native overrides, lavapipe Vulkan (VK_ICD_FILENAMES=lvp_icd.json), llvmpipe GL; wrapper /home/hobby/.local/bin/run-amongus-gate.sh; main menu renders (SteamworksAuthFail dialog -> Close -> menu; Local host loading stuck black, menus/settings/shop/inventory/news usable). gate_all: 4 PASS (945360,246620,294100,1169040), 0 PARTIAL, 20 INCOMPLETE; tests 29 OK.
2026-12-20T07:23Z L6-integrator: **Plague Inc: Evolved 246620 FULL PASS** — evidence/games/246620/20261220T0708Z (install/launch/play/save exit 0; verdict PASS; e2fsck rc=0; serial faults 0; 3 save paths persisted; content intact StateFlags 4; relaunch 111.06s). Recipe: Steam healthy WH>=4 then chmod 000 steamrt64/steamwebhelper* and kill steamwebhelper to free BAR1 while keeping Steam core alive; launch Plague with Zink/NVK + `-force-glcore -windowed -screen-width 1280 -screen-height 720`; wrapper /home/hobby/.local/bin/run-plague-gate.sh automates Steam start/retry+WH-disable+launch; appmanifest_246620 pinned StateFlags4/TargetBuildID26621768/Bytes0/AutoUpdate1 chmod444; SKIP intro -> MAINMENU. gate_all: 3 PASS (246620,294100,1169040), 0 PARTIAL, 21 INCOMPLETE; 29 fixture tests OK.
2026-12-20T07:57Z L6-integrator: Wine 11.0 became default required HobbyOS component (commit 4d3b56c9): payload third_party/wine/hobbyos-wine-11.0-amd64.tar.xz (34 MiB, 1013 files) staged to /CP/WINE + /usr/local/bin wrappers in every ARCH=intel rootfs, inherited by USB installer (verified 415 MiB slim USB image and 1 GiB disk image contain /CP/WINE, dpkg hobbyos-wine 11.0-1 installed), packaged as tools/pkg/pkgs/hobbyos-wine.toml (required, amd64, seeded). ARM64 skips x86_64 payload explicitly. Live apt archive deploy pending repo deploy key; local signed repo includes hobbyos-wine_11.0-1_amd64.deb.
2026-12-20T07:32Z L6-integrator: PA `--cef-paint readback` under llvmpipe hit sage error because Steam core was not responsive after WH kill; earlier PA CEF/JS 3D run requires live Steam core. 4 PASS unchanged.
2026-12-20T07:28Z L6-integrator: PA probes: Zink PA stalls after ClientInterface constructed (main process gone, WebViewHelper orphans, blank); llvmpipe `--ui-backend coherent` starts COUI_Host + HTTP200 2s but log stalls, screen dark/no UI. WH perms restored 755. 4 PASS unchanged.
2026-12-20T07:04Z L6-integrator: Plague with Zink + Steam core alive/no webhelper (chmod 000 WH, killed WH) got S_API steamclient OK, PLAY VID, SKIP, resolution 1920x1080 (32 vkMapMemory warnings, alive); PA with Steam WH + llvmpipe survives CEF/JS init and renders 3D space background but CEF menu UI not composited (no buttons). Restored WH perms 755; cleaning. 3 PASS unchanged.
2026-12-20T06:59Z L6-integrator: After reboot Steam WH clean start (06:55:11); killing webhelper respawned to WH7; Plague Zink alive >2min (29 vkMapMemory warnings, no crash) showing Steam splash/loading panel instead of STEAM ERROR, but no S_API init/menu logged; left running. 3 PASS unchanged.
2026-12-20T06:50Z L6-integrator: Steam startup debug: stuck `steam -child-update-ui` helper causes inner Steam "already running" exit; killing helper during reexec lets inner start (passes XRRGetCrtcInfo) but still no steamwebhelper over 100s (pv-adverb linger). PA Titans needs live Steam (fatal sage without). 3 PASS unchanged.
2026-12-20T06:41Z L6-integrator: Plague/Steam follow-ups: Steam core without webhelper (PIPE=1, WH=0) stalls Plague before SteamAPI init; llvmpipe Steam launch hit stale "Steam is already running" after reexec, no WH; env restored zink; processes cleaned. 3 PASS unchanged.
2026-12-20T06:32Z L6-integrator: Plague Inc now renders under Zink/NVK + -force-glcore (intro/loading; without Steam -> STEAM ERROR). With Steam WH running Zink, Plague hits Zink vkMapMemory BAR1 exhaustion and crashes; Steam logged-out crashes ~60s after WH unless appmanifest_1169040 StateFlags4/Target=buildid/AutoUpdate=1. llvmpipe Steam hung at reexec. Tomb Raider 32-bit loader rejects GNU_STACK RWE (cannot enable executable stack) and lacks i386 SDL2/vorbis/curl libs. Recorded §17. 3 PASS unchanged.
2026-12-20T05:59Z L6-integrator: **Necesse 1169040 FULL PASS** — evidence/games/1169040/20261219T231017Z (install/launch/play/save PASS; verdict PASS; e2fsck rc=0; serial faults 0; 3 save paths persisted; content intact StateFlags 4). Fixes: ALSOFT_DRIVERS=null avoids OpenAL alDeleteBuffers freeze; kernel src/kernel/arch/x64/trap.c skips the [KERNEL] memory-fault dump when a Linux-ABI process has a SIGSEGV handler (JVM handled faults); wrapper /home/hobby/.local/bin/run-necesse-gate.sh starts Steam + LLVMPipe + ALSOFT null; offline e2fsck -fy + appmanifest StateFlags reset to 4; Guest.procs diag timeout 45s. gate_all: 2 PASS (294100,1169040), 0 PARTIAL, 22 INCOMPLETE; 29 fixture tests OK.
2026-12-20T04:55Z L6-integrator: Necesse with ALSOFT_DRIVERS=null passed menu -> New world "gate" (gate.zip created 2927B) -> Select character Sarah double-click -> loading/world at 214% CPU, no crash log; latest-log spam unlinked (126MB+). Evidence §15. 2 PASS unchanged.
2026-12-20T04:40Z L6-integrator: Necesse crash root cause = OpenAL alDeleteBuffers hang in PlayingMusicManager.tick (Game loop frozen 15s, latest-crash.log; not worldgen/Steam Networking). Retrying with ALSOFT_DRIVERS=null: platform loaded auth 76561198023353324 at 04:34, still loading textures at 04:39:54, no crash; left running. SteamRT3 startup flaky (kill/restart loop; wait ≥30s after webhelper before launch). Evidence §15. 2 PASS unchanged.
2026-12-20T04:22Z L6-integrator: Necesse drove main menu -> Singleplayer -> New world survival "GateWorld" -> Select difficulty -> Create; crashed to "Necesse crash report" with Java at 260% CPU and latest-log flooded by Steam Networking invalid-size packets from ord#277; killed Java/Steam. Evidence §15. 1 PASS (294100) unchanged.
2026-12-20T04:10Z L6-integrator: Necesse direct launch with Steam client running + SteamAppId + llvmpipe now authenticates (build 27112537, auth 76561198023353324) and loads textures/sounds ~4.5min in 1280x720 window; no platform NPE; Steam UI shows account logged in elsewhere. Evidence §15. 1 PASS (294100) unchanged.
2026-12-20T03:35Z L6-integrator: **RimWorld 294100 FULL PASS** — evidence/games/294100/20261220T0252Z (install/launch/play/save all PASS; verdict PASS; e2fsck rc=0; serial faults 0; saves New Arrivals46.rws persisted). Platform fixes: kernel src/kernel/linux_compat_misc.c preadv/pwritev (fixed .NET RandomAccess.Write ENOSYS on texture cache zips; built/deployed hobbyos.elf); no-op libwaylithaudio.so shim + dlopen redirector at /home/hobby/.local/lib/wa_shim; session-services exports Zink for dbus-activated clients; xdg-desktop-portal-gtk wrapper forces Zink; serial.log append retry trap cleaned. gate_all: 2 PASS, 1 PARTIAL, 22 INCOMPLETE. 29 fixture tests OK.
2026-12-20T03:35Z L6-integrator: RimWorld forced llvmpipe Vulkan (VK_ICD_FILENAMES=lvp_icd.json): window + loading screen, 12 TextureCache warnings, CPU ~130%, screen frozen pixel-identical (same stall as NVK); no menu. Evidence §13.
2026-12-20T02:36Z L6-integrator: RimWorld audio workaround: no-op libwaylithaudio.so shim + dlopen redirector (LD_PRELOAD dlredir.so) gets past miniaudio crash; Vulkan GPU probe OK; 1920x1080 window + loading screen OCR ("Loading sets..."), then static >2min after TextureCache zip ENOSYS warnings; never reached menu. Evidence §12.
2026-12-20T02:42Z L6-integrator: Also tested miniaudio ALSA fallback with PulseAudio+bridge stopped and ALSA plughw config; still wa_init rc=-1 err=-3; restored PulseAudio/bridge. Evidence §11.
2026-12-20T02:35Z L6-integrator: RimWorld miniaudio root cause narrowed via ilspycmd: no noAudio flag/env; Engine always Initialize(false); wa_init returns -1/err -3 with pulse or forced ALSA fallback and even nullBackend=1; ptrace unavailable (strace ENOSYS). Evidence §11.
2026-12-20T02:19Z L6-integrator: Post-crash Steam restart did full executable checksum verify (2m42s) then container produced no steamwebhelper for >7.5min (hang recurred); duplicate outer steam caused forwarded exit. Killed all steam processes/cleared var tmp. Evidence §10.
2026-12-20T02:08Z L6-integrator: Copied complete SLR runtime dirs+manifests (1070560/1391110/1628350/4183110) offline, fsck clean rc=0. SteamRT3 UI works (~6 min to render); Necesse Update now only AppID 1169040 (80B download, 56MB stage), but Steam crashes in Verifying Staged with missing locale chunks (same bad_function_call/broken pipe). Evidence §9.
2026-12-20T01:43Z L6-integrator: SteamRT3 UI usable (ready when steamwebhelper exists; srt-bwrap/pv-adverb linger harmlessly). Copied NAS appmanifest_1070560.acf (SLR scout StateFlags4) + 4183110 to stop wildcard update crash. Necesse Update clicked: SLR scout 75MB download + Necesse build 27470417 update started; stalled at 6.2MB/75MB by 01:43; left running. Evidence §8.
2026-12-20T01:20Z L6-integrator: Scout Steam update: Cancel exited verification; relaunch skipped verify but 32-bit scout segfaulted after CVulkanTopology vulkan instance -9. Scout not viable; remove .steam-disable-steamrt64-client before next SteamRT3 try.
2026-12-20T01:19Z L6-integrator: Installed missing amd64 DSOs (libsdl2-2.0-0, libdecor-0-0, libxcb-damage0, libxcb-screensaver0, libopengl0) and added list to tools/steam/mk_steam_rootfs.sh. PA 386070 now starts under llvmpipe: OpenGL 4.5 llvmpipe ctx, CEF init, blank PA window, local HTTP 200 at 37s, FMOD fails->audio none, exits ~80s; no PASS. Evidence/games/m0/zink-and-audio-findings.md §7.
2026-12-20T01:14Z L6-integrator: Found STEAM_FORCE_CLIENT=scout bypass: touches .steam-disable-steamrt64-client, launches ubuntu12_32/steam under scout runtime (unpacked 61MB steam-runtime.tar.xz), UI dialog appears in ~20s with llvmpipe env (32-bit Zink fails vkCreateInstance); now Verifying all executable checksums >2.5min. No container hang. Added §6 to evidence/games/m0/zink-and-audio-findings.md.
2026-12-20T01:08Z L6-integrator: Post-PASS probes: Plague Inc 246620 llvmpipe window exists + Unity scene log progresses but QMP frame stays blank (windowed+fullscreen). Steam restart after save reboot re-verified checksums then hung again >5min in srt-bwrap/pv-adverb (no steamwebhelper); killed, cleaned stale pid/pipe/var tmp.
2026-12-20T00:20Z L6-integrator: Steam restart regression observed: after killing Steam, next start stuck >6min in srt-bwrap/pv-adverb --generate-locales --regenerate-ld.so-cache (var/tmp-LO9B03 257M, pv-adverb 0 CPU); stale steam.pid/steam.pipe caused "Steam is already running"; killed+cleaned var/tmp-*. Necesse appmanifest patched StateFlags 6->4, TargetBuildID=buildid 27112537, AutoUpdateBehavior=1 (pending reload). Evidence note in evidence/games/m0/zink-and-audio-findings.md §4.
2026-12-19T23:58Z L6-integrator: FIXED ext4 root metadata via offline e2fsck -fy (backup hobbyos-512g.pre-fsck-m0.raw + 214.conf.pre-fsck-m0); e2fsck -fn now rc=0 (evidence/games/m0/e2fsck-clean-root.txt); VM 214 rebooted clean ([FSCK] / clean, /EXT mounted, NVK GSP-RM READY), games/appmanifests and Zink session env intact. T0.5 DONE; M0 DONE.
2026-12-19T23:53Z L6-integrator: Steam restart RESOLVED under Zink env: full checksum verify 23:38:02->23:49:22 UTC, re-exec into SteamRT container, Store+Library UI rendered; OCR shows INSTALLED LOCALLY (5): Necesse(Update Queued, StateFlags 6), Plague Inc, PA TITANS, RimWorld, Tomb Raider. Screenshot evidence/games/m0/steam-library-after-zink.png.
2026-12-19T23:48Z L6-integrator: Zink/NVK Steam update UI renders "Verifying installation..."; Steam full checksum verification still running >9 min. Necesse with Zink waits on Steam client startup (StartSteamClient).
2026-12-19T23:45Z L6-integrator: ROOT-CAUSED pushbuf EINVAL -> classic nouveau GLX selected by stock Mesa; verified Zink/NVK via GALLIUM_DRIVER=zink + MESA_LOADER_DRIVER_OVERRIDE=zink (Steam update UI now renders; Plague Renderer=zink NVK). Persisted env in tools/steam/mk_steam_rootfs.sh, src/user/installers/hobbyos-launch-steam and live guest session env/services/launcher. Remaining Zink/NVK blockers: BAR1 `MMAP FAIL rc=-28` (ENOSPC, 256MiB BAR1 mapping); RimWorld miniaudio -3 persists (null ALSA tested). Evidence: evidence/games/m0/zink-and-audio-findings.md.
2026-12-19T23:25Z L6-integrator: FIX NVK on VM 214 -> added /EXT ext2 volume (hobbyos-ext.raw) with ad102 GSP-570.144 firmware; serial [NV] GSP-RM READY, /dev/dri/renderD128 open; evidence/games/m0/gpu-fix.md. Installed libicu76/libxkbcommon-x11-0/libxcb-xinput0; staged 4 native games offline. Open defects: e2fsck -fn rc=4 baseline; RimWorld miniaudio -3; Necesse LWJGL hang; Steam restart verify stuck.
PHASE 2026-12-21T03:05:13Z 1091500 L6-integrator install PASS
PHASE 2026-12-21T03:05:13Z 1091500 L6-integrator launch PASS
PHASE 2026-12-21T03:05:13Z 1091500 L6-integrator save PASS
DONE 2026-12-21T03:05:13Z 1091500 L6-integrator verdict=PASS evidence/games/1091500/20261221T0026Z
PHASE 2026-12-21T03:05:24Z 1091500 L6-integrator visible PASS
PHASE 2026-12-21T03:05:24Z 1091500 L6-integrator interactive PASS
NOTE 2026-12-21T03:05:24Z 1091500 L6-integrator FINAL: PASS 4/4 gate phases (install/launch/play/save) in evidence/games/1091500/20261221T0026Z; reached main menu, EULA accepted with Sarah's permission, telemetry+marketing OFF, account skipped; save persisted across reboot with e2fsck rc=0.
PHASE 2026-12-21T03:31:51Z 526870 L6-integrator install PASS
PHASE 2026-12-21T03:31:51Z 526870 L6-integrator launch FAIL
NOTE 2026-12-21T03:31:51Z 526870 L6-integrator 2026-12-21 retry: install PASS; bootstrap still prompts VC++ 2015-2022 x64 redistributable (vcredist installer is 32-bit, fails syswow64/ntdll c0000135). Direct Shipping fails missing ../../../FactoryGameSteam/FactoryGameSteam.uproject; symlink root with minimal uproject + .modules + content symlinks passes descriptor/ICU but fails Core modules (wineserver File name too long). Not solved.
NOTE 2026-12-21T03:44:29Z 526870 L6-integrator 2026-12-21: symlink staging root /home/hobby/sfroot (hardlinked Engine/Core DLLs, minimal uproject, content/ThirdParty symlinks) boots UE5 into vkd3d-proton D3D12 on NVK (Global 3657 shaders, SML 12) for ~1 min; fatal Missing global shader FMoveWholeIndirectionTextureCS permutation 0 before any window/frame. No game files modified; gate install re-verified 16 checks PASS.
NOTE 2026-12-21T03:50:26Z 526870 L6-integrator Follow-up: -d3d11 and empty Mods symlink hit the same missing global shader FMoveWholeIndirectionTextureCS; not mods.
PHASE 2026-12-21T04:06:38Z 1903340 L6-integrator install PASS
PHASE 2026-12-21T04:06:38Z 1903340 L6-integrator launch FAIL
NOTE 2026-12-21T04:06:38Z 1903340 L6-integrator 2026-12-21: staged Clair Obscur: Expedition 33 offline (44G, 146 files) into VM 214 p2; gate install PASS 16 checks. Direct launch of Sandfall/Binaries/Win64/SandFall-Win64-Shipping.exe with Wine+vkd3d-proton+NVK compiles PSOs for ~230s (window appears black, process 133% CPU, 81 threads) then exits with a Sentry crash event before any rendered frame; LVP ICD exits immediately. No game files modified.
NOTE 2026-12-21T04:14:49Z 1366540 L6-integrator 2026-12-21: with Steam running (WH=6), gate launch PASS first frame 24.09s, but screen is single-color black; Player.log stops after Input initialized and DSPGAME.exe sits at ~5.3% CPU (103 threads). Not playable yet.
PHASE 2026-12-21T04:29:28Z 1151640 L6-integrator install PASS
PHASE 2026-12-21T04:29:28Z 1151640 L6-integrator launch FAIL
NOTE 2026-12-21T04:29:28Z 1151640 L6-integrator 2026-12-21: staged Horizon Zero Dawn offline (73G, 138 files) into VM 214 p2; gate install PASS 16 checks. Launch via HorizonZeroDawn.exe with Wine+vkd3d-proton+lvp failed before any frame (process not alive); no game files modified.
NOTE 2026-12-21T04:35:35Z 9350 L6-integrator Sarah decision 2026-12-21: 32-bit PE32 title recorded as OUT OF SCOPE going forward (no 32-bit Wine work).
NOTE 2026-12-21T04:35:35Z 9420 L6-integrator Sarah decision 2026-12-21: 32-bit PE32 title recorded as OUT OF SCOPE going forward (no 32-bit Wine work).
NOTE 2026-12-21T04:35:35Z 382900 L6-integrator Sarah decision 2026-12-21: 32-bit PE32 title recorded as OUT OF SCOPE going forward (no 32-bit Wine work).
NOTE 2026-12-21T04:35:35Z 403190 L6-integrator Sarah decision 2026-12-21: 32-bit PE32 title recorded as OUT OF SCOPE going forward (no 32-bit Wine work).
NOTE 2026-12-21T04:35:35Z 1689620 L6-integrator Sarah decision 2026-12-21: skip games with anti-cheat blocks going forward (Easy Anti-Cheat refuses Wine; do not bypass).
NOTE 2026-12-21T04:36:19Z 526870 L6-integrator Correction: Sarah verified NAS Satisfactory files fine (all verified). Guest Paks has same global.ucas/utoc hashes as NAS; stale-data hypothesis withdrawn. Missing FMoveWholeIndirectionTextureCS likely from direct Shipping/symlink-root launch path or shader-library selection.
PHASE 2026-12-21T04:44:07Z 2457220 L6-integrator install PASS
PHASE 2026-12-21T04:44:07Z 2457220 L6-integrator launch FAIL
NOTE 2026-12-21T04:44:07Z 2457220 L6-integrator 2026-12-21: staged Avowed offline (68G, 258 files) into VM 214 p2; gate install PASS 16 checks. Launch via Avowed.exe with Wine+vkd3d-proton+lvp exited before any frame; no game files modified.
PHASE 2026-12-21T18:04:31Z 1716740 L6-integrator install PASS
NOTE 2026-12-21T18:04:31Z 1716740 L6-integrator 2026-12-21: VM 214 root resized 512G->1TiB (GPT/partition/ext4 grow, 536G free after resize); staged 126G offline from NAS; gate install PASS 16 checks (evidence/games/1716740/20261221T1757Z). Launch not yet tested.
PHASE 2026-12-21T18:04:31Z 2623190 L6-integrator install PASS
NOTE 2026-12-21T18:04:31Z 2623190 L6-integrator 2026-12-21: VM 214 root resized 512G->1TiB (GPT/partition/ext4 grow, 536G free after resize); staged 119G offline from NAS; gate install PASS 16 checks (evidence/games/2623190/20261221T1804Z). Launch not yet tested.
PHASE 2026-12-21T18:11:39Z 1716740 L6-integrator launch FAIL
NOTE 2026-12-21T18:11:39Z 1716740 L6-integrator 2026-12-21: launch attempt with Wine+vkd3d-proton+lvp exited before any frame; install remains PASS 16 checks.
PHASE 2026-12-21T18:11:39Z 2623190 L6-integrator launch FAIL
NOTE 2026-12-21T18:11:39Z 2623190 L6-integrator 2026-12-21: launch attempt with Wine+vkd3d-proton+lvp exited before any frame; install remains PASS 16 checks.
NOTE 2026-12-21T18:13:49Z 1689620 L6-integrator 2026-12-21 EAC review: log shows CDN TLS failure SSL connect error (35) / curl 35 then null client result code 506; Wine secur32 lacks schannel support, so blocker is partly HobbyOS/Wine TLS gap and not encoded as BLOCKED(external). Per Sarah, anti-cheat-blocked games skipped.
PHASE 2026-12-21T18:31:52Z 1062090 L6-integrator launch PASS
NOTE 2026-12-21T18:31:52Z 1062090 L6-integrator 2026-12-21: launch PASS recorded (first frame 4.01s via Wine virtual desktop); desktop shows Wine Desktop window but no playable menu/input yet. Play/save remain.
BLOCK 2026-12-21T18:36:09Z 1689620 L6-integrator BLOCKED (external): EasyAntiCheat CDN HTTP 403 / null client result 506; skip per Sarah decision
PHASE 2026-12-22T07:25:06Z 1062090 L6-integrator install PASS
PHASE 2026-12-22T07:25:06Z 1062090 L6-integrator launch PASS
PHASE 2026-12-22T07:25:06Z 1062090 L6-integrator visible PASS
PHASE 2026-12-22T07:25:06Z 1062090 L6-integrator interactive PASS
PHASE 2026-12-22T07:25:06Z 1062090 L6-integrator save PASS
PHASE 2026-12-22T07:25:06Z 1062090 L6-integrator audio NO_PULSEAUDIO_PROCESS
PHASE 2026-12-22T07:25:06Z 1062090 L6-integrator perf PASS (17.03s launch; 302s play)
UPDATE 2026-12-22T07:25:06Z 1062090 L6-integrator evidence=evidence/games/1062090/20261222T0637Z
DONE 2026-12-22T07:25:06Z 1062090 L6-integrator verdict=PASS evidence/games/1062090/20261222T0637Z
UPDATE 2026-12-22T07:25:27Z 1062090 L6-integrator evidence=evidence/games/1062090/20261222T0637Z
```

---

## 6. Quick links

- `games_goal.md` — goal, per-game DoD, verification steps, constraints, open unknowns.
- `games_plan.md` — §2 state snapshot, §2.2 inventory, §4 tasks M0–M5, §7 lanes/interfaces,
  §Appendix A commands.
- Existing evidence/precedent: `docs/cyberpunk.md`, `docs/cp-p9.md`, `docs/steam.md` (historical),
  `docs/steam-x64-evidence.md`, `docs/chrome-acceptance-report.md`, `tools/steam/`,
  `tools/cp/`, `tools/evidence_rig.py`.
- Never commit game assets. Keep VM 214 snapshot/working Steam state safe.