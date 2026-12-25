# 203160 — Tomb Raider

## Dedicated VM and software GPU policy

- **Dedicated HobbyOS VM:** create your own HobbyOS VM named `tomb-raider` for the duration of this game's work. Do not run this game on VM 214 or share a VM with another game/agent. Clone the current VM 214 baseline disk/config (new VMID, own writable ext4 game data volume), snapshot before changes, and stop/remove the dedicated VM after capturing evidence.
- **Software GPU only:** do not attach or pass through a hardware GPU (no hostpci/GPU passthrough, no NVK/nouveau hardware ICD). Use a virtual/display device plus Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, and `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Keep the game library on the dedicated VM's writable ext4 data volume, not on the boot image/FAT16; record evidence under `evidence/games/<appid>/<UTC>/` in the shared repo.

- **Verdict:** PARTIAL
- **Track:** native (ELF32 i386)
- **Evidence:** [`evidence/games/203160/20261222T0303Z`](../evidence/games/203160/20261222T0303Z) (software-GPU dedicated VM, launch phase, patched XHOBBY; notes.md)
  - earlier: `evidence/games/203160/20261222T0126Z` (i386 closure + Steam webhelper diagnosis), `evidence/games/203160/20261220T2130Z` (install PASS on VM 214)
- **Phases (20261222T0303Z):** launch=FAIL (direct method, serial clean, no fatal dialog), play/save NOT_RUN, audio=SILENT (PulseAudio null sink only; QEMU audiodev none)
- **Dedicated VM:** VMID 1203160, name `tomb-raider`, run as a local KVM QEMU instance on
  sarahpc (c2 root SSH is unreachable from this workstation). qcow2 CoW overlays on the VM 214
  baseline images (`hobbyos-512g.raw` nsid1 + `hobbyos-ext.raw` nsid2, NVMe, `copy-on-read=on`),
  q35+OVMF+virtio-vga, user-net hostfwd `0.0.0.0:20316 -> :9999`, MAC `52:54:00:74:72:01`,
  software-GL env (`llvmpipe`/`lavapipe`) published in `/run/user/1000/hobbyos-session.env`.
  Harness: `--vm 1203160 --clone evidence/games/203160/clone --guest-url http://192.168.0.123:20316`.

## Phase status

| Phase | Status |
|---|---|
| install | PASS (20261220T2130Z, VM 214); not re-run on the dedicated VM |
| launch | FAIL — game starts and exits (S_API FAIL without Steam); Steam cannot stay up in this VM |
| visible/play | NOT_RUN |
| interactive | NOT_RUN |
| save | NOT_RUN |
| audio | SILENT (PulseAudio running with null sink only; QEMU audiodev none) |
| perf | launch FAIL (no first frame); measured in `perf.json` |

## Diagnosis and next steps (2026-12-22, software-GPU VM)

Full notes: `evidence/games/203160/20261222T0126Z/notes.md`.

- **i386 closure completed; the PT_GNU_STACK RWE blocker no longer reproduces.** The baseline
  needed four more i386 sonames before the game's main binary would load:
  `libidn.so.11`, `librtmp.so.0`, `liblber-2.4.so.2`, `libldap_r-2.4.so.2`. They were extracted
  from Ubuntu focal `libidn11`, Debian bullseye `libldap-2.4-2`, and (workaround) the Debian
  2.4 `librtmp.so.1` copied as `librtmp.so.0` (Ubuntu `librtmp0` 2.3 needs
  `libgnutls.so.26`, absent). With those installed + `ldconfig`, the loader's stack mprotect
  succeeds on the current kernel: `bin/TombRaider` starts, the Feral crash reporter
  initialises, and `preferences` is written. → **Packaging enabler (E4/E6): add `libidn11:i386`,
  `librtmp0:i386` (or librtmp rebuilt with soname `.so.0` + `libgnutls26:i386`),
  `libldap-2.4-2:i386` to the Steam rootfs/package seed list.**
