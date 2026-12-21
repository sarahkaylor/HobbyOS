# HobbyOS Steam Games — Program Goal

Status: **v1 — 2026-12-19.** Planning artifact; execution starts when the user issues the
companion `/goal` prompt. Companion files: `games_plan.md` (all tasks, lanes, gates),
`games_progress.md` (live board for parallel sub-agents).

Audience: every agent working this program. Read this file, then `games_plan.md` §0/§7,
then claim work in `games_progress.md` before touching anything.

---

## 1. The Goal

**Make every game in the user's Steam library installable and runnable in HobbyOS itself.**

Reference machine: **HobbyOS x86_64 in Proxmox VM 214 on `c2.localdomain` (192.168.0.19)** —
the VM where the user already has the Steam client working.

Game source: NAS copy of the Steam library at **`/mnt/fast/games`** on the user's workstation
(measured 2026-12-19; NFS export `192.168.5.112:/mnt/Flash/storageds`, 775.66 GB of games).
It holds **30 Steam app manifests**: **24 actual games** + 6 runtime/tool manifests
(`Proton Experimental`, `Steam Linux Runtime 1.0/2.0/3.0/4.0`, `Steamworks Common
Redistributables`). The 24 games are the target; the 6 tools are dependencies and must keep
working.

"Installable and runnable in HobbyOS itself" means:

1. **Installable** — from HobbyOS's own Steam client, the game can be installed/imported into a
   HobbyOS-writable Steam library volume and registered with a valid `appmanifest_<appid>.acf`
   (`StateFlags` installed; Steam Library shows it installed, not as an uninstalled download).
   NAS is the content source/backup; the VM must not stream pixels or audio from another OS.
2. **Runnable** — launched on VM 214 from HobbyOS's IceWM/Steam desktop, renders its own
   window/frames through HobbyOS's X11/OpenGL/Vulkan stack, accepts HobbyOS input, reaches an
   interactive game state (main menu + new-game/load/gameplay), and saves/reloads across a VM
   reboot.
3. **Integrated** — single-player games work offline after install; Steam still works; the game
   files are the user's unmodified purchased copies; saves and compatibility prefixes live on
   HobbyOS-writable storage and survive reboot.

The 24 games split into two execution tracks (detail in `games_plan.md` §2.2 and §4):

| Track | Count | Games | How HobbyOS runs them |
|---|---:|---|---|
| **Native Linux** | 5 | Necesse, Plague Inc: Evolved, Planetary Annihilation: TITANS, RimWorld, Tomb Raider | Ship Linux binaries → HobbyOS Linux-ABI (glibc, X11, GL/Vulkan, audio, JVM/.NET/SDL/CEF) |
| **Windows** | 19 | Among Us, Avowed, BLEACH Rebirth of Souls, Clair Obscur: Expedition 33, Cyberpunk 2077, Dungeons of Hinterberg, Dyson Sphere Program, FINAL FANTASY VI, Horizon Zero Dawn, No Man's Sky, Planetbase, Satisfactory, Sea of Stars, Starfield, Supreme Commander, Supreme Commander: Forged Alliance, The Elder Scrolls IV: Oblivion Remastered, Timberborn, Wild Life Demo | Windows PE binaries → HobbyOS Wine + DXVK/vkd3d-proton + Vulkan runtime, exposed to Steam as a compatibility tool |

The measured inventory (appids, sizes, engines/APIs, launch binaries, blockers) is in
`games_plan.md` §2.2. It is a snapshot — `tools/games/inventory.py` must regenerate and verify it
from `/mnt/fast/games` and the live VM as task T0.3/T1.1.

---

## 2. Definition of Done

### 2.1 Per-game acceptance (all boxes must be checked with evidence)

A game may not be reported DONE from a build log, a host-side run, a screenshot from Linux, or a
claim. Each game needs:

- [ ] **Inventory match** — appid, buildid, installdir, size, launch executable(s) and SHA-256
      fingerprints match the NAS manifest; no game file is modified.
- [ ] **Install** — installed into the HobbyOS-writable Steam library on VM 214 (Steam UI or the
      documented import flow), `appmanifest` present and installed, files verified against the
      NAS manifest.
