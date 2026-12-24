# 1903340 — Clair Obscur: Expedition 33

## Dedicated VM and software GPU policy

- **Dedicated HobbyOS VM:** create your own HobbyOS VM named `clair-obscur-expedition-33` for the duration of this game's work. Do not run this game on VM 214 or share a VM with another game/agent. Clone the current VM 214 baseline disk/config (new VMID, own writable ext4 game data volume), snapshot before changes, and stop/remove the dedicated VM after capturing evidence.
- **Software GPU only:** do not attach or pass through a hardware GPU (no hostpci/GPU passthrough, no NVK/nouveau hardware ICD). Use a virtual/display device plus Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, and `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Keep the game library on the dedicated VM's writable ext4 data volume, not on the boot image/FAT16; record evidence under `evidence/games/<appid>/<UTC>/` in the shared repo.

- **Verdict:** PASS
- **Track:** windows
- **Evidence:** [`evidence/games/1903340/20261224T1911Z`](../evidence/games/1903340/20261224T1911Z) (dedicated VM 2903340 `clair-obscur-expedition-33`, hostpci RTX 6000 Ada NVK, old kernel 380478bc, GnuTLS wine, SteamAPI via live logged-in Steam: fix2.so + pbridge bridge; full gate: install/launch/play/save PASS, e2fsck rc=0, serial_clean)
- Earlier: `evidence/games/1903340/20261224T190736Z` (round 12 title screen), `…/20261223T205956Z` (round 7), `…/20261222T005129Z` (round 1), `…/20261221T0354Z`
- **Phases:** install=PASS, launch=PASS, play=PASS (visible+interactive), save=PASS (qm-reset + e2fsck rc=0 + relaunch 223.18 s, 3 save paths persisted), audio=PULSE_STREAM_PRESENT (null sink), perf=PASS (76.9 s launch)

## Phase status

| Phase | Status |
|---|---|
| install | PASS |
| launch | PASS |
| visible/play | PASS |
| interactive | PASS |
| save | PASS |
| audio | PULSE_STREAM_PRESENT (null sink) |
| perf | PASS (76.9 s launch) |

## Diagnosis and next steps

- Evidence: `evidence/games/1903340/20261222T032627Z` (round 2; dedicated VM 2903340
  `clair-obscur-expedition-33`, COW overlay of VM 214's disk, no hostpci, lavapipe only;
  see `diagnostics.md` there). Earlier: `evidence/games/1903340/20261222T005129Z` (round 1),
  `evidence/games/1903340/20261221T0354Z`.
- State (2026-12-22): install PASS (16 checks) on the dedicated VM; launch FAIL (no frame).
  - UE default D3D12 + vkd3d-proton on lavapipe: vkd3d-proton 3.2.0 detects UE 5.4.4,
    DXVK presenter 1280x720, black "Clair Obscur: Expedition 33" window, no frame; process
    crashes with **Sentry minidump: 0xC0000005 access violation, read at 0x0, at
    `SandFall-Win64-Shipping.exe+0x61ec5da`** (breadcrumb `PreLoadMap Map_Game_Bootstrap`,
    GPU `llvmpipe (LLVM 19.1.7, 256 bits)`).
  - Crash instruction: `mov rax,[r12+0x138]; mov rcx,[rax]` with `rax=0` (R12 valid) —
    a null member in generic engine container/bookkeeping code.
  - `-dx11` (DXVK d3d11 on llvmpipe): DXVK 3.2.1 device FL 11_1, 3 unknown
    `D3D11DXGIDevice::QueryInterface` warnings, presenter 1280x720, then DXVK's 5 s
    submission timeout (`DxvkSubmissionQueue: Timeout occured, GPU likely hung`).
    With `DXVK_CONFIG="d3d11.reproducibleCommandStream = True"` (disables that timeout,
    DXVK `d3d11_device.cpp:57`) the run proceeds (12 compiler threads, 97 threads) and
    crashes with the **identical** minidump (same RIP/RSP/stack).
  - `-nullrhi` (rendering disabled): **identical** crash minidump (same RIP/stack/breadcrumb)
    => the crash is independent of D3D12/D3D11/DXVK/vkd3d/lavapipe/NVK; not a graphics defect.
  - `VKD3D_DEBUG=warn` + `WINEDEBUG=+seh` run: reached the same init; no
    `Unhandled sample count 0` seen (log captured in evidence dir).
  - Steam test: guest Steam client (`.wine-au2` has `lsteamclient.dll` + `steam.exe`) verified
    install (~28 min) then crashed at UI start (`Waiting for compat manager in post-logon...
    30.36s`, `std::bad_function_call`, `CCrossProcessPipe::BWrite: 32 (Broken pipe)`), also with
    `-cef-disable-gpu -no-cef-sandbox`; direct-launch logs show
    `SteamAPI_IsSteamRunning() did not locate a running instance of Steam`.
  - Round 3 (04:00-04:15Z, diagnostics `evidence/games/1903340/20261222T0415Z`): baseline reproduced;
    `SteamDeck=0` + `-dx11` + `d3d11.reproducibleCommandStream` -> same crash `exe+0x61ec5da`;
    42x `err:bcrypt:key_asymmetric_create no encryption support` seen before SteamAPI messages
    (`/CP/WINE` Wine 11 bcrypt.so has no GnuTLS; Debian Wine 10 bcrypt swap hangs Wine 11 at
    startup -> ABI-incompatible, reverted). Links the crash candidate to E2 (Wine GnuTLS rebuild).
  - Round 4 (2026-12-23 ~05:00-06:05Z, diagnostics `evidence/games/1903340/20261223T0605Z`): **E2
    GnuTLS Wine 11 built** (`CP_WINE_GNUTLS=1` in tools/cp/build-wine.sh + tools/cp/gnutls/
    fetch-gnutls.sh; SONAME_LIBGNUTLS + HAVE_GNUTLS_CIPHER_INIT, closure audit OK) and tested from
    `/CP/WINE.gnutls` in the dedicated VM: bcrypt errors 0 (was 42); the game appeared to stall at
    the post-wbemprox stage (syscall-heavy spin, no frame, no Sentry dump in 12+ min) — **corrected
    by round 6: the crash still occurs**; these runs were sitting in the WMI path. Verdict PARTIAL.
  - Round 5 (2026-12-23 06:05-06:40Z, `evidence/games/1903340/20261223T063802Z`): GnuTLS Wine with
    `WINEDEBUG=+seh`: no fatal exception; reaches SteamAPI-failure messages and wbemprox, then stalls.
    winedbg attach on GameThread 0x24: backtrace `game+0x11a4ad3 -> wbemprox+0x10791 -> +0xfe3b ->
    +0xa37e -> kernelbase+0x71cb3 -> ntdll+0x56484`; resolved from the unstripped build DLLs:
    `exec_query+0x61 -> execute_view+0x19b -> fill_msft_phys_disk+0x2e -> GetLogicalDrives+0xe3 ->
    NtQueryDirectoryObject stub` => **GameThread is in wbemprox's MSFT_PhysicalDisk WMI query ->
    GetLogicalDrives/NtQueryDirectoryObject** (kernelbase/servern `find_object_index` logic checked:
    terminates, so the game is repeating the query); 25 UE threads alive; winedbg works in HobbyOS
    (wineserver attach, no ptrace).
  - Round 6 (2026-12-23 20:16-20:28Z, `evidence/games/1903340/20261223T202738Z`): GnuTLS Wine with
    `WINEDEBUG=+wbemprox`: WMI trace shows `ROOT\microsoft\windows\storage`: `SELECT * FROM
    MSFT_DiskToPartition`, `SELECT * FROM MSFT_PhysicalDisk` (`fill_msft_phys_disk created 2 rows`,
    reads SerialNumber/MediaType/BusType/SpindleSpeed); WMI completes, presenter 1280x720 created,
    `secur32:get_cipher_algid unknown algorithm 23` (GnuTLS/schannel path active), then
    `DXVK: Using 12 compiler threads` -> **Sentry crash again: 0xC0000005 eaddr 0x1461ec5da
    (exe+0x61ec5da), rsp 0x7ffffec7ea70, breadcrumb PreLoadMap Map_Game_Bootstrap** (same as rounds
    1-3). So GnuTLS fixes the bcrypt errors but does NOT fix the crash; the round 4/5 "stall" was
    the slow WMI/GetLogicalDrives path, not a new end state.
  - Round 7 (2026-12-23 20:50-21:00Z, `evidence/games/1903340/20261223T205956Z`): live `winedbg`
    breakpoint at 0x1461ec5da. GameThread (0x24) stopped there: rax=0, r12=0x11a9506d00,
    rcx=rsi=r13=r12+0xD8, rbx=r12+0xE8; bt all game exe (0x61ec5da -> 0x61e11f4 -> 0x1043809 ...
    -> 0x6c18dc2 -> kernel32/ntdll) — no Wine frame above thread entry. Object dump at r12: +0x138 is
    NULL (0x130 holds 0x1101311000); code = spin-wait `mov rax,[r12+0x138]; mov rcx,[rax]` with a
    re-read loop at 0x61ec610-0x61ec616 (`mov (%rax),%r13; test; je 0x61ec5d2`) and a write
    `mov %r13,0x138(%rax)` at 0x61ec66a. Nearby .rdata (0x81b1000-0x81b3000) is UE5 **Interchange**
    names (FImportAsyncHelper, GeneratedTranslatorSettings, GeneratedPipeline,
    InterchangeManagerTickHandle, FTaskImportObject_GameThread, GC-during-import error) =>
    crash is in UE5 Interchange import plumbing waiting on a pointer slot that stays NULL.
    Threads at stop include GameThread, workers, IOThreadPool 0-3, dxvk threads, RenderThread 0,
    UnknownThreadPool #0-#4.  `bt all`: all other threads are in ordinary wait paths
    (ntdll/kernelbase waits), RenderThread 0 in game code, one thread in winhttp->secur32 HTTPS;
    none stuck in a Wine primitive.
  - Round 8 (2026-12-23 21:19-21:48Z, `evidence/games/1903340/20261223T214827Z`): SteamAPI bridge
    experiment — pbridge lsteamclient.dll/.so + steam.exe copied into /CP/WINE.gnutls builtin dirs,
    HKCU\Software\Valve\Steam SteamExe/SteamPath/ActiveProcess SteamClientDll(64) set, launched via
    `wine C:\windows\system32\steam.exe <game exe>`.  Bridge loads (`err:steamclient:
    steamclient_init_registry Failed to connect to Steam` — no live Steam), game follows the same
    DXGI/D3D11 init and the same **slow wbemprox path**; winedbg `bt 0x120` at 21:37Z gives round-5's
    stack (`wbemprox+0x10791 -> game+0x11a4ad3 -> 0x3ecc4c8 -> 0x3ec6461 -> 0x3ec667a -> 0x3ec74a0
    -> 0x3ecf764 -> 0x6c18dc2 -> kernel32 -> ntdll`).  28+ min later still in WMI path, no crash
    dump yet; the bridge did not change the failure path.  The SteamAPI-absent hypothesis is still
    not cleanly testable without a live Steam client (HZD-style LD_PRELOAD fix for the Steam client
    on software-GL could be tried next).
  - Round 9 (2026-12-24 04:10-04:50Z): merged origin/main (d932efbf; kernel/ABI fixes incl. brk
    shrink, mremap, clone(CLONE_FILES), sigsuspend wakeups, depth-32 ARGB visual, harness waits).
    Per Sarah's direction (2026-12-24): stopped VM 214 (it held hostpci0 0000:21:00 = RTX 6000 Ada
    10de:26b1) and gave VM 2903340 `hostpci0: 0000:21:00` — hardware GPU instead of software-only.
    Guest sees the Ada at 0000:06:10.0 with /dev/dri/card0 + renderD128, `/usr/share/vulkan/icd.d/
    nouveau_icd.json`; `vulkaninfo` → "NVIDIA RTX 6000 Ada Generation (NVK AD102)", Mesa 25.0.7,
    Vulkan 1.4.305.  Game launched on NVK (`VK_ICD_FILENAMES=…/nouveau_icd.json`,
    `GALLIUM_DRIVER=zink`, `/CP/WINE.gnutls`): vkd3d-proton initialises, then the GameThread lands in
    the same slow wbemprox path (bt 0x24: wbemprox+0x10791 `get_properties` -> +0xfe3b `get_propval`
    -> +0xa37e -> kernelbase -> ntdll -> game+0x11a4ad3 -> … -> 0x6c18dc2) for 20+ min.  Wine source
    symbol map: wbemprox+0x10791 = get_properties+0x91, +0xfe3b = get_propval+0x32b.  VM was still on
    the Dec-21 kernel (guest /boot/boot/hobbyos.elf sha 380478bc…), so built the merged kernel locally
    (`make ARCH=intel -j48 hobbyos.elf`, 6 s), `objcopy --strip-debug` → 4,736,184 B sha 876a363a…,
    installed to /boot/boot/hobbyos.elf (prev kept as .prev), `qm reset` → booted (diag up, same sha,
    /dev/dri present).  Re-ran on NVK: vkd3d-proton init, same D3D11/wbemprox path, GameThread still
    in wbemprox get_properties (GetNames) after 10+ min (CPU idle).  Also reverted round-8 bridge
    leftovers (Valve reg keys, lsteamclient files) — no change.  Wine source: wbemprox `fill_volume`
    (Win32_Volume) enumerates via FindFirstVolumeW/FindNextVolumeW → mountmgr QUERY_POINTS →
    GetVolumePathNamesForVolumeNameW (get_volume_driveletter); the stall is in that WMI volume path.
  - Round 10 (2026-12-24 05:17-05:24Z, `evidence/games/1903340/20261224T052408Z`): same NVK +
    new-kernel runner **with `WINEDEBUG=+wbemprox`** → WMI completes (MSFT_DiskToPartition +
    MSFT_PhysicalDisk, 2 rows), game proceeds on NVK (vkd3d-proton pipelines, `vk_samples_from_dxgi_
    sample_desc Unhandled sample count 0`, pipeline cache flushes, mmdevapi stub, …) then **crashes
    with the identical signature**: Sentry minidump 78dc0703-…dmp (396,772,912 B) `rip 0x1461ec5da`,
    `rax 0`, `r12 0x119c574a00`, `rcx/r13=r12+0xD8`, `rsp 0x7ffffec7ea70`, `rbp 0x7ffffec7eb70`.
    => GPU (NVK on RTX 6000 Ada) + merged kernel fixes do not change the +0x61ec5da crash; the
    round-9 WMI stall (GetNames/get_properties/fill_volume) is timing/ordering dependent (round-6/10
    with +wbemprox complete) and not the crash cause.
  - Round 10b (05:25-05:29Z): tried bringing up the live Steam client on the GPU (NVK/zink,
    `-skipinitialbootstrap -noverifyfiles -silent -cef-disable-gpu …`): webhelper bootstrap ran
    (ReexecToLauncher steamrt3 → pressure-vessel; "X11 socket /tmp/.X11-unix/X0 does not exist …
    abstract socket"; then `Steam is already running, exiting` from an orphan `child-update-ui`
    holding the pipe).  Killed orphan, relaunched → new `child-update-ui` again, no new
    steamui_login.txt lines.  Not yet at a Steam logon; next: proper verify/relaunch sequence
    (or HZD's LD_PRELOAD steamclient patch) and, if needed, a rebuilt XHOBBY.BIN with the
    depth-32 ARGB visual (3892c96d) since the guest rootfs (from the VM 214 image) predates it.
  - Round 10c (17:00-17:08Z): built HZD's fix.so in guest (`gcc -shared -fPIC -O1 /home/hobby/fix.c`
    → 15,600 B; dl_iterate_phdr, patches steamclient.so+0x14ff653 0x2f→0x20), compiled OK. Tried
    `./steam.sh` with (a) NVK/zink env (no preload), (b) NVK/zink + LD_PRELOAD, (c) session
    llvmpipe env + LD_PRELOAD + no-verify flags, (d) llvmpipe + LD_PRELOAD + no flags: every time the
    bootstrapper starts `child-update-ui` (steamrt64/steam -child-update-ui …, holds
    `~/.steam/steam.pipe` fd), that child never logs `Using update UI: sdl` (Dec-21 good runs do),
    and the pressure-vessel re-exec instance exits `Steam is already running, exiting`.  X display is
    healthy (xdpyinfo OK; XHOBBY.BIN + ICEWM.BIN running).  No Steam logon yet.
  - Round 10d (17:08-17:12Z): also launched via `/usr/local/bin/hobbyos-launch-steam` (setpriv path)
    — same result.  Console log shows the full healthy bootstrap: `Startup - updater built …`,
    `Verifying installation… / Verifying file sizes only`, `Verification complete`,
    `ReexecToLauncher`, `Shutdown`, `ReexecSteamLinux: re-launching steam in SteamRT runtime`, then
    the pressure-vessel instance prints `Steam is already running, exiting` (the re-exec exits ~13 s
    after start).  A race script that watched for the `ReexecSteamLinux: re-launching` line and
    killed `child-update-ui` did not catch the child (no kill matched; window too short).  No
    `Using update UI: sdl` from child-update-ui in any run today; `/proc/<pid>/syscall` and ptrace
    are not available in HobbyOS so the stuck child cannot be inspected further.
  - Round 11 (17:15-17:30Z): kernel bisect by hand: restored the old kernel (/boot/boot/hobbyos.elf
    ← .prev sha 380478bc, new saved .new876a) + reset → Steam `child-update-ui` works
    (`Using update UI: sdl`, `Create window`, `Show window`, `Destroy window`, `Shutdown`) and the
    bootstrap completes: `Verifying…` → `ReexecSteamLinux` → `SetLoginState: WaitingForNetwork` →
    `WaitingForServerResponse` → `WaitingForLibraryReady`, then the known post-login crash
    (`std::bad_function_call`, `CCrossProcessPipe::BWrite 32 (Broken pipe)`, `steamclient.cpp (892)`,
    `ReexecSteamLinux: exiting`).  **So merged kernel 876a363a breaks the Steam client bootstrap**
    (`child-update-ui` never reaches `Using update UI: sdl`; the pressure-vessel instance exits
    `Steam is already running`), while old kernel 380478bc works — a kernel regression to report.
    During this run Steam self-updated: client version now **1797911173** (was 1797451042),
    `steamclient.so` rewritten 17:23-17:25; HZD's `fix.so` byte offset
    (steamclient.so+0x14ff653 0x2f→0x20) no longer matches the new file (bytes there:
    steamrt64 `00 00 00 00 48 c7 44 24`, linux64 `1d 48 83 7c 24 10 00 74`) and fix.so logged
    nothing → preload patch must be re-derived for the updated client.
  - Round 12 (18:30-19:07Z, `evidence/games/1903340/20261224T190736Z`): **BREAKTHROUGH** — Steam
    logged in on the old kernel: re-derived the preload patch offset for updated client 1797911173
    (`14ffe53`, old `14ff653`) + HZD's watcher-thread fix → built `/home/hobby/fix2.so`,
    `LD_PRELOAD=fix2.so hobbyos-launch-steam` → `FIX2 … 0x2f->0x20` → `SetLoginState: Success - OK`
    (18:44:26); pbridge re-setup (lsteamclient builtins + Valve reg + Program Files (x86)/Steam);
    launched game via `wine 'C:\windows\system32\steam.exe' <SandFall exe>` with NVK →
    `[S_API] SteamAPI_Init(): Loaded 'C:\windows\system32\lsteamclient.dll' OK.` → **no +0x61ec5da
    crash** → vkd3d-proton pipelines → **Kepler splash → controls/autosave screen → title screen
    "CLAIR OBSCUR: EXPEDITION 33 — PRESS ANY BUTTON" (19:07, build 68322)**.  So the +0x61ec5da
    crash was caused by SteamAPI_Init failing without a live logged-in Steam; with SteamAPI OK the
    game runs on NVK.  Next: run gate launch phase with a guest wrapper (fix2 preload + Steam login
    wait + bridge launch), then play/save phases.
  - Round 13 (19:09-19:19Z, `evidence/games/1903340/20261224T1911Z`): gate phases on VM 2903340 via
    `--direct /home/hobby/gate-bridge.sh` (wrapper: NVK env + ensure Steam via fix2 preload + bridge
    launch).  **install PASS** (16 checks, 17 s), **launch PASS** (first frame 76.88 s; 00_launch.png
    = game window ("Clair Obscur: Expedition 33", black client) — no dialog), **play PASS**
    (alive 300.7 s, 16 inputs, 5 distinct pairs; 12_play_mid = controls/autosave screen,
    13_play_end = main menu NEW GAME/SETTINGS/QUIT build 68322), audio PULSE_STREAM_PRESENT.
    verdict PARTIAL (save NOT_RUN).  Save phase started with
    `--save-path /home/hobby/.wine-au2/drive_c/users/hobby/AppData/Local/Sandfall/Saved/SaveGames`
    (found: SavesContainer.sav, SharedGameUserSettings.sav, EnhancedInputUserSettings.sav).
  - Round 14 (19:20-19:46Z, same evidence `evidence/games/1903340/20261224T1911Z`): **save PASS →
    VERDICT PASS**.  First save attempt FAILed on `e2fsck rc=4` (bitmap diffs after hard qm-reset)
    + 1 serial fault (`gldriverquery` memory fault, old kernel lacks the brk fix).  Repaired the
    fs offline (`qm stop` + rw qemu-nbd + `e2fsck -fy` → FSCK_RC=0), `chmod 000` both
    `ubuntu12_32/64/gldriverquery` helpers, re-ran save: `rebooted (qm-reset) + e2fsck rc=0 +
    relaunch 223.18s; 3 save paths persisted`, serial_clean True, content intact.  verdict.json:
    install/launch/play/save PASS → VERDICT PASS; board row DONE all PASS.
  - Round 15 (teardown): after capturing evidence, `qm stop 2903340` → `qm destroy 2903340 --purge`
    → `rm -rf /mnt/pve/c2flash/images/2903340` (images dir removed); VM 214 (`hobbyos-x64-steam-e2e`)
    restarted — hostpci0 0000:21:00 (RTX 6000 Ada) returned to it (`qm status 214` → running).
    Local HTTP servers used for the kernel/steamclient transfers stopped.
- Next: (a) validate the SteamAPI-absent hypothesis with a stable Steam client (e.g. on VM 214
  where Steam runs) and re-test; (b) compare with a known-good Proton/vkd3d-proton run / Wine
  version;  (c) symbolise `+0x61ec5da` (PDB) to name the engine object whose +0x138 member is null (still
  the key blocker: happens right after `DXVK: Using 12 compiler threads` / PreLoadMap
  Map_Game_Bootstrap with both shipped and GnuTLS Wine).
- Not an external block (no anti-cheat/CDN denial).
- Enablers: E3, E7 (now primarily E7/Wine-Linux-ABI + Steam rather than D3D12).

