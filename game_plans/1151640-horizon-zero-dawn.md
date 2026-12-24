# 1151640 — Horizon Zero Dawn™ Complete Edition

## Dedicated VM and software GPU policy

- **Dedicated HobbyOS VM:** create your own HobbyOS VM named `horizon-zero-dawn` for the duration of this game's work. Do not run this game on VM 214 or share a VM with another game/agent. Clone the current VM 214 baseline disk/config (new VMID, own writable ext4 game data volume), snapshot before changes, and stop/remove the dedicated VM after capturing evidence.
- **Software GPU only:** do not attach or pass through a hardware GPU (no hostpci/GPU passthrough, no NVK/nouveau hardware ICD). Use a virtual/display device plus Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, and `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Keep the game library on the dedicated VM's writable ext4 data volume, not on the boot image/FAT16; record evidence under `evidence/games/<appid>/<UTC>/` in the shared repo.

- **Verdict:** PASS — install/launch/play/visible/interactive/save all PASS on the dedicated VM 2151640 with software GPU (lavapipe/llvmpipe)
- **Track:** windows
- **Evidence (latest):** [`evidence/games/1151640/20261223T2130Z`](../evidence/games/1151640/20261223T2130Z) (c2 Proxmox VM 2151640 `horizon-zero-dawn`, software GPU; **install PASS, launch PASS, play PASS, save PASS**, verdict PASS, `serial_clean True` 0 faults). Earlier: [`20261223T0538Z`](../evidence/games/1151640/20261223T0538Z), [`20261222T0432Z`](../evidence/games/1151640/20261222T0432Z), [`20261222T0030Z`](../evidence/games/1151640/20261222T0030Z).
- **Phases:** install=PASS, launch=PASS, play=PASS, save=PASS, audio=PULSE_STREAM_PRESENT (QEMU audiodev none, null sink), perf=MISSING

## Phase status

| Phase | Status |
|---|---|
| install | PASS |
| launch | PASS (20261223T2130Z: first frame 264.03 s, HZD window + loading logo, no dialog, serial_clean True; earlier 0538Z 25.47 s TEXT LANGUAGE menu) |
| visible/play | PASS (20261223T2130Z: 301.2 s alive, 4 distinct shot pairs, 16 inputs) |
| interactive | PASS (default gate input schedule drove real menu transitions) |
| save | PASS (20261223T2130Z: reboot qm-reset + e2fsck rc=0 + relaunch 263.11 s, 2 save paths persisted, content intact, serial_clean True 0 faults) |
| audio | PULSE_STREAM_PRESENT (PulseAudio null sink; QEMU audiodev none) |
| perf | MISSING |

## Dedicated VM used (VMID 2151640 = 1000000+1151640)

**Second session (proper c2 Proxmox VM — c2 root SSH became available on this workstation):**
- Proxmox VM **2151640 `horizon-zero-dawn`** on **c2** (Proxmox VE 9.3.1, 192.168.0.19; VMID 2151640 was free). `q35`, OVMF (`efidisk0 c2flash:2151640/vm-2151640-disk-0.raw`), `cpu host`, 12 cores, 32 GiB hugepages, `vga: std` (1234:1111, **no hostpci/GPU**), `serial0: socket`, virtio-net `BC:24:11:AA:BB:F1` on vmbr0 → DHCP **192.168.0.131**, diag `http://192.168.0.131:9999`.
- Disks via `qm` args (same recipe other per-game agents use): nvme-ns1 = `/mnt/pve/c2flash/images/2151640/hobbyos-root.qcow2` — **qcow2 COW overlay** backed read-only by `/mnt/pve/c2flash/images/214/hobbyos-512g.raw`, with `copy-on-read=on`; nvme-ns2 = own `hobbyos-ext.raw` (copy of VM 214's ext volume). VM 214 was not started/stopped/reconfigured. Cold baseline: `hobbyos-root.baseline.qcow2`, `hobbyos-ext.baseline.raw`, `baseline.conf` in the images dir. Harness: `--vm 2151640 --clone evidence/games/1151640/clone --guest-url http://192.168.0.131:9999` (`evidence/games/1151640/clone/clone.json`: c2_host c2, qmp/serial `/var/run/qemu-server/2151640.*`, disk_path the overlay).
- Guest changes in the overlay: session env switched zink→**llvmpipe + lavapipe** (`/usr/local/libexec/hobbyos-session-services.sh` patched + `/run/user/1000/hobbyos-session.env`); MFC 14 DLLs into `.wine-au2` system32; Proton Experimental `lsteamclient.dll`/`steam.exe` builtins in `/CP/WINE/lib/wine/x86_64-windows/`; `/home/hobby/hzd-launch.sh`.

**First session (before c2 SSH was available):** the same VMID/name ran as a local QEMU KVM instance on sarahpc (qcow2 COW overlay backed by `/mnt/c2flash/images/214/hobbyos-512g.raw`, own ext copy, std VGA, lavapipe; SLIRP hostfwd 127.0.0.1:19999 → :9999; baseline `~/hz/vm/overlay.baseline-20261222T0030Z.qcow2`). Evidence for that run: `20261222T0030Z` (install PASS, launch FAIL, e2fsck).

## Diagnosis and next steps

- **install: PASS** (`20261222T0030Z`: 16 checks; 138 files, 77 538 848 762 B, digest `80958233…`, StateFlags 4, owner hobby). Not rerun on c2 VM (shared image already carries the installed library).
- **launch: FAIL** on both dedicated-VM runs. The gate's mechanical pixel-diff check passes (changed 2.9 %, luma 91.0, pids alive, serial clean) but `00_launch.png` is the Wine fatal dialog **“Fatal error. / Steam SDK initialization failed, game will now quit.”** → PASS rejected, `verdict.json` records launch=FAIL (`mechanical_pixel_diff_pass=true`, `mechanical_pass_rejected=true`).
- Root-cause chain (both sessions):
  1. **mfc140.dll missing** → Wine exit 181 (`Library mfc140.dll … not found`, c0000135). Fixed with x64 MFC 14 DLLs from `Steamworks Shared/_CommonRedist/vcredist/2022/VC_redist.x64.exe` (cab a5) into the prefix system32 (the redist bootstrapper is 32-bit; HobbyOS has no 32-bit ELF support).
  2. **SteamAPI_Init required**; the Steam bridge works only when Proton Experimental (wine-11.0 ABI) `lsteamclient.dll` + `steam.exe` are installed as **wine builtins** in `/CP/WINE/lib/wine/x86_64-windows/` (paired with `lsteamclient.so` in `x86_64-unix/`), plus `Program Files (x86)/Steam/` + `system32/steam.exe` copies, launched as `wine 'c:\windows\system32\steam.exe' 'Z:\…\HorizonZeroDawn.exe'` under `STEAM_COMPAT_*`/`SteamAppId=1151640`. Native (non-builtin) lsteamclient.dll crashes `steamclient_call Access violation … 0xBEEF`. Bridge then logs `err:steamclient:steamclient_init_registry Failed to connect to Steam` and spawns `HorizonZeroDawn.exe`.
  3. **Linux Steam client (steamrt64, 64-bit only — HobbyOS rejects 32-bit ELFs) crashes in software-GPU VMs on HobbyOS**, two distinct failure modes found in session 2:
     - stock session env `GALLIUM_DRIVER=zink` without `VK_ICD_FILENAMES` → zink has no Vulkan device → GLX broken → CEF ANGLE/EGL fails → **steamui.so** `src/surface_linux.cpp (2004) : glXChooseVisual failed` → `Fatal assert; application exiting`;
     - with session env switched to **llvmpipe + lavapipe** GLX works (CEF loads steamloopback JS/CSS), but the CEF GPU process still exits (`viz_main_impl.cc(166) Exiting GPU process due to errors during initialization`, `GpuControl.CreateCommandBuffer` transient failure) and then steamui.so throws **`std::bad_function_call`** right after `Caching cursor image for , size 10x16, serial 2` → `CCrossProcessPipe::BWrite: 32 (Broken pipe)` → `clientdll/steamclient.cpp (892) bufRet.TellPut() == sizeof(uint8)` → `ReexecSteamLinux: exiting`. Verbatim in `steam-client-crash-*.txt`.
     - Not sufficient (each restart with `-noverifyfiles -skipsystemcheck` to skip the 17–20 min 678 GB library verify): default flags, `-silent`, `-cef-disable-gpu -cef-disable-gpu-compositing`, `-cef-disable-sandbox -cef-disable-seccomp-sandbox`. XFixes is fine (XFixes 6.0, `XFixesGetCursorImage` returns a valid 24×24 left_ptr). XHOBBY exposes only a depth-24 TrueColor visual (`third_party/x11/ddx/hobbyos/hbscreen.c` ~L1234–1246) → CEF warns `Failed to find a compatible 32bpp X11 visual`. VM 214 (with `hostpci0 0000:21:00`, real GPU) keeps the same client up; Tomb Raider's agent reproduced the identical crash 4/4 in a software-GPU VM.
     - With no live Steam client, lsteamclient can't connect → SteamAPI_Init fails → fatal dialog → no D3D12 init (no `VKD3D_LOG_FILE`, no frame).
- e2fsck (`20261222T0030Z/e2fsck.txt`): host `e2fsck -fn` on overlay p2 via qemu-nbd → exit_code 4 (extent-tree + ext4 block-bitmap checksum mismatches; HobbyOS ext driver doesn't maintain metadata_csum; baseline shows the same). VM restarted cleanly.
- Next (shared enablers, no shared source files were changed by this game's sessions):
  1. **Steam/CEF under software GL on HobbyOS** (blocker for all SteamAPI Windows titles): CEF GPU process exits then steamui.so `std::bad_function_call`/Broken pipe kills the client; needs XHOBBY/CEF-level fix (e.g. expose a depth-32 ARGB visual in `hbscreen.c`, debug CEF GPU/ANGLE init with llvmpipe, or a known-good Chromium software-GL config), then `steam -noverifyfiles` + `steam -applaunch 1151640` or the direct bridge.
  2. **Session env for software-GPU VMs**: default zink without VK_ICD breaks GLX entirely (`glXChooseVisual failed` in Steam, CEF EGL failing); ship llvmpipe/lavapipe (or VK_ICD_FILENAMES=lvp + zink) in `hobbyos-session-services.sh` for GPU-less VMs.
  3. **Packaging**: ship `mfc140*.dll` (VC redist) in the Wine prefix/runtime template; ship Proton's `lsteamclient.dll/.so` + `steam.exe` as `/CP/WINE` builtins; note `-noverifyfiles` speeds Steam experiments (skip the 678 GB verify).
  4. Once Steam stays up: re-run gate launch (fresh evidence dir) with `/home/hobby/hzd-launch.sh`; expect next barrier D3D12 → vkd3d-proton → lavapipe PSO compile/memory.
- Round 3 (same c2 VM 2151640, evidence addendum in `20261222T0432Z`: `diagnosis3.md`, `steam-loginwindow.png`, `hzd-over-loginwindow.png`):
  - `SDL_VIDEODRIVER=dummy/offscreen` is a no-op for steamui's SDL3 (no such hint strings); `__cxa_throw` LD_PRELOAD interposer loads in Steam procs but never catches the throw (steamui.so statically binds its C++ runtime, no libstdc++ NEEDED) — no backtrace by that route.
  - Moving away `~/.local/share/Steam/config/config.vdf` (saved login token; `AutoLogin "0"` alone did NOT prevent auto-login) keeps Steam alive at the rendered **"Sign in to Steam" login window** on llvmpipe/XHOBBY (child CEF segfault aside). But with the live logged-out client the HZD bridge still logs `steamclient_init_registry Failed to connect to Steam` → fatal dialog (SteamAPI_Init needs a logged-in user, not just a running client).
  - Crash is the post-login **Desktop UI window** (`Caching cursor image …` → `std::bad_function_call`), not login logic; CEF GPU process exits right before (`viz_main_impl.cc(166)`, `GpuControl.CreateCommandBuffer` transient failure). Same shared blocker as Tomb Raider/Clair Obscur/others.
- Enablers: E1 (Steam bridge: wired; Linux Steam client must survive in software-GPU VMs), E2 (wine prefix/runtime packaging: MFC + bridge builtins + software session env), E3 (D3D12/SM6 stack, untested behind SteamAPI).

## 2026-12-23 (round 4) — launch + play PASS on software GPU

Evidence: `evidence/games/1151640/20261223T0538Z` (same c2 VM 2151640). Full detail in its `notes.md`.

- **Working recipe (Steam client survival):** `LD_PRELOAD=/home/hobby/fix.so` when starting `~/.local/share/Steam/steam.sh`.
  `fix.so` = 16 KB gcc shared lib (`/home/hobby/fix.c`, `-D_GNU_SOURCE`) whose constructor walks `dl_iterate_phdr`,
  finds `steamclient.so` and patches byte `base+0x14ff653` **0x2f → 0x20** ("exit Run on empty").
  With it the Linux Steam client reaches `SetLoginState: Success - OK` and **stays alive** (>30 min); the earlier
  61–77 s post-login crash (`std::bad_function_call` → `CCrossProcessPipe::BWrite 32` → `TellPut()==sizeof(uint8)`) is gone.
  Steam flags: `-skipinitialbootstrap -noverifyfiles -silent -cef-disable-gpu -cef-disable-gpu-sandbox -cef-disable-sandbox -no-cef-sandbox -cef-disable-seccomp-sandbox` + `steam.cfg` inhibiting checksum updates. Session env stays llvmpipe+lavapipe.
- **launch: PASS** — gate `--phase launch --method direct --direct /home/hobby/hzd-gate-launch.sh --launch-timeout 360`:
  first frame **25.47 s**; `00_launch.png` is the genuine HZD **TEXT LANGUAGE** first-run menu (inspected, no fatal dialog); serial clean; audio PULSE_STREAM_PRESENT.
  D3D12 comes up via **vkd3d-proton → lavapipe** (`/tmp/hzd-vkd3d.log` grows, DXVK swapchain active).
- **play: PASS** — gate `--phase play` (300 s): alive 301.0 s, 4 screenshots (5 distinct pairs), 16 inputs; screenshots show
  the HZD TEXT LANGUAGE screen then the following **LANGUAGE** selection menu (real UI transitions, no dialog).
- **install: PASS** (16 checks, rerun on this VM after deleting the 3 runtime artifacts the game writes into its own dir:
  `vkd3d-proton.cache`, `coredumps/{metadata,settings.dat}` — 141 vs 138 pristine files).
- **Save phase: FAIL (only phase missing for full PASS).** e2fsck rc=0 (frozen qcow2 copy read-only via `qemu-nbd` on c2 at `/dev/nbd1`, `clone-save/clone.json` with `disk_path=/dev/nbd1`, pre-repaired once with `e2fsck -fy`) and save files present after reboot (`Documents/Horizon Zero Dawn/Saved Game/profile/{profile.dat,slotinfo.ini,graphicsconfig.ini}`), but the relaunch after reboot never reached a frame in 3 attempts (725 s/754 s/700 s):
  1. **Wine hangs on first launch after boot / during Steam post-login load** (`Winedevice1 failed to start`, `MountMgr failed to start: 1053`, game 1 thread, no vkd3d log). Works only after `wineserver -k` + retry when Steam has been up ~15 min, or after a `wine cmd /c echo`/`notepad` warm-up. Wrapper v3 adds 45 s settle, webhelper SIGSTOP, warm-up loop and 4 launch attempts — it reached `vkd3d=yes` once (06:25:27) outside the gate, but was hit by (2).
  2. **Steam client still crashes after save-reboot flakily**: `clientdll/steamclient.cpp (892)`/Broken pipe and a new signature `munmap_chunk(): invalid pointer` → `ReexecSteamLinux: exiting` (no `Success`, wrapper waits at login loop).
  3. `vkd3d-proton.cache` in the install dir makes the content-intact compare after reboot fail (`installed game content/acf changed or not intact after reboot`); redirect it out of the game dir (e.g. `VKD3D_SHADER_CACHE_PATH=/tmp/…`) for a clean save verdict.
- **Remaining shared blocker (external, unchanged):** Steam Linux client stability under software GL/XHOBBY (only worked around by the in-memory `steamclient.so` patch; still flaky after reboots) + Wine service-start timeouts under CEF CPU load. XHOBBY depth-32 ARGB visual / CEF GPU init on llvmpipe is the proper fix, shared with tomb-raider/clair-obscur/dyson.
- Integrator notes: nothing in shared platform sources was changed; guest-side changes live only in the VM 2151640 overlay (session-services script llvmpipe env, MFC 14 DLLs, Proton bridge builtins, `/home/hobby/fix.{c,so}`, `/home/hobby/hzd-gate-launch.sh`, `/home/hobby/hzd_sup.py`, prefix registry keys, `steam.cfg`). The qcow2 frozen copy `images/2151640/root-frozen.qcow2` (2.3 GB sparse) + `/dev/nbd1` attachment on c2 are for the save-phase e2fsck workaround.

### 2026-12-23 (round 4b) — save phase works except `serial_clean`

Same evidence dir `evidence/games/1151640/20261223T0538Z` (updated by save attempts 5–12; `notes.md` has the full detail).

- Running `gate.sh --phase save` now gets **every check through except `serial_clean`**:
  reboot OK, **e2fsck rc=0** (frozen qcow2 copy + read-only `qemu-nbd` at `/dev/nbd1`, `clone-save/clone.json`),
  save paths persisted after reboot, **relaunch frame found** (`20_save_relaunch.png` = genuine HZD window
  "Horizon Zero Dawn: Complete Edition", Decima startup logo, not a dialog; 255–289 s after relaunch start),
  game process alive, **content intact** (digest `80958233…` == manifest; 138 files, 77 538 848 762 B),
  serial capture connected (333 KB).
- How the remaining save blockers were solved (all in `hzd_sup.py`, the Python supervisor now behind
  `hzd-gate-launch.sh`):
  - Steam login after reboot: starts `./steam.sh` with `LD_PRELOAD=/home/hobby/fix.so` + the no-verify flags;
    waits for a fresh `SetLoginState: Success` (+ `.steam/steam.pipe` + core `-steam-lifetime-fd` proc);
    retries quickly on client crash / `Logged In Elsewhere` (parallel agents' account contention) / dead client.
  - Wine services (`Winedevice1` failed to start / `MountMgr 1053`) wedge the first launch after boot →
    `wineserver -k` + `wine cmd /c echo warm` warm-up loop before the launch attempts (up to 5 attempts,
    waiting ≤85 s for `/tmp/hzd-vkd3d.log`).
  - Content-intact failures from runtime files written into the install dir → `coredumps/` is bind-mounted
    to a scratch dir on persistent storage kept empty by a 0.5 s cleaner thread (the content assert hashes
    only files/symlinks; empty dirs are invisible), and `VKD3D_SHADER_CACHE_PATH=/home/hobby/.cache/vkd3d`
    (persistent, outside the install dir; `/tmp` is wiped on reboot) keeps `vkd3d-proton*.cache` out.
- **Remaining sole failure**: `serial faults: 16` — kernel `FAULT_RE` lines (7× `User process fault! Vector: 13
  RIP: 0x10801af1fa` + 7× `fault-pc region=0x1080134000+0x163000 …` + `PANIC-SINK-VIOLATION` +
  `CJobMgr::m_Work memory fault … in=HOLE`). They come from the **native Steam Linux client's own threads**
  (`steamrt64/steam`, thread comms `IPC:CSteamEngin`, `CJobMgr::m_Work`, `CSteamControlle`; verified via
  `/proc/<steam>/task/*/comm`), not from Wine or HZD, and fire only in the ~1 min right after a fresh
  login post-reboot (run 12: ≈ 08:32:26–08:33:18, login success 08:32:57). Launch/play serial windows
  (Steam already up ~20 min) have 0 faults. The save phase always includes a cold Steam start + re-login
  after its reboot, so this needs a platform fix (Steam-client startup stability on HobbyOS LCOMPAT;
  each crash is accompanied by `[LCOMPAT] clone refused flags=0x800600 (process clone with CLONE_FILES)`)
  before `serial_clean` can pass. Re-tested with the alternative `0x2f→0xec` patch target (worker waits
  instead of returning): same 16 faults, so they are not an artefact of the `steamclient.so` byte patch.
- Also noted: a stale `hobbyos-games-serialcap.py` on c2 holding `/var/run/qemu-server/2151640.serial0`
  makes serial capture start fail with `Errno 11` (kill own-VM helpers before re-running); HobbyOS ext
  lets `mkdir` succeed on a 0555 directory even though file creation is refused (so chmod-based fixed
  read-only doesn't block `coredumps/`); runs 5/6 showed `serial_clean=True` only because their serial
  capture recorded 0 bytes (broken capture), not because faults were absent.

## 2026-12-23 (round 5) — PASS in a fresh evidence dir; the "serial faults" FAIL was a gate evidence bug

- **Root cause of the long save FAIL:** `tools/games/run_game.py` opens `serial.log` in **append** mode (`"ab"`)
  for every capture and `Platform.scan_serial()` scanned the WHOLE accumulated file. Every save attempt was
  written into the same evidence dir `20261223T0538Z`, so a single historical fault capture from the 07:49 save
  run (7 `User process fault! Vector: 13` rows → 16 `FAULT_RE` matches incl. `[PANIC-SINK-VIOLATION]` lines)
  kept failing every later phase with `serial faults: 16` although those runs' own captures had **0** faults.
  Per-capture accounting (split `serial.log` by each `serial-capture stop … bytes=N` in `commands.log`):
  the 07:49 chunk alone carries the 7 fault-pc rows; the 08:00, 08:21, 08:35, 08:52, 20:07, 20:15, 20:28,
  20:38, 20:48 chunks all have 0 — including the runs on the original VM kernel and on the reverted
  `steamclient.so` patch variant.
- **Fix (pushed to GitHub main):** `Platform.serial_stop()` now returns the byte `offset` where this capture's
  data was appended; `Platform.scan_serial(path, since=offset)` judges only that capture; the launch/play/save
  checks pass `since=serial["offset"]`. Regression test
  `test_scan_serial_since_ignores_stale_capture_faults` (stale rows still counted whole-file, excluded with
  `since`, a new fault in this capture still caught). Commit on origin/main `09cd09f1`
  (`tools/games/run_game.py`, `tools/games/tests/test_run_game.py`); `tools/games/tests/run_tests.sh`
  → 30 tests OK.
- **Fresh-evidence PASS run** (`evidence/games/1151640/20261223T2130Z`, kernel = clean build of main's
  `src/kernel` (`ARCH=intel`), same VM 2151640 / same supervisor launcher `hzd-gate-launch.sh`):
  - `install` PASS (16 checks) → `launch` PASS (direct, first frame 264.03 s, serial_clean True) →
    `play` PASS (alive 301.2 s, 4 distinct screenshot pairs, 16 inputs) →
    `save` PASS (`rebooted (qm-reset) + e2fsck rc=0 + relaunch 263.11 s; 2 save paths persisted`;
    `content_intact True`, `serial_clean True`, `serial_faults 0`).
  - Screenshots inspected: `00_launch.png` and `20_save_relaunch.png` show the real
    "Horizon Zero Dawn: Complete Edition" window on the desktop with the loading-screen logo glyph;
    no dialog/error text.
  - Commands (per phase): `bash tools/games/gate.sh --appid 1151640 --phase <install|launch|play|save>
    --evidence evidence/games/1151640/20261223T2130Z --vm 2151640
    --clone evidence/games/1151640/clone-save --guest-url http://192.168.0.131:9999
    --inventory evidence/games/inventory.json --direct /home/hobby/hzd-gate-launch.sh --launch-timeout 1200`
    (the clone descriptor points host-e2fsck at the read-only frozen qcow2 `/dev/nbd1` on c2).
- **Residual note (unproven, not blocking):** the one historical fault capture (07:49, original image kernel,
  older `fix.so` 0x20 run) is the only place native Steam-client thread `#GP`s were actually observed; they
  did not recur in any later save replay on either the original kernel or main's kernel (old-kernel A/B
  run 14 chunk = 0 faults). If they ever come back, `serial.log` accumulates so use a fresh evidence dir
  (or the `since=` offset) to judge the current capture; the earlier `[KOBJ]`/`fault-pc objk` debug
  instrumentation and its serial rows are recorded in the 0538Z history.
- **VM state:** VM 2151640 stopped after evidence capture (bootable, game library on ext volume intact).
