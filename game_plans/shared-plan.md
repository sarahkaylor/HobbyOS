# HobbyOS Steam games — shared plan

This is the shared platform plan behind the per-game files in this directory.
Per-game status/evidence lives in [`README.md`](README.md); verdicts are owned by
`tools/games/gate.sh` and `tools/games/gate_all.sh`.

## Current snapshot

- **5 PASS**: Cyberpunk 2077, RimWorld, Necesse, Plague Inc, Among Us.
- **1 BLOCKED (external)**: BLEACH Rebirth of Souls — EAC CDN HTTP 403 / null client result 506.
- **15 PARTIAL**: see per-game plans.
- **3 INCOMPLETE**: Supreme Commander, Supreme Commander: Forged Alliance, FINAL FANTASY VI — 32-bit PE32, out of scope by user decision.
- Acceptance counts from `evidence/games/acceptance.json`: accepted=6, blocked_external=1, partial=15, incomplete=3, invalid=0, total=24.

## Working rules

- One VM 214/GPU: run game launches and gate phases sequentially. Local analysis,
  repo patches and packaging can run in parallel subagents with one writer per
  shared file.
- Do not modify game files, bypass DRM/anti-cheat, or commit game assets.
- Every claim needs a real VM run and fresh `evidence/games/<appid>/<UTC>/`
  bundle; use `tools/games/gate.sh` and `gate_all.sh`.
- Keep VM 214 bootable: back up/sync, stop before disk edits, keep games on
  writable ext4 (not boot p1/FAT16). When replacing `/boot/hobbyos.elf` on p1
  vfat, copy a clean single file, verify sha256, and avoid running
  `fsck.vfat -a` after the copy (it has truncated a fresh copy to 0 bytes).
- Keep ARM64 builds/tests and the existing `tools/games/tests/run_tests.sh`
  green.

## Per-game VM policy

Each game plan owns a dedicated HobbyOS VM for the duration of its work, named
after the game (the slug in its plan filename, e.g. `tomb-raider`,
`satisfactory`, `starfield`). Do not share VM 214 between parallel game
workers. Clone the VM 214 baseline configuration/disk into a new VMID with its
own writable ext4 game data volume, snapshot it before changes, and stop/remove
it when the work/evidence is complete.

Use a **software GPU only** in these per-game VMs: no hostpci/hardware GPU
passthrough and no NVK/nouveau hardware ICD. Use a virtual display device with
Mesa software rendering (`LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`,
`MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`,
`VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json`). Keep game libraries on
the VM's writable ext4 volume, never on boot p1/FAT16. VM 214 remains the
real-GPU reference/validation machine.

## Shared enablers (execution order by leverage)

### E2 — Wine 11 platform rebuild (first; unblocks TLS/media/PE32)

Evidence: shipped `secur32.so` is 15 KB with no GnuTLS/Schannel; HTTPS fails
with curl/SSL 35. A borrowed Debian Wine 10 `secur32.so` works only as a VM
workaround; borrowed Wine 10 `winegstreamer.so` is ABI-incompatible and breaks
launch (findings §49). Wine is built `--enable-archs=x86_64` only.

Work:
1. Rebuild Wine 11 with GnuTLS enabled (`CP_WINE_GNUTLS=1` in
   `tools/cp/build-wine.sh`, pinned focal GnuTLS dev packages, drop
   `--without-gnutls`, assert `libgnutls.so.30` in `secur32.so`).
2. Enable GStreamer/Media Foundation support (`winegstreamer`) in the same
   build; include runtime libs/deps in rootfs/package repo closure.