- [ ] **Launch** — started from HobbyOS's Steam library or IceWM launcher; process tree stays
      alive; serial log shows no panic, `#PF`, `#GP`, `#UD`, or fatal compat error during launch.
- [ ] **Visible** — QMP screenshot shows the game's own first screen/main menu (not black, not a
      crash dialog, not an error box); image inspected and recorded.
- [ ] **Interactive** — scripted QMP keyboard/mouse input moves past the menu into a new game,
      loaded save, or gameplay; a before/after screenshot diff proves the frame changed; at least
      **5 minutes** of gameplay (or one complete playable loop for short-session games) without a
      crash or 30-second stall.
- [ ] **Save / persistence** — where the game supports saving: save, power-cycle the VM, relaunch
      and reload the same save/state; save/prefix bytes are on the writable volume and
      `e2fsck -fn` on the data volume returns 0.
- [ ] **Audio** — game audio path initializes and produces output on HobbyOS's audio stack, or
      the exact silent/no-device disposition is recorded (not silently ignored).
- [ ] **Performance baseline** — record launch→menu time, memory/threads, and fps/frame-time
      where measurable; no regression against the recorded baseline; no 30-second deadlock.
- [ ] **Evidence bundle** — `evidence/games/<appid>/<UTC-timestamp>/` contains `serial.log`,
      screenshots (`.png`) with a `screenshots.md` description, `commands.log`, `manifest.json`
      (hashes), `replay.jsonl` (QMP input), `e2fsck.txt`, and a one-paragraph verdict. The
      committed pointer report is `docs/games-report.md` (created in M5).
- [ ] **Reboot + offline** — after a full VM reboot the game still launches from IceWM/Steam; for
      offline-capable single-player titles, launch and play with the network disconnected.
- [ ] **Progress board** — `games_progress.md` row updated with owner, status, verdict and
      evidence path.

### 2.2 Disposition vocabulary

| Verdict | Meaning |
|---|---|
| **PASS** | All applicable DoD boxes checked, evidence bundle exists, interactive + save/persist verified. |
| **PARTIAL** | Installs/launches but a named DoD box is unmet. The unmet item must be a tracked HobbyOS task, not accepted forever. Not "done". |
| **BLOCKED (external)** | A proven external blocker (e.g. kernel anti-cheat refuses HobbyOS, online-only service refuses). Must include raw evidence, why no OS-side fix exists, and a re-test trigger. Blocked is not a substitute for missing HobbyOS capability. |

**Program completion:** all 24 games have an evidence-backed verdict. No game may be left
"todo", and no HobbyOS-side gap may be left under BLOCKED. Every PARTIAL/BLOCKED has an owner,
a concrete reason, and a re-test condition. The 6 runtime/tool manifests keep working and all
existing gates listed in §3.4 stay green.

### 2.3 Program-level acceptance

- `games_progress.md` shows **24/24 games** with a verdict and evidence directory.
- `tools/games/gate_all.sh` (built in M1/M5) runs the matrix and exits 0 only when every game is
  PASS or an approved external BLOCKED; its report is committed as `docs/games-report.md`.
- Clean rebuild/reproduce from the repo: rootfs builder + HobbyOS image + library volume recipe
  reconstructs a working VM 214 (or a fresh replacement VM) without hand edits.
- No game files in git: `tools/cp/check-no-game-files.sh` (or the games equivalent) passes.
- Regression gates green: Steam install/login gates, Chrome GPU smoke, existing host/unit/
  integration tests, native games build/test paths, ARM64 build/unit tier unaffected.

---

## 3. Verification Steps (how anyone proves it)

The plan creates the scripts; the target paths and commands are frozen in `games_plan.md` §7.3.
Until they exist, use the existing precedents (`tools/steam/test_steam_login.sh`,
`tools/cp/p9/`, `tools/evidence_rig.py`, `tools/steam/qmp_shot.py`).

1. **Inventory check**
   ```bash
   python3 tools/games/inventory.py --nas /mnt/fast/games --out evidence/games/inventory.json
   ```
   Must enumerate **24 games + 6 tools**, match the table in `games_plan.md` §3, and record
   SHA-256 of every `appmanifest` and every launch binary. Regenerate after any Steam update.

