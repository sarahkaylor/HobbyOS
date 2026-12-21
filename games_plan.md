# HobbyOS Steam Games — Execution Plan

Status: **v1 — proposed, 2026-12-19.** Planning + execution document. Companion to
`games_goal.md` (the goal and verification contract) and `games_progress.md` (the live
coordination board). Read `games_goal.md` §1–§3 and this file's §0, §3 and §7 before touching
anything. §7.3 freezes interfaces.

Audience: parallel agent lanes + maintainers. Every fact below was measured on 2026-12-19 from
`/mnt/fast/games` or grepped from this tree; regeneration commands are in Appendix B. Anything
marked **verify** is a task, not a fact. A lane may not tick a gate it did not run.

---

## 0. TL;DR and how to use this document

**The ask:** make all **24 games** in the Steam library at `/mnt/fast/games` installable and
runnable in HobbyOS itself, on the reference Proxmox VM **214** (`c2.localdomain`,
192.168.0.19) where the Steam client already works.

**The shape of the work:** 5 games ship native Linux builds and go through HobbyOS's existing
Linux-ABI compat track; 19 are Windows PE games and go through HobbyOS's proven Wine 11 +
DXVK/vkd3d-proton + Vulkan stack, wrapped as a Steam compatibility tool so the Steam client
installs and launches them normally. HobbyOS already has most of the plumbing: a working Steam
client + Debian 13 multiarch rootfs, glibc 2.41, X11/IceWM with DRI3/Present, NVK on the RTX
6000 Ada (Chrome acceptance), lavapipe/Venus Vulkan, ELF32 execution, mount namespaces,
ext4 RW+journal, and a Wine/vkd3d-proton Cyberpunk 2077 track that reaches the menu, plays,
saves and reloads. The remaining work is **breadth**: audit 24 real titles, close per-title gaps
generically, build a repeatable install/launch/evidence harness, and drive every game to an
evidence-backed verdict.

**What this plan produces:**

| Deliverable | Where |
|---|---|
| Inventory of 24 games + 6 tools (appids, sizes, engines/APIs, launch binaries, hashes) | `tools/games/inventory.py` + `evidence/games/inventory.json` |
| Install/launch/play/save gate harness | `tools/games/gate.sh`, `run_game.py`, `install_game.py`, `gate_all.sh` |
| HobbyOS-writable Steam library + data/prefix layout on VM 214 | `tools/games/storage/` + VM recipe |
| Steam compatibility tool for Windows games | `steamapps/compatibilitytools.d/hobbyos-wine` (packaged from `tools/games/wine/`) |
| Per-game evidence bundles | `evidence/games/<appid>/<UTC-timestamp>/` |
| Final 24-row acceptance report | `docs/games-report.md` + `evidence/games/acceptance.json` |
| Live parallel-work board | `games_progress.md` |

**How to run it:** M0 closes access/unknowns and freezes interfaces; M1 builds the harness; M2
(native) and M3 (Windows foundation) run in parallel after M0; M4 takes per-game waves in
parallel across game-testers; M5 merges, re-runs everything, and produces the acceptance report.
The critical path is **M0 → M1 → M3 (Windows compat tool + 32-bit WoW64) → W1/W2/W3 → M5**.
Native M2 runs beside M3 on its own lane.

---

## 1. Scope, non-goals, and constraints

**In scope**

- 24 games (list in §3), on HobbyOS x86_64 running in VM 214 or a clone of it.
- Installation from HobbyOS's Steam client into a HobbyOS-writable Steam library; launching
  from Steam/IceWM; rendering, input, audio, saves, reboot persistence, performance baseline.
- OS/runtime fixes needed to make those games work: Linux-ABI syscalls, glibc/DSO shims,
  X11/GL/Vulkan paths, Wine/DXVK/vkd3d-proton packaging, storage, input, audio, Steam launch
  integration.
- Evidence and reproducible harness scripts committed to the repo (no game assets).

**Non-goals**

- Streaming/Remote Play from another machine; running games under a Linux host and calling that
  "HobbyOS".
- ARM64 game execution (the Linux-ABI/Windows game tracks are x86_64-only; ARM64 builds/tests
  must stay green).
- Anti-cheat bypass, DRM circumvention, or modifying proprietary game binaries/data.
- Game updates/Workshop/Steam Cloud; online multiplayer acceptance (offline launch is required
  where the game supports it; online-only titles may become external blockers).
- Rewriting the games for HobbyOS's native ABI.
- Preserving the old `docs/rimworld-plan.md`/`docs/steam.md` statements as current truth — they
  are historical inputs only.

**Hard constraints** (from `games_goal.md` §4): purchased copies only; no game files in git;
VM 214 stays working (snapshot first); games library on writable ext4 volumes, not the boot
image; real evidence only; 30-second deadlock law; single writer per shared file; don't break
Steam/Chrome/Cyberpunk/RimWorld/DOOM/ARM64/tests.

---

## 2. Current-state snapshot (grounding)

Every statement here was measured at plan time; if the tree has drifted when you start, update
this section first.

### 2.1 What HobbyOS already has (paths measured in this tree)

| Capability | Evidence / path | State |
|---|---|---|
| Steam client install + IceWM launch scripts | `src/user/installers/hobbyos-install-steam`, `hobbyos-launch-steam`, `tools/steam/mk_steam_rootfs.sh`, `tools/steam/test_steam_install.sh`, `tools/steam/test_steam_login.sh` | Shipped in tree; user reports Steam client working on VM 214. `docs/steam.md` is older than the current tree. |
| Debian 13 multiarch Steam rootfs | `tools/steam/mk_steam_rootfs.sh` (default 14336 MiB ext2, amd64+i386 packages, glibc 2.41) | Buildable; validate VM 214's actual rootfs/image at M0. |
| Linux-ABI syscall surface | `src/include/linux_syscall.h`; `src/kernel/linux_compat*.c` | Grown well beyond the 245-syscall baseline; exact count to be re-measured in M0. |
| ELF32 execution | `src/include/elf_image.h` (`ELF_PARSE_ALLOW_32`), `src/kernel/elf_image.c`, `elf_loader.c`, `linux_exec.c` (`X64_USER32_CS`), `linux_compat_thr.c` (`linux_compat_ia32_set_thread_area`) | Parseloader/exec paths exist — verify against real 32-bit Steam runtime/Tomb Raider. |
| Mount namespaces / container root | `src/kernel/linux_compat_ns.c` (`mount`, `pivot_root`, `mount_setattr`, `CLONE_NEWNS`), `linux_compat_seccomp.c`, `linux_compat_cred.c` | Implemented; Steam `pressure-vessel`/`srt-bwrap` uses them. |
| Filesystems | ext4 primary root with JBD2 journal + fsck (`docs/ext4-root.md`), ext2 write-back/NVMe (`docs/cp-ext2w.md`), FAT16, read-only NFSv3 (`README.md`, `src/kernel/nfs.c`) | Writable ext4 and ext2 available. NFS client is read-only (no WRITE/CREATE RPC found in `nfs.c`). |
| Display / input | `XHOBBY.BIN` + IceWM; X11 DRI3 v1.2, Present v1.2, GLX 1.4 validated (Chrome acceptance) | Works; fullscreen/game input and resize behavior still per-game **verify**. |
| GPU / Vulkan | NVK on RTX 6000 Ada `10de:26b1` validated for Chrome (`docs/chrome-acceptance-report.md` C7); lavapipe Vulkan (`docs/cp-vk.md`), Venus virtio-gpu (`docs/cp-venus.md`), `docs/gpu-abi.md` | NVK/Vulkan path exists; VM 214's actual GPU attachment is **verify** (M0). |
| Windows runtime | Wine 11 + vkd3d-proton + `docs/cyberpunk.md` P2–P9; `tools/cp/` harnesses, `tools/cp/mkcpdata.sh`, ext2 prefix proofs (`docs/cp-pfx.md`) | Cyberpunk P8 menu passed; P9 functional half passed on Venus (strix); performance gap remains at 1280×720. Needs genericization + Steam compat-tool packaging. |
| Audio | `src/user/xcompat/pulse_null.c`, ALSA/virtio-sound evidence in `docs/chrome-acceptance-report.md` C8 (wavcheck PASS) | Real audio path exists; per-game init is **verify**. |
| Java / .NET / CEF | `docs/java.md` (OpenJDK 27), Chrome/CEF on HobbyOS, RimWorld's CoreCLR binary | Precedents exist; each game's exact runtime is a task. |
| Test/evidence tooling | `tools/evidence_rig.py`, `tools/steam/qmp_shot.py`, `tools/cp/p9/` (play/reload scripts), skills `hobbyos-gaming`, `hobbyos-screenshot`, `hobbyos-gui-test`, `hobbyos-run-tests` | Reuse, don't reinvent. |