- **Game behaviour:** without Steam it prints `S_API FAIL … SteamAPI_IsSteamRunning() failed`
  and exits (10–40 s, no window, no error dialog). With Steam in its updater phase it also
  exits quickly and silently. `LD_PRELOAD=libminimum_thread_stack_size_wrapper.so` must be a
  bare relative name (it is ELFCLASS32; the 64-bit binaries must not preload it).
- **New blocker (platform): Steam webhelper crashes with `std::bad_function_call` in
  software-GPU VMs.** Steam starts and verifies (copy-on-read makes verification ~3 min), the
  CEF webhelper loads the login window, then throws `terminate called after throwing an
  instance of 'std::bad_function_call'`, the client asserts (`CCrossProcessPipe::BWrite: 32
  (Broken pipe)`) and exits (`ReexecSteamLinux: exiting`). It fires at `Desktop state changed`
  / `Caching cursor image …` when the GPU process path is used, or after login (CEF crash key
  `UserID 76561198023353324`) when the main desktop window is activated — in both cases right
  after `ContextResult::kTransientFailure: Failed to send GpuControl.CreateCommandBuffer`.
  The guest has no `/dev/dri` (virtio-vga 2D), CEF's GPU process logs `Exiting GPU process due
  to errors during initialization`, and `cef_log.txt` shows one
  `Terminating render process for bad Mojo message … [VALIDATION_ERROR_ILLEGAL_MEMORY_RANGE]`.
- **Round 2 (XHOBBY 32bpp/Composite) — warning gone, crash stays.** Registered a depth-32
  TrueColor (ARGB) visual next to depth-24 in
  `third_party/x11/ddx/hobbyos/hbscreen.c` (uncommitted hunk; rebuild via
  `third_party/x11/build.sh --arch intel --stage clientlibs` then `--stage server`) and set
  `HB_SECOND_SCREEN=0` via `/X11/XSESSION.ENV` in the VM so Composite initialises (23
  extensions, 2 visuals 24+32; stock XHOBBY exposes no 32bpp visual). The `Failed to find a
  compatible 32bpp X11 visual` warning is gone; Steam still crashes identically (also with
  `-cef-disable-gpu -cef-disable-gpu-compositing`, and with a named root cursor).
  Details: `evidence/games/203160/20261222T0303Z/notes.md`,
  `x-hobby-32bpp-composite-probe.txt`. **Integrator:** the hbscreen.c hunk is the only
  shared-source change; merge or drop on its own merit (it fixes a real Steam/CEF warning).
- **Next:** (1) fix the Steam webhelper crash in no-`/dev/dri` software VMs — investigate the
  CEF GPU-channel/Mojo shared-memory path (`VALIDATION_ERROR_ILLEGAL_MEMORY_RANGE`) and the
  empty `std::function` callback around window activation; compare VM 214 (NVK, Steam up);
  (2) then `steam -applaunch 203160` with Feral logs and `--method steam` gate run;
  (3) then play/300 s + save/reboot + e2fsck phases.
- **Round 3 (SDL X11 hints + login restore).** Launching Steam with
  `SDL_VIDEO_X11_XCURSOR=0 SDL_VIDEO_X11_XRANDR=0 SDL_VIDEO_X11_XINPUT=0` keeps the client
  **stable while logged out** (login window up for minutes, no crash, no desktop-state/cursor
  lines). Restoring the baseline `config/loginusers.vdf` + `config.vdf` (the crash runs had
  zeroed `loginusers.vdf`) makes it auto-login again, and the `std::bad_function_call` returns
  ~17 s later while the post-login desktop UI loads (CEF crash key UserID 76561198023353324).
  So the crash is specifically in the post-login Steam desktop UI init in this software-GPU
  VM; logged-out login window is fine with the SDL hints. Details appended to
  `evidence/games/203160/20261222T0303Z/notes.md` (Round 3 addendum).
- **Round 4 (game with live logged-out Steam).** With Steam launched under the SDL hints and
  still in its "Verifying installation..." / login-window state, `bin/TombRaider` direct has
  **no `S_API FAIL`**: Feral crash reporter initialises, process runs ~30 s, writes
  `preferences` (1920x1080, IndirectX D3D→GL), exits **rc=0**, no window, no error dialog.
  `S_API FAIL` only appears when no Steam process exists. So the game itself loads and runs;
  the remaining gate to a real `steam -applaunch 203160` test is the post-login Steam client
  crash (round 3). Details appended to `evidence/games/203160/20261222T0303Z/notes.md`.
- **Round 6 correction (see notes).** Static analysis of `steamui.so` (47.7 MB, not stripped):
  the `Caching cursor image …` / `Desktop state changed …` messages are **SDL3 X11 code
  statically linked into steamui.so** (SDL source paths in `.rodata`). SDL3 has no SDL2 hint
  names `SDL_VIDEO_X11_XCURSOR/XRANDR/XINPUT` (only `NET_WM_BYPASS_COMPOSITOR` and
  `SCALING_FACTOR`), so the round-3 env hints were **no-ops**; the logged-out login window was
  stable simply because the crash triggers when the post-login desktop UI activates. The
  `std::bad_function_call` therefore comes from steamui.so's C++ layer right after SDL3's X11
  cursor-cache/desktop-state path. Next: dynamic `__cxa_throw` interposer in the guest for a
  call-site backtrace.
- **Enablers:** E4 (i386 packages), E6 (rootfs seeds), Steam webhelper/CEF in software-GPU X
  (new; E5-adjacent).

## Rounds 3–18 summary (2026-12-22/23, software-GPU VM 1203160)

- Game binary is fine once i386 closure exists: with a live Steam process (even logged-out)
  `bin/TombRaider` passes SteamAPI init, runs ~30 s, writes `preferences` (1920x1080,
  IndirectX), exits rc=0; without Steam it prints `S_API FAIL`. No game window seen yet.
- XHOBBY patched with a depth-32 ARGB visual (+ `HB_SECOND_SCREEN=0` for Composite/RANDR);
  `Failed to find a compatible 32bpp X11 visual` warning gone; crash unchanged.
- Blocking issue is the **Steam client** post-login: client self-updated 1797451042→1797911173;
  after login it starts the forced **app 228980 (Steamworks Common Redistributables)** update
  (depots 228983/228985/228988/228989/228990) and dies in one of three ways:
  1. `std::bad_function_call` in thread `ThreadedValidat` (steamclient.so+0x33e407c/0x33e409f
     trampolines ← libtier0_s CThread::ThreadProc) at `Verifying Staged` — full backtrace
     captured with a guest `LD_PRELOAD` abort/terminate interposer (`/home/hobby/abt/cxa_bt6.so`);
     validation log shows all chunks missing for `_CommonRedist\vcredist\2010\*` when depot
     228983's HTTP download (`CDepotHTTPDownloadInterface`, edge.steam-dns… 0.0.0.0:0) yields
     no files (intermittent; it did work once);
  2. glibc `munmap_chunk(): invalid pointer` ~11 s after login during the same update's downloads
     (reproduced without the interposer and with a clean staging dir);
  3. CEF webhelper pipe stall (`stalled cross-thread pipe`), `Failed to create browser window`
     (clienthandler.cpp:3050) then `ReexecSteamLinux: exiting`.
- Attempts that did NOT help: CEF GPU flags, `-silent`, SDL2 X11 hints (no-ops in SDL3),
  XFixes cursor-name fallback, clearing app 228980 StateFlags/manifest/library entry (Steam
  re-creates it), moving `downloading` aside, /etc/hosts CDN block (bytes cached).
- Evidence/timeline: `evidence/games/203160/20261222T0303Z/notes.md` (Rounds 3–18);
  VM 1203160 on sarahpc with snapshots round2…round18; `downloading.r11/r12/r15/r16/r18`
  kept in the guest.