3. Rebuild with `--enable-archs=i386,x86_64` for PE32/WoW64 support (Planetbase,
   Supreme Commander, FFVI, Satisfactory's 32-bit VC redist bootstrap).
4. Repack `third_party/wine/hobbyos-wine-11.0-amd64.tar.xz` via
   `tools/wine/update-runtime.sh`, refresh `SHA256SUMS`, update
   `tools/pkg/pkgs/hobbyos-wine.toml` (version/depends), add `libgnutls30t64`
   and GStreamer/i386 packages to rootfs/apt-stack seed lists.
5. Boot-test: no `SECUR32_initSchannelSP no schannel support`; HTTPS probe
   succeeds; `winegstreamer` available.

### E1 — AD-3 Windows Steam bridge / SteamStub support (broadest unblock)

Evidence: Starfield, Avowed, Oblivion Remastered and NMS executables carry
SteamStub `.bind`; NMS logs explicit `SteamAPI_Init failed`; DSP hangs on
`Steamworks.NET SteamAPI_Init`. PA needs a live Steam core too.

Target: provide the Steamworks bridge to a running Windows Steam client (or
equivalent supported runtime path) without bypassing DRM. Validate with a
native `SteamAPI_Init` probe, then NMS as acceptance probe, then Starfield/
Avowed/Oblivion/DSP. Keep Steam core stable after startup; Steam checksum
verification takes ~3–4 min after reboot and webhelper can crash logged-out.

### E3 — D3D12 / SM6 stack (Satisfactory, Expedition 33, HZD, Avowed, Wild Life)

Progress: Satisfactory staging root now includes `D3D12/x64/D3D12Core.dll`
(sha `5528998b…`) and `ThirdParty`; log reports DirectX Agility SDK found and
`Max supported Feature Level 12_0, shader model 6.7`, but chooses
`Highest Feature Level of D3D12: SM5` and loads the 3657-shader SM5 library.

Open work:
- Instrument `-sm6` pre-RHI stall (thread state / vkd3d-proton debug) and test
  with NVK vs lavapipe.
- Compare a known-good Proton/Windows SM6 log; check whether the 1.2.6 build
  picks SM5 because project/target shader config is not loaded.
- Keep stage-root changes outside game files; never replace `global.ucas/utoc`.

### E4 — IA-32 Linux ABI (Tomb Raider; future PE32 i386 work)

Done: IA-32 AF_UNIX `sendmsg/recvmsg` SCM_RIGHTS + SCM_CREDENTIALS bridge
(`file_sendmsg32_unix`/`file_recvmsg32_unix`, `ipc32_*` codec); kernel
`380478bc…` deployed. PulseAudio memfd error gone; `mesa-vulkan-drivers:i386`
installed in guest.

Remaining gaps: compat allocators must stay <4 GiB (mremap/shm/NV DRM/BAR/gpu);
IA-32 vDSO mapping under valid va_hi; plain futex 32-bit timespec; DRM ioctl
LP64 struct-size translation; rt signal frame selection/fpstate; personality
`READ_IMPLIES_EXEC`/PT_GNU_STACK. Add `mesa-vulkan-drivers:i386` and required
i386 libs to `tools/steam/mk_steam_rootfs.sh`/rootfs seeds.

### E5 — PA Titans CEF/KMS and X11

PA with live Steam core gets past the `sage` error to `ClientInterface
constructed`, then CEF logs repeated `KMS: DRM_IOCTL_MODE_CREATE_DUMB failed:
Inappropriate ioctl for device`; X window exists but blank. `nv_drm` reports
`CAP_DUMB_BUFFER=0`/0 CRTCs/planes.

Options: try CEF/Chromium GPU-off or software paint flags first; if KMS is
required, add a minimal `nv_drm` dumb-buffer/ADDFB2/planes stub. Also keep the
rebuilt XHOBBY (MIT-SHM/DRI3) and i386 X/GL libs in default rootfs.

### E6 — Packaging, diagnostics, regression

- Ship rebuilt XHOBBY + compat shm/trap fixes in default images (already used
  for Cyberpunk); fold `secur32`/GStreamer/i386 libs into rootfs/package repo.
- Provide opt-in handled-SIGSEGV dumps for Linux-ABI processes (or wrapper
  `WINEDEBUG=+seh`/`DXVK_LOG_PATH`/`VKD3D_DEBUG` logs) so silent exits are
  diagnosable without ptrace (ptrace is not implemented in HobbyOS).
- Run `tools/games/tests/run_tests.sh` and `tools/games/gate_all.sh` after
  platform changes; verify PASS titles (Steam, Chrome/GPU, Cyberpunk, RimWorld)
  and ARM64 builds/tests remain green.

## Execution batches

1. **Cheap independent retests** (no new enabler): Tomb Raider clean-exit/paths;
   HZD NVK + vkd3d warn; Wild Life Saved/Crash logs; Sea of Stars `+seh`/DXVK
   log; Expedition 33 `-d3d11`/VKD3D debug; Timberborn thread/input probe.
2. **E2 Wine rebuild** (packaging/local): GnuTLS + GStreamer + i386 archs;
   re-test DoH/Timberborn/Satisfactory bootstrap and PE32 titles.
3. **E3 SM6 instrumentation**: solve Satisfactory SM6/RHI stall; then HZD/
   Expedition 33/Avowed D3D12 tests.
4. **E1 Steam bridge**: build/validate AD-3 bridge; retest NMS, DSP, Starfield,
   Oblivion, Avowed, PA.
5. **E4/E5 deep compat**: Tomb Raider remaining ABI gaps; PA CEF/KMS stub or
   GPU-off; final gate sweeps and report update.

## Verification checklist (final)

- Per-game: `bash tools/games/gate.sh --appid <id> --phase <phase> --evidence evidence/games/<id>/<UTC>/` exits 0 only with passing evidence.
- Matrix: `bash tools/games/gate_all.sh --nas /mnt/fast/games --out evidence/games/acceptance.json`; show 24 rows and concrete evidence paths.
- Existing tests: `bash tools/games/tests/run_tests.sh`.
- Update `games_progress.md` only through `tools/games/progress.py`; update `docs/games-report.md` and these plans after results.