### 2.2 Measured library inventory (2026-12-19, `/mnt/fast/games`)

30 app manifests = **24 games (775.66 GB)** + 6 tools. All `SizeOnDisk` below are from the
`appmanifest_*.acf` files. `StateFlags` is 4 (installed) except where noted.

#### Games — full table

| AppID | Game (manifest name) | Installdir | Size (GB) | Track | Engine / API / runtime (measured or **verify**) | Launch target | Primary first gap |
|---:|---|---|---:|---|---|---|---|
| 1169040 | Necesse | Necesse | 0.54 | Native Linux | Java + LWJGL 3.4.1 (GLFW/OpenGL/OpenAL/STB); bundled Linux JRE ELF64; `Necesse.jar` | `jre/bin/java -jar Necesse.jar` (**verify exact args**) | JVM/JIT + GLFW/OpenGL/OpenAL; StateFlags=6 |
| 246620 | Plague Inc: Evolved | PlagueInc | 1.56 | Native Linux | Unity Linux (`UnityPlayer.so`), ELF64, glibc 2.34 | `PlagueIncEvolved.x86_64` | Unity + OpenGL/X11 |
| 386070 | Planetary Annihilation: TITANS | Planetary Annihilation Titans | 5.06 | Native Linux | Custom engine + Coherent UI/CEF (`libcef.so`), SDL2, FMOD, OpenAL, libGL; ELF64, glibc 2.30 | `PA` | Coherent CEF + GL + audio |
| 294100 | RimWorld | RimWorld | 1.01 | Native Linux | **1.7.5028 rev893 — WaylithCLR/.NET 10 (CoreCLR), Vulkan via `libVulkanEx`/`libslang`, glibc 2.38** (not the old Unity/Mono 1.6 in `docs/rimworld-plan.md`) | `RimWorld` | CoreCLR JIT + Vulkan + glibc 2.38 runtime; StateFlags=6 |
| 203160 | Tomb Raider | Tomb Raider | 16.58 | Native Linux **32-bit** | Feral wrapper; `bin/TombRaider` ELF32 i386, glibc 2.15, SDL2, 32-bit CEF, FMOD, fontconfig, libcurl/libssl 1.0 | `TombRaider.sh` → `bin/TombRaider` | 32-bit ELF + 32-bit X11/GL/CEF stack; hardest native |
| 945360 | Among Us | Among Us | 1.17 | Windows x64 | Unity IL2CPP (`UnityPlayer.dll` + `GameAssembly.dll`), D3D11 (**verify**) | `Among Us.exe` | Wine + D3D11→DXVK; easiest Windows candidate |
| 2457220 | Avowed | Avowed | 72.59 | Windows x64 | Unreal Engine 5 (`Engine/`, `Alabama`), DX12 | `Avowed.exe` | UE5/Wine/vkd3d-proton + RAM/GPU |
| 1689620 | BLEACH Rebirth of Souls | BLEACH Rebirth of Souls | 78.60 | Windows x64 | Engine **verify**; **EasyAntiCheat** (`EasyAntiCheat/`, `start_protected_game.exe`) | `BLEACH_Rebirth_of_Souls.exe` | Anti-cheat external-blocker question; otherwise UE-like DX12 |
| 1903340 | Clair Obscur: Expedition 33 | Expedition 33 | 47.06 | Windows x64 | Unreal Engine 5 (`Engine/`, `Sandfall`), DX12 | `Expedition33_Steam.exe` | UE5/Wine/vkd3d-proton |
| 1091500 | Cyberpunk 2077 | Cyberpunk 2077 | 66.83 | Windows x64 | REDengine 4 (`bin/x64`), DX12 | `bin/x64/Cyberpunk2077.exe` (`REDprelauncher.exe` wrapper) | Already has `docs/cyberpunk.md` P2–P9; re-validate on VM 214/RTX 6000 Ada NVK |
| 1983260 | Dungeons of Hinterberg | Dungeons of Hinterberg | 8.64 | Windows x64 | Unity IL2CPP, D3D11 | `Dungeons of Hinterberg.exe` | Wine/DXVK; verify IL2CPP |
| 1366540 | Dyson Sphere Program | Dyson Sphere Program | 4.88 | Windows x64 | Unity (`UnityPlayer.dll`), D3D11 | `DSPGAME.exe` | Wine/DXVK; user has saves in `compatdata/1366540` |
| 382900 | FINAL FANTASY VI | Final Fantasy 6 | 0.84 | Windows **x86 (PE32)** | SDL2/Qt5/D3D (engine **verify**) | `FF6.exe` / `FF6_Launcher.exe` | 32-bit Wine/WoW64 |
| 1151640 | Horizon Zero Dawn™ Complete Edition | Horizon Zero Dawn | 77.54 | Windows x64 | Decima, DX12 | `HorizonZeroDawn.exe` | DX12/UE-like memory + Wine |
| 275850 | No Man's Sky | No Man's Sky | 33.70 | Windows x64 | Custom engine, Vulkan on Windows | `Binaries/NMS.exe` | Wine + native Vulkan path; large data |
| 403190 | Planetbase | Planetbase | 0.70 | Windows **x86 (PE32)** | Unity (`UnityPlayer.dll`), D3D11 | `Planetbase.exe` | 32-bit WoW64 + D3D11 |
| 526870 | Satisfactory | Satisfactory | 30.45 | Windows x64 | Unreal Engine 5 (`Engine/Binaries/Win64`), DX12 | `FactoryGameSteam.exe` | UE5/Wine/vkd3d-proton |
| 1244090 | Sea of Stars: Sunset Edition | Sea of Stars | 4.88 | Windows x64 | Unity IL2CPP, D3D11 | `SeaOfStars.exe` | Wine/DXVK |
| 1716740 | Starfield | Starfield | 148.66 | Windows x64 | Creation Engine 2 (`D3D12/`), DX12 | `Starfield.exe` | GamePass/Steam runtime + DX12 + RAM; largest install |
| 9350 | Supreme Commander | Supreme Commander | 7.78 | Windows **x86 (PE32)** | DirectX 9 (`d3dx9_31.dll`), MohoEngine | `bin/SupremeCommander.exe` | 32-bit Wine + D3D9→DXVK |
| 9420 | Supreme Commander: Forged Alliance | Supreme Commander Forged Alliance | 8.46 | Windows **x86 (PE32)** | DirectX 9, MohoEngine | `bin/SupremeCommander.exe` | 32-bit Wine + D3D9→DXVK |
| 2623190 | The Elder Scrolls IV: Oblivion Remastered | Oblivion Remastered | 127.96 | Windows x64 | Unreal Engine 5 (`Engine/Binaries/Win64`), DX12 | `OblivionRemastered.exe` | UE5 + 128 GB install |
| 1062090 | Timberborn | Timberborn | 2.17 | Windows x64 | Unity (`UnityPlayer.dll`, `D3D12/`), D3D11/12 | `Timberborn.exe` | Wine/DXVK; verify D3D12 path |
| 1767750 | Wild Life Demo | Wild Life Demo | 28.03 | Windows x64 | Unreal Engine (`Engine/`), DX12 | `WildLifeC.exe` | Demo + UE/Wine; StateFlags=38 |