2. **Per-game gate** (install → launch → play → save)
   ```bash
   bash tools/games/gate.sh --appid <appid> --phase install --evidence evidence/games/<appid>/<ts>
   bash tools/games/gate.sh --appid <appid> --phase launch  --evidence evidence/games/<appid>/<ts>
   bash tools/games/gate.sh --appid <appid> --phase play    --evidence evidence/games/<appid>/<ts>
   bash tools/games/gate.sh --appid <appid> --phase save    --evidence evidence/games/<appid>/<ts>
   ```
   Each phase exits 0 only on real VM 214 evidence. `launch` waits for a non-black frame and
   scans the serial log for faults; `play` injects scripted QMP input and requires a frame
   change plus 5 minutes alive; `save` reboots and reloads.

3. **Screenshot inspection** — every claimed frame is a PNG captured by QMP from VM 214, opened
   and described by the agent (what is on screen, title/menu text, not-black check). A hash
   without visual confirmation does not count.

4. **Serial/fault scan** — for each run, `grep -E 'PANIC|FATAL|#PF|#GP|#UD|\[KERNEL\].*fault'`
   on the VM serial log must be empty (or the exact known pre-existing row cited and unchanged).

5. **Persistence check** — after `save`: stop/start (or reboot) the VM, relaunch via the same
   gate, confirm the saved state reloads, then run `e2fsck -fn` on the writable data volume and
   record exit code 0 in `e2fsck.txt`.

6. **Audio check** — capture the guest's audio evidence (e.g. wav/stream or ALSA device log) if
   the game has audio; record `PASS`/`SILENT (reason)` in the evidence verdict.

7. **Performance check** — record launch→menu seconds, RSS, thread count, and fps where the
   game exposes it (or a frame-diff cadence); compare to the per-game baseline captured on first
   launch. Record numbers, not adjectives.

8. **Program gate**
   ```bash
   bash tools/games/gate_all.sh --nas /mnt/fast/games --out evidence/games/acceptance.json
   ```
   Produces the 24-row matrix (install/launch/visible/interactive/save/audio/perf/verdict). The
   final answer must include the matrix and the exact evidence paths; a prose claim is not
   acceptance.

9. **Regression suite** (before and after the program, on the merged tree):
   - `make host_tests` / `make host_tests_portable` (per host)
   - `./run_unit_tests.sh` and `./run_unit_tests_intel.sh`
   - existing Steam install/login gates (`tools/steam/test_steam_install.sh`,
     `tools/steam/test_steam_login.sh`)
   - Chrome GPU smoke / acceptance subset on the same VM if available
   - `tools/cp/check-no-game-files.sh`
   - ARM64 build/unit tier remains green (games are x86_64-only, but the OS must not regress).

---

## 4. Constraints (binding)

1. **Use the user's purchased copies only.** Never download, crack, bypass DRM, or modify game
   files. No anti-cheat bypass. All fixes are in HobbyOS, its runtime, or its rootfs/shim layer.
2. **No game assets in git.** Only paths, hashes, manifests, scripts, logs, and screenshots go
   in the repository; game trees stay on NAS / VM volumes and are git-ignored.
3. **VM 214 is the reference machine and must stay working.** Snapshot/copy before invasive
   changes; keep the working Steam client intact; never leave the VM unbootable. Use separate
   data volumes for the games library and prefixes.
4. **Storage.** 775.66 GB of games cannot live on the boot image. Use writable ext4 volumes
   (HobbyOS supports ext4 RW + journal; keep enough free space for updates and shader caches) and
   treat `/mnt/fast/games` as the read-only master/source. Never stage games on FAT16.
5. **Real evidence only.** No fabricated numbers, screenshots, logs, or hashes. A run that did
   not happen is reported as not run. The 30-second deadlock law applies: a hang is a defect.
6. **Single writer per file / lane discipline.** `games_progress.md` is the coordination board;
   claim before working; don't overwrite another agent's rows or evidence. Integrator owns shared
   files (`Makefile`, `docs/games-report.md`, `games_plan.md`).
7. **x86_64 games, ARM64 OS.** The Linux-ABI/Windows game tracks are x86_64-only; do not break
   ARM64 builds/tests, and do not weaken the OS's ARM64 requirements.
8. **Do not regress what works.** Steam client, Chrome with RTX 6000 Ada NVK, Cyberpunk 2077
   track, RimWorld, DOOM ELF, native games, and existing tests must remain green.