#### Tools / runtime manifests (not targets; keep working)

| AppID | Name | Size | Note |
|---:|---|---:|---|
| 1493710 | Proton Experimental | 1.51 GB | Steam compatibility tool (fallback/alternative for HobbyOS compat tool) |
| 1070560 | Steam Linux Runtime 1.0 (scout) | 0.22 GB | Runtime dependency |
| 1391110 | Steam Linux Runtime 2.0 (soldier) | 0.68 GB | Runtime dependency |
| 1628350 | Steam Linux Runtime 3.0 (sniper) | 0.81 GB | Runtime dependency |
| 4183110 | Steam Linux Runtime 4.0 | 0.71 GB | Runtime dependency |
| 228980 | Steamworks Common Redistributables | 0.20 GB | VC runtimes/DirectX redistributables; useful inside prefixes |

### 2.3 Stale/hazard notes (read before coding)

1. **`docs/rimworld-plan.md` is stale for the installed RimWorld.** The on-disk game is
   `Version.txt = 1.7.5028 rev893`, an ELF64 PIE with `libcoreclr.so`/`libhostfxr.so`, a `.NET 10
   WaylithCLR` runtimeconfig, `libVulkanEx.so`/`libslang.so` and a **GLIBC_2.38** requirement.
   Treat it as a new target; re-run the binary/deps audit in T0.4/T2.4.
2. **`docs/steam.md` predates the current tree.** Current `main` has Steam installers, the
   Debian 13 Steam rootfs builder, and `test_steam_login.sh`; the user reports the client working
   on VM 214. Capture the live baseline (T0.2) and update/point docs rather than following
   `docs/steam.md` §6 as current.
3. **VM 214 is not documented in this repo.** `docs/chrome-evidence-x64.md` and
   `docs/steam-x64-evidence.md` document other c2 VMs (220/221/350); `swarm-fleet.md` documents
   140–145. From this workstation `ssh root@c2.localdomain` and `ssh sarah@c2.localdomain` return
   `Permission denied (publickey)` (2026-12-19). M0 must establish access and record VM 214's
   config; do not assume the RTX 6000 Ada is attached to 214 until `/dev/dri`/Vulkan proves it.
4. **`StateFlags` 6 / 38** on Necesse (1169040), RimWorld (294100), Wild Life Demo (1767750)
   mean Steam thinks these are not cleanly installed/updated. Verify content before fingerprinting.
5. **Never run two disk builds concurrently**; use `fuser -k disk.img` / scoped kills, never
   broad `pkill -f qemu-system` on shared hosts (`hobbyos-build-and-run` skill).
6. **NFS is read-only** in the current client (`nfs.c` has lookup/read/getattr; no write path).
   Plan for read-only NAS source + writable ext4 library/prefix, or add NFS write as a task if the
   chosen install flow requires it.

---

## 3. Architecture decisions (binding)

| # | Decision | Rationale / revisit trigger |
|---|---|---|
| **AD-1** | **Target is HobbyOS x86_64 on VM 214 (c2).** ARM64 stays buildable/tested; games are not required on ARM. | Linux-ABI compat track is x86_64-only; user's working Steam client is there. Revisit only if user moves reference VM. |
| **AD-2** | **Two tracks: native Linux direct via Linux-ABI; Windows PE via HobbyOS Wine + DXVK/vkd3d-proton + Vulkan.** No game-file patches. | Six games ship Linux builds; the other 19 are PE. Existing Cyberpunk/Wine/Vulkan work is the precedent. Revisit if unmodified Proton Experimental proves strictly better/necessary (test in M3, keep as fallback). |
| **AD-3** | **Steam integration for Windows games is a Steam compatibility tool** (`steamapps/compatibilitytools.d/hobbyos-wine`) that wraps the HobbyOS Wine runtime; Steam keeps normal appmanifests/install UI. | Steam must install/launch Windows games normally; Proton is just a compatibility tool to Steam. Fallback: per-game launch wrapper via Steam Launch Options if the tool protocol refuses HobbyOS. |
| **AD-4** | **Storage:** `/mnt/fast/games` is the read-only source/master. Each VM has a HobbyOS-writable **ext4** Steam library volume (`/GAMES` or `/EXT/GAMES`) plus ext4 data/prefix volumes; no game data on FAT16; keep ≥15% free. | 776 GB cannot fit boot image; ext4 RW+journal proven; NFS client read-only. Revisit: add NFS write if library must live directly on NAS. |
| **AD-5** | **Runtime rootfs = Debian 13 multiarch Steam rootfs** built by `tools/steam/mk_steam_rootfs.sh` (glibc 2.41), extended with per-game runtime packages/DSOs (Mesa NVK/Vulkan, Wine, DXVK/vkd3d-proton, audio, font/media libs) as reproducible layers; don't fork a new distro. | Already validated for Steam and Chrome; glibc 2.41 covers RimWorld 2.38, PlagueInc 2.34, PA 2.30. Revisit if a title needs an incompatible glibc/runtime sandbox. |
| **AD-6** | **GPU preference: NVK on RTX 6000 Ada (`10de:26b1`) for Vulkan/GL; lavapipe for headless/CI bring-up; Venus/virtio-gpu if VM 214 has no passthrough.** | NVK+Chrome C7 and lavapipe/Venus are proven in tree. M0 records VM 214's actual device. Performance targets per game are recorded, not assumed. |
| **AD-7** | **Audio is part of PASS** (init + audible output where the game has audio), via the existing ALSA/virtio-sound/Pulse path; temporary silent fallback is allowed for menu bring-up only and recorded as PARTIAL. | Chrome C8 proved audio; user experience requires sound. |
| **AD-8** | **Evidence-first:** every game status derives from a `tools/games/gate.sh` run on VM 214 (or clone), stored under `evidence/games/<appid>/<UTC>/`. Host-side/other-OS runs are scoping only. | Matches repo evidence law and `games_goal.md` §2. |
| **AD-9** | **Anti-cheat/online are external:** never bypass EAC/BattlEye/DRM; prove with logs if the legitimate stack refuses, mark BLOCKED (external) with re-test trigger. | BLEACH (EasyAntiCheat) is the known candidate. |

---

## 4. Milestones and tasks

Each task has an ID, an owning lane (see §7.1), dependencies, and a concrete deliverable. Gates
are run on the merged tree by the integrator; a lane may not tick a gate it did not run.

### M0 — Recon, access, inventory, and baseline freeze

**Goal:** know exactly what VM 214 is, preserve the working Steam baseline, freeze schemas.

- [ ] **T0.1 — Restore/record VM 214 access and snapshot.** Establish the working path to c2
      (SSH key/console/QMP/Proxmox API), record `qm config 214`, host `pvesm`/storage, VM disks,
      RAM/cores/CPU flags, hugepages/NUMA, network, GPU passthrough (`hostpci0`), and how serial +
      QMP screenshots are captured. Take a named Proxmox snapshot of the working Steam state
      before any change. Save config + snapshot name in `evidence/games/m0/vm214-baseline.md`.
      Owner: storage-gpu. Blocked if access is impossible → stop and ask Sarah.
- [ ] **T0.2 — Capture the Steam-working baseline.** Record HobbyOS commit/build id, rootfs image
      and hash, disk layout/mounts, Steam client version, login/offline state, library folders
      visible, free space, and a QMP screenshot of the working Steam window + one launch. Dump
      serial log and Steam logs (`~/.steam/steam/logs`, `~/.local/share/Steam/logs`,
      `/var/log`). Confirm what "Steam working" includes today. Owner: harness.
- [ ] **T0.3 — Generate inventory from `/mnt/fast/games` and verify on VM 214.** Write/run
      `tools/games/inventory.py` (T1.1 may start here) to enumerate 30 manifests = 24 games + 6
      tools, sizes, buildids, installdirs, launch binaries, engine markers, and SHA-256. Record
      whether `/mnt/fast/games` is visible in VM 214 and how (NFS/SMB/other); if not, define the
      staging export/transfer path. Output `evidence/games/inventory.json` + `.md`. Owner: harness.
- [ ] **T0.4 — Per-game launch audit (desk study + binary inspection).** For every game confirm
      platform (ELF64/ELF32/PE32/PE32+), engine/API, runtime deps (`readelf -d`, `file`, Unity/
      Unreal markers), anti-cheat, launch exe/script/args, save location pattern, expected
      blockers. Resolve every **verify** in §2.2 and update the table. Owner: game-testers +
      platform lanes.
- [ ] **T0.5 — Storage design and proof.** Define volumes/mount points on VM 214: boot/root
      (existing), writable Steam library ext4 volume (size ≥ sum of games being tested + 20%
      headroom; can start small and expand per wave), writable data/prefix volume for
      `compatdata`/saves, optional read-only NAS mount. Build a 1 GiB ext4 test volume, mount
      RW in HobbyOS, create/delete files, `sync`, reboot, `e2fsck -fn` = 0. Record recipe under
      `tools/games/storage/`. Owner: storage-gpu.
- [ ] **T0.6 — GPU / display / input / audio baseline on VM 214.** Inside HobbyOS capture
      `/dev/dri`, `vulkaninfo`-equivalent (`src/user/cp/vkenum.c` if staged), GL renderer string,
      XHOBBY screen geometry, QMP input path, and audio device/state (virtio-sound/ALSA/Pulse).
      Decide whether NVK passthrough or lavapipe is active for each track; record in baseline.
      Owner: storage-gpu + platform-linux.
- [ ] **T0.7 — Create `tools/games/` skeleton and freeze interfaces.** Add directory layout,
      `inventory.py`, `gate.sh` CLI stubs, evidence schema doc, progress update helper
      (`progress.py`), and QMP/Steam automation helpers. Freeze F1–F7 in §7.3. Owner: harness +
      integrator.
- [ ] **T0.8 — Regression baseline snapshot.** Run and record: `make host_tests` (or
      `host_tests_portable`), `./run_unit_tests.sh`, `./run_unit_tests_intel.sh`, Steam
      install/login gates, Chrome GPU smoke (if hardware available), `tools/cp/check-no-game-files.sh`,
      ARM64 build check. Store outputs under `evidence/games/m0/regression-baseline/`.
      Owner: integrator.

**Gate M0:** `evidence/games/m0/` contains VM 214 config/snapshot record, Steam baseline
screenshot + logs, `inventory.json` (24 games + 6 tools, total 775.66 GB), completed launch audit,
ext4 RW proof, GPU/audio baseline, interfaces frozen, regression baseline saved. No unknown in
`games_goal.md` §5 remains unanswered without an owner.

---

### M1 — Harness and install pipeline

**Goal:** one reproducible command per phase, working from the HobbyOS desktop on VM 214.

- [ ] **T1.1 — `tools/games/inventory.py`.** Parse `appmanifest_*.acf`, walk `common/<dir>` to
      ≤2 levels, detect ELF/PE/Unity/Unreal/JRE/Ren'Py markers, hash manifests + launch binaries,
      emit JSON and markdown; tests with fixture data; `--nas /mnt/fast/games --out ...`.
      Owner: harness.
- [ ] **T1.2 — `tools/games/install_game.py` + Steam library install flow.** Given appid and a
      writable HobbyOS library volume: copy/stage the game from NAS (or Steam cache), create/
      validate `appmanifest_<appid>.acf` (correct appid/installdir/SizeOnDisk/StateFlags),
      verify file hashes against inventory, attach library to Steam config (libraryfolders.vdf),
      confirm Steam UI shows it installed. Also implement/verify Steam-UI-driven install where
      supported; record both paths. Owner: harness + storage-gpu.
- [ ] **T1.3 — Steam/IceWM automation harness.** Drive VM 214 desktop via QMP keyboard/mouse
      (or existing `tools/cp/p9`/`icewm_live.py` patterns): focus Steam window, locate library
      entry by game name (de-magic, no hardcoded slot), click Install/Play, wait for game window,
      capture screenshots, tolerate first-run dialogs, enforce 30s stall watchdog. Owner: harness.
- [ ] **T1.4 — `tools/games/gate.sh` (install / launch / play / save).** Frozen CLI (F3):
      boots/attaches to VM 214 or a clone, runs the phase, scans serial for faults, captures
      QMP screenshots, writes `serial.log`, `commands.log`, `replay.jsonl`, `manifest.json`,
      `e2fsck.txt`, verdict JSON. Reuse `tools/steam/qmp_shot.py`, `tools/evidence_rig.py`,
      `tools/cp/p9/boot_p9.py` helpers. Owner: harness.
- [ ] **T1.5 — Save/prefix locator + reboot round-trip.** Per-game save path map (native Linux
      `$HOME`/XDG dirs; Windows `compatdata/<appid>/pfx/drive_c/users/steamuser/...`), snapshot/
      restore helpers, reboot/relaunch automation, `e2fsck -fn` of data volume. Include Dyson
      Sphere Program's existing save folder as first fixture. Owner: harness + game-testers.
- [ ] **T1.6 — Steam compatibility tool packaging (Windows foundation start).** Build
      `tools/games/wine/` that packages the HobbyOS Wine runtime + DXVK + vkd3d-proton +
      `compatibilitytool.vdf`/`toolmanifest.vdf`/launcher into
      `steamapps/compatibilitytools.d/hobbyos-wine`; map Steam env vars
      (`STEAM_COMPAT_DATA_PATH`, `STEAM_COMPAT_CLIENT_INSTALL_PATH`, `STEAM_COMPAT_APP_ID`,
      `WINEPREFIX`, `WINEDLLOVERRIDES`, `PROTON_LOG`), run a minimal PE probe and one cheap game
      through Steam UI. Alternative branch: test unmodified Proton Experimental under HobbyOS and
      record whether it launches; if yes, document it as a selectable fallback. Owner:
      platform-windows.
- [ ] **T1.7 — GPU/Vulkan/GL matrix in harness + runtime selection.** Probe and select NVK vs
      lavapipe vs Venus per VM; validate `libGL`/`libvulkan` DSO paths in the Debian rootfs;
      expose env switches for CI (lavapipe) vs VM 214 GPU (NVK). Owner: storage-gpu +
      platform-linux.
- [ ] **T1.8 — Progress helper + CI wiring.** `tools/games/progress.py claim|set|note` using
      file lock; `games_progress.md` remains readable markdown; add `make games_inventory`/
      `games_gate` targets **through the integrator only**. Owner: harness + integrator.

**Gate M1:** from a clean-ish VM 214 state, `tools/games/gate.sh` takes **one native game**
(suggest Necesse) and **one Windows game** (suggest Among Us) through install → launch →
visible → interactive → save/reboot → evidence bundle, both PASS; Steam client still logs in and
launches a pre-existing game; progress helper works with two concurrent writers.

---

### M2 — Native Linux track (5 games)

Runs in parallel with M3 after M0. **Recommended order: Necesse → Plague Inc →
Planetary Annihilation: TITANS → RimWorld → Tomb Raider.**