9. **No new game-specific kernel hacks.** Prefer generic Linux-ABI/DSO/driver/runtime fixes that
   any game or app can use; document any exception with rationale.
10. **Stop and ask** when: VM 214 access cannot be established, a disk/VM snapshot would be
    destroyed, a game requires a legally/ethically disallowed change, or the next step is an
    irreversible host-level action.

---

## 5. Baseline Facts and Open Unknowns (must be closed in M0)

Measured on the workstation `2026-12-19` from `/mnt/fast/games`:

- 30 manifests; 24 games totaling **775.66 GB**; largest: Starfield 148.66 GB, Oblivion
  Remastered 127.96 GB, BLEACH 78.60 GB, Horizon Zero Dawn 77.54 GB, Avowed 72.59 GB,
  Cyberpunk 2077 66.83 GB.
- Native Linux builds present for 5 games: Necesse (bundled Linux JRE + LWJGL 3.4.1, ELF64),
  Plague Inc: Evolved (Unity ELF64, glibc 2.34), Planetary Annihilation: TITANS (ELF64, glibc
  2.30, bundled CEF/GL), RimWorld (**1.7.5028 rev893, .NET 10 WaylithCLR/CoreCLR, Vulkan via
  `libVulkanEx`/`libslang`, glibc 2.38**), Tomb Raider (**ELF32 i386**, glibc 2.15, 32-bit
  CEF/SDL2).
- The other 19 games are Windows PE builds (64-bit except FINAL FANTASY VI, Planetbase, Supreme
  Commander and Supreme Commander: Forged Alliance, which are PE32/i386). BLEACH Rebirth of Souls
  ships EasyAntiCheat — treat anti-cheat as a first-class external-blocker question.
- `docs/rimworld-plan.md` describes an older Unity/Mono 1.6 RimWorld; the installed copy is the
  1.7.5028 Waylith build above. Treat old plan text as historical and re-audit the real binary.
- `docs/steam.md` (2026-12-12) records an earlier point in Steam bring-up; the tree now ships
  `src/user/installers/hobbyos-install-steam`, `hobbyos-launch-steam` and
  `tools/steam/test_steam_login.sh`, and the user reports the Steam client working on VM 214.
  Capture the live baseline rather than trusting either document.

Unknown until M0 runs (do not guess these):

- VM 214 exact config (vCPUs, RAM, disk, GPU passthrough, hugepages/NUMA, network), and how this
  workstation reaches it: `ssh root@c2.localdomain` and `ssh sarah@c2.localdomain` currently
  return `Permission denied (publickey)` from this box, and repo docs do not yet mention VM 214
  (they document c2 VMs 220/221/350 and 140–145). Restore access via the user's key/console or
  ask Sarah before planning around it.
- Whether VM 214 has the RTX 6000 Ada (`0000:21:00`, `10de:26b1`) passed through or uses
  virtio-gpu/lavapipe; what `/dev/dri` and `vulkaninfo`/`vkenum` report inside HobbyOS.
- Whether `/mnt/fast/games` is reachable from VM 214 and over which protocol (NFS read-only is
  the documented client; writable storage plan needs confirmation).
- Steam login state, installed Steam build/version, rootfs image layout and free space, and
  whether the six runtime/tool manifests are healthy.
- Audio device on VM 214 and the current audio path (virtio-sound / ALSA / Pulse).
- `StateFlags` 6 on Necesse and RimWorld and 38 on Wild Life Demo (the other games are 4):
  Steam considers these three not fully installed/updated — verify content completeness.

---

## 6. What "Good Work" Looks Like

A finished program leaves HobbyOS able to:

- attach/install any title in this library from its own Steam client on VM 214;
- launch both Linux-native and Windows games from IceWM/Steam on HobbyOS's own display;
- play, save, reboot, and reload each game with no game-file edits;
- show a reproducible, evidence-backed 24-row matrix — with real screenshots, serial logs, save
  round-trips, and honest external blockers where one truly exists;
- keep the Steam client, Chrome/GPU path, Cyberpunk/RimWorld work, ARM64 CI, and all existing
  tests green.

No shortcuts, no invented results, no "it should work". Run it, capture it, prove it.