- [ ] **T2.0 — Native runtime audit.** For each of the 5: full `DT_NEEDED`/`dlopen` closure (run
      under host Linux or inspect with `readelf`/`LD_DEBUG`), syscall profile where available,
      max GLIBC version, required X extensions/GL version, audio init path. Produce
      `evidence/games/native-audit.md` and file concrete gaps against HobbyOS. Owner:
      platform-linux + game-testers.
- [ ] **T2.1 — Shared Linux-ABI/DSO gaps for native titles.** Close generic gaps found by T2.0:
      missing libc/syscall rows, SDL2/GLFW/X11 extension shims, `libGL`/GLX/EGL DSOs, OpenAL,
      CEF stubs/real libs, fontconfig/freetype, pipe/socket quirks, 32-bit loader/lib set.
      Keep xcompat's "honest stub" rule (no extra exports; gates). Owner: platform-linux.
- [ ] **T2.3 — Necesse (1169040).** Verify exact client launch command; run bundled Linux JRE
      with `Necesse.jar` (not just `StartServer.sh`); JVM JIT/GC threads, GLFW window, OpenGL,
      OpenAL; new world/join; save/reboot; resolve StateFlags 6. Owner: game-tester N2 + Java.
- [ ] **T2.4 — Plague Inc: Evolved (246620).** Unity Linux player; OpenGL/X11, input, main menu
      → start scenario; save/reboot. Owner: game-tester N1.
- [ ] **T2.5 — Planetary Annihilation: TITANS (386070).** Coherent UI/CEF + SDL2/FMOD/OpenAL/GL;
      launch, main menu, start skirmish/system editor at minimum; save/reboot if applicable.
      Owner: game-tester N2 + CEF.
- [ ] **T2.6 — RimWorld 1.7 Waylith (.NET 10) (294100).** Debian 13 glibc 2.41 runtime; verify
      CoreCLR JIT (`mmap`/`mprotect` RW→RX, memfd), `libVulkanEx`/`libslang` Vulkan via NVK or
      lavapipe, X11 window/input, main menu → new colony; save/reload; audio. Do not reference
      old Unity/Mono plan for behavior. Owner: game-tester N3 + .NET/Vulkan.
- [ ] **T2.7 — Tomb Raider (203160) — 32-bit track.** Exercise HobbyOS ELF32 execution with real
      `/lib/ld-linux.so.2`, glibc 2.15 runtime, 32-bit libX11/GL/SDL2/CEF/FMOD/fontconfig; the
      `TombRaider.sh` wrapper; launch to main menu, start game, save/reboot. If a 32-bit DSO
      gap is the sole blocker, file exact missing symbol/library and implement generically.
      Owner: game-tester N3 + 32-bit.
- [ ] **T2.8 — Native track gate + docs.** Re-run all 5 through `gate.sh`; write per-game
      verdicts; update `games_progress.md`; list remaining platform gaps as explicit tickets.

**Gate M2:** all 5 native games have install + launch + visible + interactive evidence; at least
4 PASS; any remaining gaps are concrete HobbyOS items with logs (no hand-waving). `tools/games/gate_all.sh --track native`
reports the 5-row matrix.

---

### M3 — Windows runtime foundation (Wine / DXVK / vkd3d-proton / Steam tool)

Runs in parallel with M2 after M0.

- [ ] **T3.1 — Pin and package the Windows runtime.** Reuse `docs/cyberpunk.md` / `tools/cp/`
      Wine 11 + vkd3d-proton stack and build/pin DXVK (d3d9/d3d10/d3d11) + vkd3d-proton (d3d12)
      alongside it for the Debian 13 rootfs; record exact versions, build recipe, hashes,
      `DT_NEEDED`/glibc floor; stage under `/CP/WINE` or rootfs path used by the compat tool.
      Owner: platform-windows.
- [ ] **T3.2 — 32-bit Windows (WoW64) support.** Make PE32 games run under the same runtime
      (32-bit wine/libwine, 32-bit Vulkan/DXVK DLLs, `wineboot` in prefix); prove with `cmd.exe`,
      a D3D9 sample, and one real PE32 title (Supreme Commander or FF6). Owner:
      platform-windows + 32-bit.
- [ ] **T3.3 — Compatibility tool end-to-end from Steam UI.** Finish T1.6: Steam selects the
      HobbyOS tool for an appid, calls its launcher, game runs inside an ext4 `compatdata`
      prefix with the Steam overlay/DRM env; verify `steam_api`/Steam DRM init in at least one
      Steamworks title; verify unmodified Proton Experimental fallback behavior and record it.
      Owner: platform-windows + harness.
- [ ] **T3.4 — Renderer matrix.** Validate in HobbyOS: D3D9→DXVK, D3D11→DXVK, D3D12→vkd3d-proton,
      native Windows Vulkan (No Man's Sky) → Wine Vulkan → NVK; check shader cache writes,
      swapchain/present to X11, fullscreen/windowed, input capture/mouse look. Record per-API
      probe results and any missing Vulkan extensions on NVK. Owner: platform-windows +
      storage-gpu.
- [ ] **T3.5 — Prefix prerequisites layer.** Provide the runtime prerequisites Steam normally
      installs (`Steamworks Common Redistributables`, VC++ runtimes, DirectX/d3dcompiler, .NET
      if a title needs it, fonts/media) into new prefixes automatically; no manual clicking per
      game. Owner: platform-windows.
- [ ] **T3.6 — Engine-family smoke tests + blocker triage.** Minimal launches to first failure
      for one representative of each family: Unity IL2CPP (Among Us), Unity Mono (Timberborn),
      Unreal 5 (Satisfactory or Expedition 33), Decima (HZD), Creation 2 (Starfield), REDengine
      (Cyberpunk), custom/Vulkan (NMS), 32-bit DX9 (SupCom), 32-bit custom (FF6), EAC (BLEACH).
      Produce a shared blocker list ranked by how many games it unblocks; fix shared items
      first. Owner: platform-windows + game-testers.
- [ ] **T3.7 — Performance & memory baseline.** For each engine family record launch→menu time,
      menu/world fps (where available), RSS, thread/process counts on VM 214 GPU; identify
      kernel-hot paths (the Cyberpunk P9 profile found `proc_lock`/scanout costs). Feed shared
      fixes to platform lanes. Owner: platform-windows + storage-gpu.

**Gate M3:** Steam UI installs and launches a Steamworks Windows game through
`hobbyos-wine` to its main menu on VM 214 with a screenshot; D3D9, D3D11, D3D12, Vulkan each
render a probe; a PE32 game reaches its menu; BLEACH/EAC has a measured disposition or a
documented test plan. At least one game from each engine family has a first-failure report.

---

### M4 — Windows game waves (19 games)

Each game is a task; run in parallel across game-testers once M3's gate has the shared runtime
working. Every task uses the same checklist: **install → launch → visible (screenshot) →
interactive (5 min) → save/reboot (where applicable) → audio → performance → evidence bundle →
`games_progress.md`**. For a first failure, log the exact missing DLL/syscall/Vulkan extension
and hand it to the owning platform lane; do not patch game files.

#### Wave W1 — 32-bit / legacy / simplest (start here)

- [ ] **G-W1.1 — Among Us (945360).** Unity IL2CPP x64, D3D11; `Among Us.exe`; menu → local
      game/play; verify online-only limitations (offline local mode if available).
- [ ] **G-W1.2 — Planetbase (403190).** PE32 Unity, D3D11; 32-bit WoW64 + DXVK; new colony;
      save/reload.
- [ ] **G-W1.3 — FINAL FANTASY VI (382900).** PE32, SDL2/Qt5; launch `FF6.exe` (not just
      launcher); menu → new game; save.
- [ ] **G-W1.4 — Supreme Commander (9350).** PE32 DX9; `bin/SupremeCommander.exe`; D3D9→DXVK;
      skirmish match start; save/reload if applicable.
- [ ] **G-W1.5 — Supreme Commander: Forged Alliance (9420).** Same as W1.4 on FA build.

#### Wave W2 — 64-bit Unity

- [ ] **G-W2.1 — Dungeons of Hinterberg (1983260).** Unity IL2CPP, D3D11; menu → new game;
      save/reload.
- [ ] **G-W2.2 — Dyson Sphere Program (1366540).** Unity, D3D11; menu → new game; verify existing
      saves under `compatdata/1366540` load (user's saves fixture).
- [ ] **G-W2.3 — Sea of Stars: Sunset Edition (1244090).** Unity IL2CPP, D3D11; menu → new game;
      save/reload.
- [ ] **G-W2.4 — Timberborn (1062090).** Unity, D3D11/12; menu → new settlement; save/reload.

#### Wave W3 — modern DX12 / UE5 / Vulkan

- [ ] **G-W3.1 — No Man's Sky (275850).** Windows Vulkan; `Binaries/NMS.exe`; Wine Vulkan →
      NVK; menu → new game; save/reload; large data streaming perf.
- [ ] **G-W3.2 — Satisfactory (526870).** UE5 DX12; `FactoryGameSteam.exe`; menu → new save;
      save/reload; memory/GPU baseline.
- [ ] **G-W3.3 — Avowed (2457220).** UE5 DX12; `Avowed.exe`; menu → new game; save/reload.
- [ ] **G-W3.4 — Clair Obscur: Expedition 33 (1903340).** UE5 DX12; `Expedition33_Steam.exe`;
      menu → new game; save/reload.
- [ ] **G-W3.5 — The Elder Scrolls IV: Oblivion Remastered (2623190).** UE5 DX12; 128 GB install
      (check volume space first); menu → new game; save/reload.
- [ ] **G-W3.6 — Horizon Zero Dawn Complete Edition (1151640).** Decima DX12; menu → new game;
      save/reload.
- [ ] **G-W3.7 — Starfield (1716740).** Creation Engine 2 DX12; 148.66 GB; menu → new game;
      save/reload; record RAM/VRAM needs and any missing DX12 features.
- [ ] **G-W3.8 — Wild Life Demo (1767750).** UE DX12 demo; StateFlags 38 — verify install
      completeness/update; launch to menu; play demo.
- [ ] **G-W3.9 — BLEACH Rebirth of Souls (1689620).** Engine/EAC; first attempt through
      `start_protected_game.exe`/`BLEACH_Rebirth_of_Souls.exe`; if EasyAntiCheat refuses HobbyOS,
      capture exact EAC error/kernel-log evidence and record BLOCKED (external) with re-test
      trigger; do **not** bypass.

#### Wave W4 — Cyberpunk 2077 (reuse existing track)

- [ ] **G-W4.1 — Cyberpunk 2077 (1091500).** Reuse `docs/cyberpunk.md` / `tools/cp/p8`/`p9`
      recipe on VM 214 (RTX 6000 Ada NVK if attached; else virtio-gpu/Venus); install into
      HobbyOS Steam library, launch via Steam compat tool, main menu screenshot, load save,
      play ≥5 min, save/reboot/reload, compare against P9 baseline; record GPU/perf differences
      from strix/RX 9070 XT. Owner: game-tester W4 + platform-windows.

**Gate M4:** every one of the 19 Windows games has install + launch + visible + interactive
evidence (or proven external BLOCKED with raw evidence); all 5 native games remain green;
`tools/games/gate_all.sh` reports 24 rows with no `TODO`.

---

### M5 — Integration, regression, and final acceptance

- [ ] **T5.1 — `tools/games/gate_all.sh`.** Runs the full 24-game matrix from a clean VM state
      (or documented per-game boots), validates inventory count = 24 + 6 tools, checks every
      evidence bundle against schema, fails on missing/blank screenshots/fault rows, writes
      `evidence/games/acceptance.json` + markdown. Owner: harness + integrator.
- [ ] **T5.2 — Full regression run.** Re-run `games_goal.md` §3.9 gates on the merged tree and
      VM 214; compare with M0 baseline; fix or quarantine any regression with evidence. Owner:
      integrator.
- [ ] **T5.3 — Clean reproducibility.** From git + NAS + documented commands, rebuild the
      HobbyOS image/rootfs/compat tool and a fresh VM 214 clone; install and run at least one
      native and one Windows game without hand edits; restore the working VM 214 snapshot.
      Owner: storage-gpu + integrator.
- [ ] **T5.4 — Write `docs/games-report.md`.** 24-row table (install/launch/visible/interactive/
      save/audio/perf/verdict/evidence path), external blockers, platform fixes landed with
      commits, known gaps/perf notes, how to launch every game. Commit pointer report + update
      `games_progress.md` to final. Owner: integrator.
- [ ] **T5.5 — Cleanup/handoff.** Remove temporary probes/debug switches; keep gates/tests;
      verify no game assets in git (`tools/cp/check-no-game-files.sh` plus games checker);
      confirm VM 214 left bootable with Steam working; give user the short "how to play" list.
      Owner: integrator.

**Gate M5 (program done):** `gate_all.sh` exit 0; 24/24 evidence-backed verdicts; regression
green; fresh-clone reproduction proven; `docs/games-report.md` committed; user signed off.

---

## 5. Per-game order and parallelism (summary)

```
M0 ─┬─► M1 harness ─┬─► M2 native: Necesse → PlagueInc → PA:Titans → RimWorld → Tomb Raider
    │                └─► M3 Windows foundation → W1 (Among Us, Planetbase, FF6, SupCom, SupCom FA)
    │                                            → W2 (Dungeons, DSP, Sea of Stars, Timberborn)
    │                                            → W3 (NMS, Satisfactory, Avowed, Expedition33, Oblivion,
    │                                                  HZD, Starfield, Wild Life, BLEACH)
    │                                            → W4 (Cyberpunk 2077)
    └───────────────────────────────► M5 gate_all + regression + report
```

Waves can overlap once M3 gate is green: W1 starts first (32-bit/D3D9/D3D11), W2 alongside,
W3 staggered by install size (Starfield/Oblivion need disk headroom; verify free space before
copying). The 5 native games are independent of Windows work and should run in parallel.

---

## 6. Testing & evidence strategy

### 6.1 Tiers

| Tier | What | Where |
|---|---|---|
| Host/tooling | `inventory.py` schema/fixture tests, `gate.sh` dry-run tests, progress helper tests | linuxci/workstation, `make host_tests*` |
| Unit | HobbyOS kernel units (intel + arm) after any kernel change | `./run_unit_tests.sh`, `./run_unit_tests_intel.sh` |
| Integration | `MODE=test` userland wave; existing Steam/Chrome gates | local KVM/VM 214 |
| Game gate | real VM 214 boot + Steam/IceWM + QMP input + screenshots + serial + save/reboot | `tools/games/gate.sh` |
| Program | `gate_all.sh` 24-game matrix + regression suite | VM 214 + report |

### 6.2 Per-game test inventory

Every game gets the same gate phases (`install`, `launch`, `play`, `save`) plus audio/perf rows.
Add targeted probes only where needed (e.g. `vkenum`, `wine` d3d probe, JVM probe, 32-bit DSO
probe); probes live in `tools/games/probes/` and are cited in evidence.

### 6.3 Evidence bundle layout (frozen, F2)

```
evidence/games/<appid>/<YYYY-MM-DDTHHMMSSZ>/
  verdict.json          # appid, title, track, git rev, VM id, verdict, phases, blockers
  serial.log            # full VM serial for the run
  commands.log          # exact commands + env + timings
  replay.jsonl          # QMP input events (keys/mouse) + timestamps
  manifest.json         # inventory match + sha256 of game binaries/appmanifest/evidence
  screenshots.md        # each PNG: time, phase, what is visible, not-black check
  00_launch.png ...     # QMP screenshots
  e2fsck.txt            # e2fsck -fn output + exit code after save/reboot (where applicable)
  audio.txt             # audio evidence / silent disposition
  perf.json             # launch→menu s, RSS, threads, fps if measurable
```

### 6.4 Evidence standards

- A screenshot is not evidence until opened and described (title/menu text visible; not black).
- A PASS without a `verdict.json` + `gate.sh` exit 0 is invalid.
- Serial fault scan must be clean for the run; cite any pre-existing known red explicitly.
- Numbers (sizes, fps, times, memory) must come from a real run/log; never estimate.
- Game assets stay out of git; hashes and paths only.

---

## 7. Parallel execution plan

### 7.1 Lanes

| Lane | Scope | Owns (files/dirs) | Depends on | Runs parallel with |
|---|---|---|---|---|
| **L1 `platform-linux`** | Linux-ABI kernel/user gaps, DSOs, SDL/GL/Vulkan/CEF/Java/32-bit | `src/kernel/linux_compat*.c`, `src/kernel/linux_exec.c`, `src/kernel/elf_*.c`, `src/user/xcompat/**`, `tools/games/runtime/linux/**`, `tools/mesa/**` (coordinate) | M0 | L2, L3, L4 |
| **L2 `platform-windows`** | Wine/DXVK/vkd3d-proton packaging, Steam compat tool, Windows runtime rootfs additions | `tools/games/wine/**`, `tools/games/runtime/windows/**`, `tools/cp/**` (reuse, don't break) | M0 | L1, L3, L4 |
| **L3 `storage-gpu`** | VM 214 recipe, ext4/NFS volumes, GPU NVK/Venus/lavapipe, X11/input/audio, reboot | `tools/games/storage/**`, `tools/games/vm/**`, kernel storage/gpu files as needed (single writer per file), `docs/games-vm214.md` | M0 | L1, L2, L4 |
| **L4 `harness`** | Inventory, gate CLI, Steam/QMP automation, evidence, progress helper | `tools/games/*.py`, `tools/games/gate.sh`, `tools/games/gate_all.sh`, `tools/games/progress.py`, `evidence/games/inventory.*` | M0 | L1, L2, L3 |
| **L5 `game-testers`** | Run gates per game/wave, triage failures, capture evidence, update board | `evidence/games/<appid>/**`, rows in `games_progress.md` | M1/M3 | Each other (different appids) |
| **L6 `integrator`** | Shared files, merges, gates, report, final acceptance | `Makefile`, `games_plan.md`, `games_goal.md`, `games_progress.md` structure, `docs/games-report.md`, `docs/games-*.md` | all | — |

**Rules:** one writer per file; L1/L2/L3 propose changes to shared files via the integrator;
L5 agents only edit their own evidence dirs and their own progress rows/claims; no lane runs
two disk builds at once; all worktrees are `HOBBYOS_ROOT`-aware.

### 7.2 Session briefs (starting points)

- **L1 platform-linux:** Load `hobbyos-kernel-constraints`, `hobbyos-build-and-run`,
  `hobbyos-run-tests`. First: T0.4 native audit, T2.0, T2.1; then support T2.3–T2.7. DoD: native
  gate M2 green; no regression in unit/host tiers; every change has a probe/evidence.
- **L2 platform-windows:** Load `hobbyos-port-planning` planning docs + read `docs/cyberpunk.md`
  §0.2/§6 and `docs/cp-pfx.md`/`cp-vk*.md`. First: T1.6/T3.1, T3.2. DoD: M3 gate green; compat
  tool reproducible from repo; no game files modified.
- **L3 storage-gpu:** Load `hobbyos-proxmox-gpu`, `hobbyos-screenshot`, `hobbyos-gui-test`.
  First: T0.1/T0.5/T0.6, T5.3. DoD: VM 214 baseline recorded + snapshot, ext4 proof, GPU/audio
  matrix, reproducible recipe.
- **L4 harness:** Load `hobbyos-gaming`, `hobbyos-screenshot`, `hobbyos-gui-test`,
  `hobbyos-run-tests`. First: T0.2/T0.3/T0.7/T1.1–T1.5, T1.8, T5.1. DoD: M1 gate green; every
  game runnable via one CLI; evidence schema validated.
- **L5 game-testers:** Load `hobbyos-gaming`, `hobbyos-screenshot`, `hobbyos-gui-test`. For each
  assigned appid: claim row, run inventory check, `gate.sh`, capture/inspect screenshots, record
  verdict/blocker, append evidence log. DoD: row PASS or BLOCKED (external) with evidence path.
  Never edit game files; never fabricate; 30s stall = defect.
- **L6 integrator:** Load `hobbyos-run-tests`, `hobbyos-x64-remote-build`. Merge worktrees
  locally (never push); keep single writer on `Makefile`/docs; run gates on merged tree; write
  final report; verify counts programmatically (24 games vs inventory).

### 7.3 Frozen interfaces (binding)

| # | Interface | Owner (sole writer) | Shape / change protocol |
|---|---|---|---|
| **F1** | Inventory JSON | L4 harness | `{generated_at, nas_root, apps:[{appid,name,installdir,size_bytes,buildid,stateflags,track,engine,api,exes[],hashes{...},is_tool}]}`; counts must total 30 (24 games + 6 tools); changes by PR-style note in `games_plan.md` + re-run. |
| **F2** | Evidence bundle | L4 harness | Layout in §6.3; `verdict.json` schema versioned; lanes may add files, not rename/remove required ones. |
| **F3** | Gate CLI | L4 harness | `tools/games/gate.sh --appid <id> --phase install\|launch\|play\|save --evidence <dir> [--vm 214] [--clone <dir>]`; exit 0 only on evidence pass; `gate_all.sh --nas ... --out ...`. |
| **F4** | VM 214 baseline | L3 storage-gpu | Snapshot name, disk/mount layout, volume labels/mount points, serial/QMP endpoints recorded in `docs/games-vm214.md`; no lane changes VM config without L6 ack. |
| **F5** | Steam compat tool | L2 platform-windows | `steamapps/compatibilitytools.d/hobbyos-wine/` with `compatibilitytool.vdf`, `toolmanifest.vdf`, launcher; tool id `hobbyos-wine`; env contract documented in `tools/games/wine/README.md`. |
| **F6** | Rootfs/image build | L6 integrator | Base: `tools/steam/mk_steam_rootfs.sh` + Debian 13 multiarch; any package additions go through the integrator's Makefile/rootfs recipe and get a manifest/hash. |
| **F7** | Progress board protocol | L6 integrator | Claim/update rules in `games_progress.md`; read-modify-write under lock; append-only Event Log; status vocabulary in `games_goal.md` §2.2. |
| **F8** | Launch/desktop entry | L4 harness | Games launched via Steam; optional IceWM `.desktop`/menu entry named by appid/title; no hardcoded menu slots. |

### 7.4 Integration protocol

- Work in worktrees/branches per lane; commit locally only (repo rule: never push). Small,
  focused commits with evidence paths in messages.
- Integrator merges lanes into the working branch; resolves `Makefile`/docs conflicts; runs
  gates on the merged tree.
- Shared kernel files touched by multiple lanes: single writer per file at a time; coordinate via
  `games_progress.md` "Claims" section before editing.
- Never run two disk builds concurrently; use scoped kills (`fuser -k disk.img`); no broad
  `pkill -f qemu-system` on shared hosts.
- Before reporting/committing docs, re-check `git status`/`git log` — the user may have committed
  or edited files between turns; never amend or push theirs.

### 7.5 Progress board protocol (see `games_progress.md`)

1. Read the board; pick an unclaimed task/game.
2. Claim under file lock (`flock` or `tools/games/progress.py claim --id <task> --owner <lane>`),
   set Owner/Status=`CLAIMED`, append `CLAIM <UTC> <task> <owner>` to Event Log.
3. Move to `IN_PROGRESS` when work starts; record evidence path in the row as soon as one exists.
4. Blockers: Status=`BLOCKED`, write the exact blocker + next owner in Notes; append `BLOCK`.
5. Done: only after `gate.sh` exit 0 + evidence dir; set `DONE`/verdict and evidence path; append
   `DONE` with gate command/result. Never edit another owner's row without their handoff note.
6. Keep rows short — details go in evidence `verdict.json` and `docs/games-report.md`.

---

## 8. Risks & mitigations

| # | Risk | Mitigation |
|---|---|---|
| R1 | VM 214 access unavailable / unknown GPU | T0.1 first; use Proxmox console or user-provided key; snapshot before change; if GPU absent use lavapipe/Venus and record perf gap. Stop and ask if access can't be restored. |
| R2 | 776 GB games vs disk space | Stage one wave at a time; attach large ext4 volume on c2flash; delete/rotate after evidence; never copy all games at once without checking free space; `gate_all` can re-stage from NAS per game. |
| R3 | Anti-cheat (BLEACH EasyAntiCheat) or online-only games refuse | No bypass; capture exact error; mark BLOCKED (external) with re-test trigger; keep all HobbyOS-side work separate. |
| R4 | Modern DX12/UE5 games need features NVK/Vulkan/Wine lack | T3.6 engine-family first-failure triage; fix shared blockers first; use lavapipe/NVK variants; record unsupported feature evidence before declaring external/impossible. |
| R5 | 32-bit stack gaps (Tomb Raider, FF6, Planetbase, SupCom) | Dedicated T2.7/T3.2 tasks; generic ELF32/32-bit DSO/WoW64 work; test with small probes before full games. |
| R6 | Performance (Cyberpunk P9 ~19–26 fps at 720p on strix; NVK path differs) | Record baseline per game; target playable not benchmark parity; profile kernel hot paths; no 30s deadlocks; document gaps. |
| R7 | Game updates change buildids/hashes/blockers | Fingerprint at install; regenerate inventory; evidence records buildid; re-run failed games after updates. |
| R8 | Steam DRM/steam_api fails under compat tool | T3.3 verify Steamworks title; pass Steam env/args; test unmodified Proton Experimental fallback; never crack. |
| R9 | Storage corruption / reboot loss | ext4 + fsync/sync gates; `e2fsck -fn` after each save test; VM snapshots; per-game data volume; no writes to NAS master. |
| R10 | Regression of working features | M0 baseline; M5 full regression; single writer/integrator; don't touch Steam/Chrome paths without gates. |
| R11 | Parallel agents collide on files/progress | Frozen interfaces F1–F8; file ownership map; progress lock; evidence dirs per appid; integrator merges. |

---

## 9. Open questions (close in M0)

1. How does this workstation reach VM 214 (SSH key/console/Proxmox API)? Current `ssh` to c2 is
   refused. Who provides access?
2. VM 214 exact config (RAM/cores/disk/GPU/NUMA/hugepages), and is the RTX 6000 Ada passed
   through or is it virtio-gpu/lavapipe? What does HobbyOS see in `/dev/dri`?
3. Is `/mnt/fast/games` mounted/visible in VM 214? If not, what NFS/SMB export path should
   HobbyOS use, and is read-only enough (source) plus ext4 library (target)?
4. What is the exact current HobbyOS image/rootfs on VM 214 (commit, `disk.img`/rootfs hash,
   Steam version, login/offline state, free space)?
5. Do the three StateFlags≠4 games (Necesse, RimWorld, Wild Life Demo) need a Steam update/verify
   before fingerprinting?
6. Audio device/path on VM 214 (virtio-sound/ALSA/Pulse) and whether every game must produce
   audible output for PASS or only initialize.
7. For BLEACH/EasyAntiCheat, does the user want us to treat anti-cheat refusal as an acceptable
   external blocker (no bypass)? Confirm in M0/M4.
8. Is online Steam login available on VM 214 for install/first-run, and should final tests also
   run offline (Steam offline mode) for single-player titles?

---

## Appendix A — Key commands and file references

```bash
# Inventory (once T1.1 exists)
python3 tools/games/inventory.py --nas /mnt/fast/games --out evidence/games/inventory.json

# Gate one game (once T1.4 exists)
bash tools/games/gate.sh --appid 1169040 --phase launch --evidence evidence/games/1169040/$(date -u +%Y%m%dT%H%M%SZ)

# Whole matrix (once T5.1 exists)
bash tools/games/gate_all.sh --nas /mnt/fast/games --out evidence/games/acceptance.json

# Existing precedents to reuse
bash tools/steam/test_steam_login.sh --disk <hobbyos-disk>
bash tools/cp/p9/run-p9.sh          # Cyberpunk play/save/reload harness (host side)
python3 tools/evidence_rig.py --help
python3 tools/steam/qmp_shot.py <qmp-sock> <out.ppm>
tools/cp/check-no-game-files.sh
./run_unit_tests_intel.sh
make host_tests
```

Key docs: `docs/steam.md` (historical), `docs/steam-x64-evidence.md`, `docs/chrome-acceptance-report.md`
(C7 NVK/RTX 6000 Ada, C8 audio/desktop), `docs/cyberpunk.md` (Wine/vkd3d-proton/Venus P0–P9),
`docs/cp-p9.md`, `docs/cp-pfx.md`, `docs/cp-ext2w.md`, `docs/cp-nfs.md`, `docs/cp-vk.md`,
`docs/ext4-root.md`, `docs/gpu-abi.md`, `docs/linux-abi.md`, `docs/rimworld-plan.md` (stale for
the installed 1.7 build), `skills/hobbyos-gaming/SKILL.md`, `skills/hobbyos-port-planning/SKILL.md`.

## Appendix B — Regenerating the inventory table

```bash
# appid/name/installdir/size/state from ACFs
python3 - <<'PY'
import glob,re,os
for f in sorted(glob.glob('/mnt/fast/games/steamapps/appmanifest_*.acf')):
    t=open(f,errors='replace').read()
    g=lambda k:(re.search(r'"%s"\s+"([^"]*)"'%k,t) or [None,''])[1]
    print(g('appid'), g('name'), g('installdir'), g('SizeOnDisk'), g('StateFlags'), g('buildid'))
PY

# native binary / engine markers (example)
file "/mnt/fast/games/steamapps/common/RimWorld/RimWorld"
readelf -d "/mnt/fast/games/steamapps/common/Planetary Annihilation Titans/PA" | grep NEEDED
find "/mnt/fast/games/steamapps/common/<game>" -maxdepth 2 -iname 'UnityPlayer.dll' -o -iname 'Engine' -o -iname 'GameAssembly.dll'
```

## 10. Fix log (append-only, newest first)

- 2026-12-19 — v1 created. Inventory measured from `/mnt/fast/games` (30 manifests = 24 games,
  775.66 GB + 6 tools); grounded current tree capabilities (Steam installers/login harness,
  Debian 13 Steam rootfs, ELF32 paths, mount namespaces, ext4 RW, NVK RTX 6000 Ada Chrome C7,
  lavapipe/Venus Vulkan, Wine/vkd3d Cyberpunk P9); flagged stale `docs/rimworld-plan.md`
  (installed RimWorld is 1.7.5028 Waylith/.NET 10/Vulkan/glibc 2.38) and stale `docs/steam.md`;
  recorded c2 SSH access refusal and missing VM 214 docs as M0 blockers.
