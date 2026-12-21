# /goal prompts for parallel Hermes instances

Copy one `/goal ...` block into a separate Hermes instance per game. Each prompt is self-contained and assigns a unique dedicated VM name and VMID (`1000000 + appid`), software GPU only, and shared-repo coordination rules so instances can run in parallel. The canonical per-game plan is linked in each heading. Do not run two instances on the same VM or evidence directory.

## 1062090 — Timberborn

Plan: [`1062090-timberborn.md`](1062090-timberborn.md)

```text
/goal Execute the HobbyOS Steam games plan for "Timberborn" (appid 1062090, plan slug timberborn) in /home/sarah/Documents/GitHub/HobbyOS.

Read first (in this order): game_plans/1062090-timberborn.md (this game's plan), game_plans/shared-plan.md, docs/games-report.md, games_progress.md, the latest evidence under evidence/games/1062090/, and the hobbyos-game-compat / hobbyos-rootfs-packaging skills where relevant.

Parallel-safe VM ownership:
- Create your own dedicated HobbyOS VM for this game named `timberborn` (Proxmox VM name `timberborn`; use VMID 1000000+1062090, or the next free VMID if it is already occupied) for the duration of this work. Clone the current VM 214 baseline configuration/disk into your own VMID; use a copy-on-write/linked overlay if available to avoid duplicating the 1 TiB disk; give it its own writable ext4 game data volume, unique MAC/IP, and unique guest diag port/URL. Do not start, stop, reconfigure, or share VM 214 or another agent's VM; other Hermes instances are running in parallel.
- Use a software GPU ONLY in your VM: do not attach hardware GPU/hostpci passthrough and do not use NVK/nouveau hardware ICD. Use a virtual display device with Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Snapshot your VM before changes; stop/remove it when finished. Keep the game library on your VM's writable ext4 volume, never on the boot image/FAT16.

Task and constraints:
- Execute this game's plan in `game_plans/1062090-timberborn.md`, including fixing missing HobbyOS libraries/package-repo entries/kernel Linux compatibility where required. Use parallel subagents for independent local analysis or patches when useful. Keep your VM bootable; do not modify game files, bypass DRM/anti-cheat, commit game assets, or fabricate results. Accept an EULA only where Sarah previously granted permission; decline telemetry/marketing and skip account creation.
- Shared repo coordination: other instances are running in parallel. Only edit your own game's plan/evidence and use `tools/games/progress.py` for board notes; do not edit `games_progress.md` directly or touch another game's files. Do not rewrite `docs/games-report.md` or `evidence/games/acceptance.json`; leave those integrator updates for final aggregation. Avoid changing shared platform source files (kernel/Wine/rootfs/tools) unless necessary; if you must, keep changes minimal, watch for concurrent edits, and record exactly what the integrator needs to merge.
- Run real gate phases on YOUR VM (passing `--vm <your-vmid>` and `--guest-url <your guest diag endpoint>` as needed) into fresh `evidence/games/1062090/<UTC>/` directories with serial.log, screenshots, replay.jsonl, manifest.json, e2fsck.txt and verdict.json. Verify with `tools/games/gate.sh` and `tools/games/tests/run_tests.sh`; do not accept a pixel-diff pass if a fatal error dialog is visible—inspect the screenshots.
- Produce an evidence-backed PASS or proven external BLOCKED verdict for this game. Record the exact evidence path, commands/results and any remaining blocker. Never fabricate results.

Status: PARTIAL. Work the per-game diagnosis/next experiments, pursue shared enablers needed to unblock this title, and produce a real PASS or a proven external BLOCKED verdict.
```

## 1091500 — Cyberpunk 2077

Plan: [`1091500-cyberpunk-2077.md`](1091500-cyberpunk-2077.md)

```text
/goal Execute the HobbyOS Steam games plan for "Cyberpunk 2077" (appid 1091500, plan slug cyberpunk-2077) in /home/sarah/Documents/GitHub/HobbyOS.

Read first (in this order): game_plans/1091500-cyberpunk-2077.md (this game's plan), game_plans/shared-plan.md, docs/games-report.md, games_progress.md, the latest evidence under evidence/games/1091500/, and the hobbyos-game-compat / hobbyos-rootfs-packaging skills where relevant.

Parallel-safe VM ownership:
- Create your own dedicated HobbyOS VM for this game named `cyberpunk-2077` (Proxmox VM name `cyberpunk-2077`; use VMID 1000000+1091500, or the next free VMID if it is already occupied) for the duration of this work. Clone the current VM 214 baseline configuration/disk into your own VMID; use a copy-on-write/linked overlay if available to avoid duplicating the 1 TiB disk; give it its own writable ext4 game data volume, unique MAC/IP, and unique guest diag port/URL. Do not start, stop, reconfigure, or share VM 214 or another agent's VM; other Hermes instances are running in parallel.
- Use a software GPU ONLY in your VM: do not attach hardware GPU/hostpci passthrough and do not use NVK/nouveau hardware ICD. Use a virtual display device with Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Snapshot your VM before changes; stop/remove it when finished. Keep the game library on your VM's writable ext4 volume, never on the boot image/FAT16.

Task and constraints:
- Execute this game's plan in `game_plans/1091500-cyberpunk-2077.md`, including fixing missing HobbyOS libraries/package-repo entries/kernel Linux compatibility where required. Use parallel subagents for independent local analysis or patches when useful. Keep your VM bootable; do not modify game files, bypass DRM/anti-cheat, commit game assets, or fabricate results. Accept an EULA only where Sarah previously granted permission; decline telemetry/marketing and skip account creation.
- Shared repo coordination: other instances are running in parallel. Only edit your own game's plan/evidence and use `tools/games/progress.py` for board notes; do not edit `games_progress.md` directly or touch another game's files. Do not rewrite `docs/games-report.md` or `evidence/games/acceptance.json`; leave those integrator updates for final aggregation. Avoid changing shared platform source files (kernel/Wine/rootfs/tools) unless necessary; if you must, keep changes minimal, watch for concurrent edits, and record exactly what the integrator needs to merge.
- Run real gate phases on YOUR VM (passing `--vm <your-vmid>` and `--guest-url <your guest diag endpoint>` as needed) into fresh `evidence/games/1091500/<UTC>/` directories with serial.log, screenshots, replay.jsonl, manifest.json, e2fsck.txt and verdict.json. Verify with `tools/games/gate.sh` and `tools/games/tests/run_tests.sh`; do not accept a pixel-diff pass if a fatal error dialog is visible—inspect the screenshots.
- Produce an evidence-backed PASS or proven external BLOCKED verdict for this game. Record the exact evidence path, commands/results and any remaining blocker. Never fabricate results.

Status: already full PASS. Treat this run as regression verification/guard; only rerun phases if platform changes could affect it, and preserve the existing PASS evidence path.
```

## 1151640 — Horizon Zero Dawn™ Complete Edition

Plan: [`1151640-horizon-zero-dawn.md`](1151640-horizon-zero-dawn.md)

```text
/goal Execute the HobbyOS Steam games plan for "Horizon Zero Dawn™ Complete Edition" (appid 1151640, plan slug horizon-zero-dawn) in /home/sarah/Documents/GitHub/HobbyOS.

Read first (in this order): game_plans/1151640-horizon-zero-dawn.md (this game's plan), game_plans/shared-plan.md, docs/games-report.md, games_progress.md, the latest evidence under evidence/games/1151640/, and the hobbyos-game-compat / hobbyos-rootfs-packaging skills where relevant.

Parallel-safe VM ownership:
- Create your own dedicated HobbyOS VM for this game named `horizon-zero-dawn` (Proxmox VM name `horizon-zero-dawn`; use VMID 1000000+1151640, or the next free VMID if it is already occupied) for the duration of this work. Clone the current VM 214 baseline configuration/disk into your own VMID; use a copy-on-write/linked overlay if available to avoid duplicating the 1 TiB disk; give it its own writable ext4 game data volume, unique MAC/IP, and unique guest diag port/URL. Do not start, stop, reconfigure, or share VM 214 or another agent's VM; other Hermes instances are running in parallel.
- Use a software GPU ONLY in your VM: do not attach hardware GPU/hostpci passthrough and do not use NVK/nouveau hardware ICD. Use a virtual display device with Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Snapshot your VM before changes; stop/remove it when finished. Keep the game library on your VM's writable ext4 volume, never on the boot image/FAT16.

Task and constraints:
- Execute this game's plan in `game_plans/1151640-horizon-zero-dawn.md`, including fixing missing HobbyOS libraries/package-repo entries/kernel Linux compatibility where required. Use parallel subagents for independent local analysis or patches when useful. Keep your VM bootable; do not modify game files, bypass DRM/anti-cheat, commit game assets, or fabricate results. Accept an EULA only where Sarah previously granted permission; decline telemetry/marketing and skip account creation.
- Shared repo coordination: other instances are running in parallel. Only edit your own game's plan/evidence and use `tools/games/progress.py` for board notes; do not edit `games_progress.md` directly or touch another game's files. Do not rewrite `docs/games-report.md` or `evidence/games/acceptance.json`; leave those integrator updates for final aggregation. Avoid changing shared platform source files (kernel/Wine/rootfs/tools) unless necessary; if you must, keep changes minimal, watch for concurrent edits, and record exactly what the integrator needs to merge.
- Run real gate phases on YOUR VM (passing `--vm <your-vmid>` and `--guest-url <your guest diag endpoint>` as needed) into fresh `evidence/games/1151640/<UTC>/` directories with serial.log, screenshots, replay.jsonl, manifest.json, e2fsck.txt and verdict.json. Verify with `tools/games/gate.sh` and `tools/games/tests/run_tests.sh`; do not accept a pixel-diff pass if a fatal error dialog is visible—inspect the screenshots.
- Produce an evidence-backed PASS or proven external BLOCKED verdict for this game. Record the exact evidence path, commands/results and any remaining blocker. Never fabricate results.

Status: PARTIAL. Work the per-game diagnosis/next experiments, pursue shared enablers needed to unblock this title, and produce a real PASS or a proven external BLOCKED verdict.
```

## 1169040 — Necesse

Plan: [`1169040-necesse.md`](1169040-necesse.md)

```text
/goal Execute the HobbyOS Steam games plan for "Necesse" (appid 1169040, plan slug necesse) in /home/sarah/Documents/GitHub/HobbyOS.

Read first (in this order): game_plans/1169040-necesse.md (this game's plan), game_plans/shared-plan.md, docs/games-report.md, games_progress.md, the latest evidence under evidence/games/1169040/, and the hobbyos-game-compat / hobbyos-rootfs-packaging skills where relevant.

Parallel-safe VM ownership:
- Create your own dedicated HobbyOS VM for this game named `necesse` (Proxmox VM name `necesse`; use VMID 1000000+1169040, or the next free VMID if it is already occupied) for the duration of this work. Clone the current VM 214 baseline configuration/disk into your own VMID; use a copy-on-write/linked overlay if available to avoid duplicating the 1 TiB disk; give it its own writable ext4 game data volume, unique MAC/IP, and unique guest diag port/URL. Do not start, stop, reconfigure, or share VM 214 or another agent's VM; other Hermes instances are running in parallel.
- Use a software GPU ONLY in your VM: do not attach hardware GPU/hostpci passthrough and do not use NVK/nouveau hardware ICD. Use a virtual display device with Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Snapshot your VM before changes; stop/remove it when finished. Keep the game library on your VM's writable ext4 volume, never on the boot image/FAT16.

Task and constraints:
- Execute this game's plan in `game_plans/1169040-necesse.md`, including fixing missing HobbyOS libraries/package-repo entries/kernel Linux compatibility where required. Use parallel subagents for independent local analysis or patches when useful. Keep your VM bootable; do not modify game files, bypass DRM/anti-cheat, commit game assets, or fabricate results. Accept an EULA only where Sarah previously granted permission; decline telemetry/marketing and skip account creation.
- Shared repo coordination: other instances are running in parallel. Only edit your own game's plan/evidence and use `tools/games/progress.py` for board notes; do not edit `games_progress.md` directly or touch another game's files. Do not rewrite `docs/games-report.md` or `evidence/games/acceptance.json`; leave those integrator updates for final aggregation. Avoid changing shared platform source files (kernel/Wine/rootfs/tools) unless necessary; if you must, keep changes minimal, watch for concurrent edits, and record exactly what the integrator needs to merge.
- Run real gate phases on YOUR VM (passing `--vm <your-vmid>` and `--guest-url <your guest diag endpoint>` as needed) into fresh `evidence/games/1169040/<UTC>/` directories with serial.log, screenshots, replay.jsonl, manifest.json, e2fsck.txt and verdict.json. Verify with `tools/games/gate.sh` and `tools/games/tests/run_tests.sh`; do not accept a pixel-diff pass if a fatal error dialog is visible—inspect the screenshots.
- Produce an evidence-backed PASS or proven external BLOCKED verdict for this game. Record the exact evidence path, commands/results and any remaining blocker. Never fabricate results.

Status: already full PASS. Treat this run as regression verification/guard; only rerun phases if platform changes could affect it, and preserve the existing PASS evidence path.
```

## 1244090 — Sea of Stars: Sunset Edition

Plan: [`1244090-sea-of-stars.md`](1244090-sea-of-stars.md)

```text
/goal Execute the HobbyOS Steam games plan for "Sea of Stars: Sunset Edition" (appid 1244090, plan slug sea-of-stars) in /home/sarah/Documents/GitHub/HobbyOS.

Read first (in this order): game_plans/1244090-sea-of-stars.md (this game's plan), game_plans/shared-plan.md, docs/games-report.md, games_progress.md, the latest evidence under evidence/games/1244090/, and the hobbyos-game-compat / hobbyos-rootfs-packaging skills where relevant.

Parallel-safe VM ownership:
- Create your own dedicated HobbyOS VM for this game named `sea-of-stars` (Proxmox VM name `sea-of-stars`; use VMID 1000000+1244090, or the next free VMID if it is already occupied) for the duration of this work. Clone the current VM 214 baseline configuration/disk into your own VMID; use a copy-on-write/linked overlay if available to avoid duplicating the 1 TiB disk; give it its own writable ext4 game data volume, unique MAC/IP, and unique guest diag port/URL. Do not start, stop, reconfigure, or share VM 214 or another agent's VM; other Hermes instances are running in parallel.
- Use a software GPU ONLY in your VM: do not attach hardware GPU/hostpci passthrough and do not use NVK/nouveau hardware ICD. Use a virtual display device with Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Snapshot your VM before changes; stop/remove it when finished. Keep the game library on your VM's writable ext4 volume, never on the boot image/FAT16.

Task and constraints:
- Execute this game's plan in `game_plans/1244090-sea-of-stars.md`, including fixing missing HobbyOS libraries/package-repo entries/kernel Linux compatibility where required. Use parallel subagents for independent local analysis or patches when useful. Keep your VM bootable; do not modify game files, bypass DRM/anti-cheat, commit game assets, or fabricate results. Accept an EULA only where Sarah previously granted permission; decline telemetry/marketing and skip account creation.
- Shared repo coordination: other instances are running in parallel. Only edit your own game's plan/evidence and use `tools/games/progress.py` for board notes; do not edit `games_progress.md` directly or touch another game's files. Do not rewrite `docs/games-report.md` or `evidence/games/acceptance.json`; leave those integrator updates for final aggregation. Avoid changing shared platform source files (kernel/Wine/rootfs/tools) unless necessary; if you must, keep changes minimal, watch for concurrent edits, and record exactly what the integrator needs to merge.
- Run real gate phases on YOUR VM (passing `--vm <your-vmid>` and `--guest-url <your guest diag endpoint>` as needed) into fresh `evidence/games/1244090/<UTC>/` directories with serial.log, screenshots, replay.jsonl, manifest.json, e2fsck.txt and verdict.json. Verify with `tools/games/gate.sh` and `tools/games/tests/run_tests.sh`; do not accept a pixel-diff pass if a fatal error dialog is visible—inspect the screenshots.
- Produce an evidence-backed PASS or proven external BLOCKED verdict for this game. Record the exact evidence path, commands/results and any remaining blocker. Never fabricate results.

Status: PARTIAL. Work the per-game diagnosis/next experiments, pursue shared enablers needed to unblock this title, and produce a real PASS or a proven external BLOCKED verdict.
```

## 1366540 — Dyson Sphere Program

Plan: [`1366540-dyson-sphere-program.md`](1366540-dyson-sphere-program.md)

```text
/goal Execute the HobbyOS Steam games plan for "Dyson Sphere Program" (appid 1366540, plan slug dyson-sphere-program) in /home/sarah/Documents/GitHub/HobbyOS.

Read first (in this order): game_plans/1366540-dyson-sphere-program.md (this game's plan), game_plans/shared-plan.md, docs/games-report.md, games_progress.md, the latest evidence under evidence/games/1366540/, and the hobbyos-game-compat / hobbyos-rootfs-packaging skills where relevant.

Parallel-safe VM ownership:
- Create your own dedicated HobbyOS VM for this game named `dyson-sphere-program` (Proxmox VM name `dyson-sphere-program`; use VMID 1000000+1366540, or the next free VMID if it is already occupied) for the duration of this work. Clone the current VM 214 baseline configuration/disk into your own VMID; use a copy-on-write/linked overlay if available to avoid duplicating the 1 TiB disk; give it its own writable ext4 game data volume, unique MAC/IP, and unique guest diag port/URL. Do not start, stop, reconfigure, or share VM 214 or another agent's VM; other Hermes instances are running in parallel.
- Use a software GPU ONLY in your VM: do not attach hardware GPU/hostpci passthrough and do not use NVK/nouveau hardware ICD. Use a virtual display device with Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Snapshot your VM before changes; stop/remove it when finished. Keep the game library on your VM's writable ext4 volume, never on the boot image/FAT16.

Task and constraints:
- Execute this game's plan in `game_plans/1366540-dyson-sphere-program.md`, including fixing missing HobbyOS libraries/package-repo entries/kernel Linux compatibility where required. Use parallel subagents for independent local analysis or patches when useful. Keep your VM bootable; do not modify game files, bypass DRM/anti-cheat, commit game assets, or fabricate results. Accept an EULA only where Sarah previously granted permission; decline telemetry/marketing and skip account creation.
- Shared repo coordination: other instances are running in parallel. Only edit your own game's plan/evidence and use `tools/games/progress.py` for board notes; do not edit `games_progress.md` directly or touch another game's files. Do not rewrite `docs/games-report.md` or `evidence/games/acceptance.json`; leave those integrator updates for final aggregation. Avoid changing shared platform source files (kernel/Wine/rootfs/tools) unless necessary; if you must, keep changes minimal, watch for concurrent edits, and record exactly what the integrator needs to merge.
- Run real gate phases on YOUR VM (passing `--vm <your-vmid>` and `--guest-url <your guest diag endpoint>` as needed) into fresh `evidence/games/1366540/<UTC>/` directories with serial.log, screenshots, replay.jsonl, manifest.json, e2fsck.txt and verdict.json. Verify with `tools/games/gate.sh` and `tools/games/tests/run_tests.sh`; do not accept a pixel-diff pass if a fatal error dialog is visible—inspect the screenshots.
- Produce an evidence-backed PASS or proven external BLOCKED verdict for this game. Record the exact evidence path, commands/results and any remaining blocker. Never fabricate results.

Status: PARTIAL. Work the per-game diagnosis/next experiments, pursue shared enablers needed to unblock this title, and produce a real PASS or a proven external BLOCKED verdict.
```

## 1689620 — BLEACH Rebirth of Souls

Plan: [`1689620-bleach-rebirth-of-souls.md`](1689620-bleach-rebirth-of-souls.md)

```text
/goal Execute the HobbyOS Steam games plan for "BLEACH Rebirth of Souls" (appid 1689620, plan slug bleach-rebirth-of-souls) in /home/sarah/Documents/GitHub/HobbyOS.

Read first (in this order): game_plans/1689620-bleach-rebirth-of-souls.md (this game's plan), game_plans/shared-plan.md, docs/games-report.md, games_progress.md, the latest evidence under evidence/games/1689620/, and the hobbyos-game-compat / hobbyos-rootfs-packaging skills where relevant.

Parallel-safe VM ownership:
- Create your own dedicated HobbyOS VM for this game named `bleach-rebirth-of-souls` (Proxmox VM name `bleach-rebirth-of-souls`; use VMID 1000000+1689620, or the next free VMID if it is already occupied) for the duration of this work. Clone the current VM 214 baseline configuration/disk into your own VMID; use a copy-on-write/linked overlay if available to avoid duplicating the 1 TiB disk; give it its own writable ext4 game data volume, unique MAC/IP, and unique guest diag port/URL. Do not start, stop, reconfigure, or share VM 214 or another agent's VM; other Hermes instances are running in parallel.
- Use a software GPU ONLY in your VM: do not attach hardware GPU/hostpci passthrough and do not use NVK/nouveau hardware ICD. Use a virtual display device with Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Snapshot your VM before changes; stop/remove it when finished. Keep the game library on your VM's writable ext4 volume, never on the boot image/FAT16.

Task and constraints:
- Execute this game's plan in `game_plans/1689620-bleach-rebirth-of-souls.md`, including fixing missing HobbyOS libraries/package-repo entries/kernel Linux compatibility where required. Use parallel subagents for independent local analysis or patches when useful. Keep your VM bootable; do not modify game files, bypass DRM/anti-cheat, commit game assets, or fabricate results. Accept an EULA only where Sarah previously granted permission; decline telemetry/marketing and skip account creation.
- Shared repo coordination: other instances are running in parallel. Only edit your own game's plan/evidence and use `tools/games/progress.py` for board notes; do not edit `games_progress.md` directly or touch another game's files. Do not rewrite `docs/games-report.md` or `evidence/games/acceptance.json`; leave those integrator updates for final aggregation. Avoid changing shared platform source files (kernel/Wine/rootfs/tools) unless necessary; if you must, keep changes minimal, watch for concurrent edits, and record exactly what the integrator needs to merge.
- Run real gate phases on YOUR VM (passing `--vm <your-vmid>` and `--guest-url <your guest diag endpoint>` as needed) into fresh `evidence/games/1689620/<UTC>/` directories with serial.log, screenshots, replay.jsonl, manifest.json, e2fsck.txt and verdict.json. Verify with `tools/games/gate.sh` and `tools/games/tests/run_tests.sh`; do not accept a pixel-diff pass if a fatal error dialog is visible—inspect the screenshots.
- Produce an evidence-backed PASS or proven external BLOCKED verdict for this game. Record the exact evidence path, commands/results and any remaining blocker. Never fabricate results.

Status: BLOCKED (external), already recorded with validated blocker evidence. Do not bypass anti-cheat; only retest if the retest trigger is met and preserve the blocker bundle.
```

## 1716740 — Starfield

Plan: [`1716740-starfield.md`](1716740-starfield.md)

```text
/goal Execute the HobbyOS Steam games plan for "Starfield" (appid 1716740, plan slug starfield) in /home/sarah/Documents/GitHub/HobbyOS.

Read first (in this order): game_plans/1716740-starfield.md (this game's plan), game_plans/shared-plan.md, docs/games-report.md, games_progress.md, the latest evidence under evidence/games/1716740/, and the hobbyos-game-compat / hobbyos-rootfs-packaging skills where relevant.

Parallel-safe VM ownership:
- Create your own dedicated HobbyOS VM for this game named `starfield` (Proxmox VM name `starfield`; use VMID 1000000+1716740, or the next free VMID if it is already occupied) for the duration of this work. Clone the current VM 214 baseline configuration/disk into your own VMID; use a copy-on-write/linked overlay if available to avoid duplicating the 1 TiB disk; give it its own writable ext4 game data volume, unique MAC/IP, and unique guest diag port/URL. Do not start, stop, reconfigure, or share VM 214 or another agent's VM; other Hermes instances are running in parallel.
- Use a software GPU ONLY in your VM: do not attach hardware GPU/hostpci passthrough and do not use NVK/nouveau hardware ICD. Use a virtual display device with Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Snapshot your VM before changes; stop/remove it when finished. Keep the game library on your VM's writable ext4 volume, never on the boot image/FAT16.

Task and constraints:
- Execute this game's plan in `game_plans/1716740-starfield.md`, including fixing missing HobbyOS libraries/package-repo entries/kernel Linux compatibility where required. Use parallel subagents for independent local analysis or patches when useful. Keep your VM bootable; do not modify game files, bypass DRM/anti-cheat, commit game assets, or fabricate results. Accept an EULA only where Sarah previously granted permission; decline telemetry/marketing and skip account creation.
- Shared repo coordination: other instances are running in parallel. Only edit your own game's plan/evidence and use `tools/games/progress.py` for board notes; do not edit `games_progress.md` directly or touch another game's files. Do not rewrite `docs/games-report.md` or `evidence/games/acceptance.json`; leave those integrator updates for final aggregation. Avoid changing shared platform source files (kernel/Wine/rootfs/tools) unless necessary; if you must, keep changes minimal, watch for concurrent edits, and record exactly what the integrator needs to merge.
- Run real gate phases on YOUR VM (passing `--vm <your-vmid>` and `--guest-url <your guest diag endpoint>` as needed) into fresh `evidence/games/1716740/<UTC>/` directories with serial.log, screenshots, replay.jsonl, manifest.json, e2fsck.txt and verdict.json. Verify with `tools/games/gate.sh` and `tools/games/tests/run_tests.sh`; do not accept a pixel-diff pass if a fatal error dialog is visible—inspect the screenshots.
- Produce an evidence-backed PASS or proven external BLOCKED verdict for this game. Record the exact evidence path, commands/results and any remaining blocker. Never fabricate results.

Status: PARTIAL. Work the per-game diagnosis/next experiments, pursue shared enablers needed to unblock this title, and produce a real PASS or a proven external BLOCKED verdict.
```

## 1767750 — Wild Life Demo

Plan: [`1767750-wild-life-demo.md`](1767750-wild-life-demo.md)

```text
/goal Execute the HobbyOS Steam games plan for "Wild Life Demo" (appid 1767750, plan slug wild-life-demo) in /home/sarah/Documents/GitHub/HobbyOS.

Read first (in this order): game_plans/1767750-wild-life-demo.md (this game's plan), game_plans/shared-plan.md, docs/games-report.md, games_progress.md, the latest evidence under evidence/games/1767750/, and the hobbyos-game-compat / hobbyos-rootfs-packaging skills where relevant.

Parallel-safe VM ownership:
- Create your own dedicated HobbyOS VM for this game named `wild-life-demo` (Proxmox VM name `wild-life-demo`; use VMID 1000000+1767750, or the next free VMID if it is already occupied) for the duration of this work. Clone the current VM 214 baseline configuration/disk into your own VMID; use a copy-on-write/linked overlay if available to avoid duplicating the 1 TiB disk; give it its own writable ext4 game data volume, unique MAC/IP, and unique guest diag port/URL. Do not start, stop, reconfigure, or share VM 214 or another agent's VM; other Hermes instances are running in parallel.
- Use a software GPU ONLY in your VM: do not attach hardware GPU/hostpci passthrough and do not use NVK/nouveau hardware ICD. Use a virtual display device with Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Snapshot your VM before changes; stop/remove it when finished. Keep the game library on your VM's writable ext4 volume, never on the boot image/FAT16.

Task and constraints:
- Execute this game's plan in `game_plans/1767750-wild-life-demo.md`, including fixing missing HobbyOS libraries/package-repo entries/kernel Linux compatibility where required. Use parallel subagents for independent local analysis or patches when useful. Keep your VM bootable; do not modify game files, bypass DRM/anti-cheat, commit game assets, or fabricate results. Accept an EULA only where Sarah previously granted permission; decline telemetry/marketing and skip account creation.
- Shared repo coordination: other instances are running in parallel. Only edit your own game's plan/evidence and use `tools/games/progress.py` for board notes; do not edit `games_progress.md` directly or touch another game's files. Do not rewrite `docs/games-report.md` or `evidence/games/acceptance.json`; leave those integrator updates for final aggregation. Avoid changing shared platform source files (kernel/Wine/rootfs/tools) unless necessary; if you must, keep changes minimal, watch for concurrent edits, and record exactly what the integrator needs to merge.
- Run real gate phases on YOUR VM (passing `--vm <your-vmid>` and `--guest-url <your guest diag endpoint>` as needed) into fresh `evidence/games/1767750/<UTC>/` directories with serial.log, screenshots, replay.jsonl, manifest.json, e2fsck.txt and verdict.json. Verify with `tools/games/gate.sh` and `tools/games/tests/run_tests.sh`; do not accept a pixel-diff pass if a fatal error dialog is visible—inspect the screenshots.
- Produce an evidence-backed PASS or proven external BLOCKED verdict for this game. Record the exact evidence path, commands/results and any remaining blocker. Never fabricate results.

Status: PARTIAL. Work the per-game diagnosis/next experiments, pursue shared enablers needed to unblock this title, and produce a real PASS or a proven external BLOCKED verdict.
```

## 1903340 — Clair Obscur: Expedition 33

Plan: [`1903340-clair-obscur-expedition-33.md`](1903340-clair-obscur-expedition-33.md)

```text
/goal Execute the HobbyOS Steam games plan for "Clair Obscur: Expedition 33" (appid 1903340, plan slug clair-obscur-expedition-33) in /home/sarah/Documents/GitHub/HobbyOS.

Read first (in this order): game_plans/1903340-clair-obscur-expedition-33.md (this game's plan), game_plans/shared-plan.md, docs/games-report.md, games_progress.md, the latest evidence under evidence/games/1903340/, and the hobbyos-game-compat / hobbyos-rootfs-packaging skills where relevant.

Parallel-safe VM ownership:
- Create your own dedicated HobbyOS VM for this game named `clair-obscur-expedition-33` (Proxmox VM name `clair-obscur-expedition-33`; use VMID 1000000+1903340, or the next free VMID if it is already occupied) for the duration of this work. Clone the current VM 214 baseline configuration/disk into your own VMID; use a copy-on-write/linked overlay if available to avoid duplicating the 1 TiB disk; give it its own writable ext4 game data volume, unique MAC/IP, and unique guest diag port/URL. Do not start, stop, reconfigure, or share VM 214 or another agent's VM; other Hermes instances are running in parallel.
- Use a software GPU ONLY in your VM: do not attach hardware GPU/hostpci passthrough and do not use NVK/nouveau hardware ICD. Use a virtual display device with Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Snapshot your VM before changes; stop/remove it when finished. Keep the game library on your VM's writable ext4 volume, never on the boot image/FAT16.

Task and constraints:
- Execute this game's plan in `game_plans/1903340-clair-obscur-expedition-33.md`, including fixing missing HobbyOS libraries/package-repo entries/kernel Linux compatibility where required. Use parallel subagents for independent local analysis or patches when useful. Keep your VM bootable; do not modify game files, bypass DRM/anti-cheat, commit game assets, or fabricate results. Accept an EULA only where Sarah previously granted permission; decline telemetry/marketing and skip account creation.
- Shared repo coordination: other instances are running in parallel. Only edit your own game's plan/evidence and use `tools/games/progress.py` for board notes; do not edit `games_progress.md` directly or touch another game's files. Do not rewrite `docs/games-report.md` or `evidence/games/acceptance.json`; leave those integrator updates for final aggregation. Avoid changing shared platform source files (kernel/Wine/rootfs/tools) unless necessary; if you must, keep changes minimal, watch for concurrent edits, and record exactly what the integrator needs to merge.
- Run real gate phases on YOUR VM (passing `--vm <your-vmid>` and `--guest-url <your guest diag endpoint>` as needed) into fresh `evidence/games/1903340/<UTC>/` directories with serial.log, screenshots, replay.jsonl, manifest.json, e2fsck.txt and verdict.json. Verify with `tools/games/gate.sh` and `tools/games/tests/run_tests.sh`; do not accept a pixel-diff pass if a fatal error dialog is visible—inspect the screenshots.
- Produce an evidence-backed PASS or proven external BLOCKED verdict for this game. Record the exact evidence path, commands/results and any remaining blocker. Never fabricate results.

Status: PARTIAL. Work the per-game diagnosis/next experiments, pursue shared enablers needed to unblock this title, and produce a real PASS or a proven external BLOCKED verdict.
```

## 1983260 — Dungeons of Hinterberg

Plan: [`1983260-dungeons-of-hinterberg.md`](1983260-dungeons-of-hinterberg.md)

```text
/goal Execute the HobbyOS Steam games plan for "Dungeons of Hinterberg" (appid 1983260, plan slug dungeons-of-hinterberg) in /home/sarah/Documents/GitHub/HobbyOS.

Read first (in this order): game_plans/1983260-dungeons-of-hinterberg.md (this game's plan), game_plans/shared-plan.md, docs/games-report.md, games_progress.md, the latest evidence under evidence/games/1983260/, and the hobbyos-game-compat / hobbyos-rootfs-packaging skills where relevant.

Parallel-safe VM ownership:
- Create your own dedicated HobbyOS VM for this game named `dungeons-of-hinterberg` (Proxmox VM name `dungeons-of-hinterberg`; use VMID 1000000+1983260, or the next free VMID if it is already occupied) for the duration of this work. Clone the current VM 214 baseline configuration/disk into your own VMID; use a copy-on-write/linked overlay if available to avoid duplicating the 1 TiB disk; give it its own writable ext4 game data volume, unique MAC/IP, and unique guest diag port/URL. Do not start, stop, reconfigure, or share VM 214 or another agent's VM; other Hermes instances are running in parallel.
- Use a software GPU ONLY in your VM: do not attach hardware GPU/hostpci passthrough and do not use NVK/nouveau hardware ICD. Use a virtual display device with Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Snapshot your VM before changes; stop/remove it when finished. Keep the game library on your VM's writable ext4 volume, never on the boot image/FAT16.

Task and constraints:
- Execute this game's plan in `game_plans/1983260-dungeons-of-hinterberg.md`, including fixing missing HobbyOS libraries/package-repo entries/kernel Linux compatibility where required. Use parallel subagents for independent local analysis or patches when useful. Keep your VM bootable; do not modify game files, bypass DRM/anti-cheat, commit game assets, or fabricate results. Accept an EULA only where Sarah previously granted permission; decline telemetry/marketing and skip account creation.
- Shared repo coordination: other instances are running in parallel. Only edit your own game's plan/evidence and use `tools/games/progress.py` for board notes; do not edit `games_progress.md` directly or touch another game's files. Do not rewrite `docs/games-report.md` or `evidence/games/acceptance.json`; leave those integrator updates for final aggregation. Avoid changing shared platform source files (kernel/Wine/rootfs/tools) unless necessary; if you must, keep changes minimal, watch for concurrent edits, and record exactly what the integrator needs to merge.
- Run real gate phases on YOUR VM (passing `--vm <your-vmid>` and `--guest-url <your guest diag endpoint>` as needed) into fresh `evidence/games/1983260/<UTC>/` directories with serial.log, screenshots, replay.jsonl, manifest.json, e2fsck.txt and verdict.json. Verify with `tools/games/gate.sh` and `tools/games/tests/run_tests.sh`; do not accept a pixel-diff pass if a fatal error dialog is visible—inspect the screenshots.
- Produce an evidence-backed PASS or proven external BLOCKED verdict for this game. Record the exact evidence path, commands/results and any remaining blocker. Never fabricate results.

Status: PARTIAL. Work the per-game diagnosis/next experiments, pursue shared enablers needed to unblock this title, and produce a real PASS or a proven external BLOCKED verdict.
```

## 203160 — Tomb Raider

Plan: [`203160-tomb-raider.md`](203160-tomb-raider.md)

```text
/goal Execute the HobbyOS Steam games plan for "Tomb Raider" (appid 203160, plan slug tomb-raider) in /home/sarah/Documents/GitHub/HobbyOS.

Read first (in this order): game_plans/203160-tomb-raider.md (this game's plan), game_plans/shared-plan.md, docs/games-report.md, games_progress.md, the latest evidence under evidence/games/203160/, and the hobbyos-game-compat / hobbyos-rootfs-packaging skills where relevant.

Parallel-safe VM ownership:
- Create your own dedicated HobbyOS VM for this game named `tomb-raider` (Proxmox VM name `tomb-raider`; use VMID 1000000+203160, or the next free VMID if it is already occupied) for the duration of this work. Clone the current VM 214 baseline configuration/disk into your own VMID; use a copy-on-write/linked overlay if available to avoid duplicating the 1 TiB disk; give it its own writable ext4 game data volume, unique MAC/IP, and unique guest diag port/URL. Do not start, stop, reconfigure, or share VM 214 or another agent's VM; other Hermes instances are running in parallel.
- Use a software GPU ONLY in your VM: do not attach hardware GPU/hostpci passthrough and do not use NVK/nouveau hardware ICD. Use a virtual display device with Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Snapshot your VM before changes; stop/remove it when finished. Keep the game library on your VM's writable ext4 volume, never on the boot image/FAT16.

Task and constraints:
- Execute this game's plan in `game_plans/203160-tomb-raider.md`, including fixing missing HobbyOS libraries/package-repo entries/kernel Linux compatibility where required. Use parallel subagents for independent local analysis or patches when useful. Keep your VM bootable; do not modify game files, bypass DRM/anti-cheat, commit game assets, or fabricate results. Accept an EULA only where Sarah previously granted permission; decline telemetry/marketing and skip account creation.
- Shared repo coordination: other instances are running in parallel. Only edit your own game's plan/evidence and use `tools/games/progress.py` for board notes; do not edit `games_progress.md` directly or touch another game's files. Do not rewrite `docs/games-report.md` or `evidence/games/acceptance.json`; leave those integrator updates for final aggregation. Avoid changing shared platform source files (kernel/Wine/rootfs/tools) unless necessary; if you must, keep changes minimal, watch for concurrent edits, and record exactly what the integrator needs to merge.
- Run real gate phases on YOUR VM (passing `--vm <your-vmid>` and `--guest-url <your guest diag endpoint>` as needed) into fresh `evidence/games/203160/<UTC>/` directories with serial.log, screenshots, replay.jsonl, manifest.json, e2fsck.txt and verdict.json. Verify with `tools/games/gate.sh` and `tools/games/tests/run_tests.sh`; do not accept a pixel-diff pass if a fatal error dialog is visible—inspect the screenshots.
- Produce an evidence-backed PASS or proven external BLOCKED verdict for this game. Record the exact evidence path, commands/results and any remaining blocker. Never fabricate results.

Status: PARTIAL. Work the per-game diagnosis/next experiments, pursue shared enablers needed to unblock this title, and produce a real PASS or a proven external BLOCKED verdict.
```

## 2457220 — Avowed

Plan: [`2457220-avowed.md`](2457220-avowed.md)

```text
/goal Execute the HobbyOS Steam games plan for "Avowed" (appid 2457220, plan slug avowed) in /home/sarah/Documents/GitHub/HobbyOS.

Read first (in this order): game_plans/2457220-avowed.md (this game's plan), game_plans/shared-plan.md, docs/games-report.md, games_progress.md, the latest evidence under evidence/games/2457220/, and the hobbyos-game-compat / hobbyos-rootfs-packaging skills where relevant.

Parallel-safe VM ownership:
- Create your own dedicated HobbyOS VM for this game named `avowed` (Proxmox VM name `avowed`; use VMID 1000000+2457220, or the next free VMID if it is already occupied) for the duration of this work. Clone the current VM 214 baseline configuration/disk into your own VMID; use a copy-on-write/linked overlay if available to avoid duplicating the 1 TiB disk; give it its own writable ext4 game data volume, unique MAC/IP, and unique guest diag port/URL. Do not start, stop, reconfigure, or share VM 214 or another agent's VM; other Hermes instances are running in parallel.
- Use a software GPU ONLY in your VM: do not attach hardware GPU/hostpci passthrough and do not use NVK/nouveau hardware ICD. Use a virtual display device with Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Snapshot your VM before changes; stop/remove it when finished. Keep the game library on your VM's writable ext4 volume, never on the boot image/FAT16.

Task and constraints:
- Execute this game's plan in `game_plans/2457220-avowed.md`, including fixing missing HobbyOS libraries/package-repo entries/kernel Linux compatibility where required. Use parallel subagents for independent local analysis or patches when useful. Keep your VM bootable; do not modify game files, bypass DRM/anti-cheat, commit game assets, or fabricate results. Accept an EULA only where Sarah previously granted permission; decline telemetry/marketing and skip account creation.
- Shared repo coordination: other instances are running in parallel. Only edit your own game's plan/evidence and use `tools/games/progress.py` for board notes; do not edit `games_progress.md` directly or touch another game's files. Do not rewrite `docs/games-report.md` or `evidence/games/acceptance.json`; leave those integrator updates for final aggregation. Avoid changing shared platform source files (kernel/Wine/rootfs/tools) unless necessary; if you must, keep changes minimal, watch for concurrent edits, and record exactly what the integrator needs to merge.
- Run real gate phases on YOUR VM (passing `--vm <your-vmid>` and `--guest-url <your guest diag endpoint>` as needed) into fresh `evidence/games/2457220/<UTC>/` directories with serial.log, screenshots, replay.jsonl, manifest.json, e2fsck.txt and verdict.json. Verify with `tools/games/gate.sh` and `tools/games/tests/run_tests.sh`; do not accept a pixel-diff pass if a fatal error dialog is visible—inspect the screenshots.
- Produce an evidence-backed PASS or proven external BLOCKED verdict for this game. Record the exact evidence path, commands/results and any remaining blocker. Never fabricate results.

Status: PARTIAL. Work the per-game diagnosis/next experiments, pursue shared enablers needed to unblock this title, and produce a real PASS or a proven external BLOCKED verdict.
```

## 246620 — Plague Inc: Evolved

Plan: [`246620-plague-inc-evolved.md`](246620-plague-inc-evolved.md)

```text
/goal Execute the HobbyOS Steam games plan for "Plague Inc: Evolved" (appid 246620, plan slug plague-inc-evolved) in /home/sarah/Documents/GitHub/HobbyOS.

Read first (in this order): game_plans/246620-plague-inc-evolved.md (this game's plan), game_plans/shared-plan.md, docs/games-report.md, games_progress.md, the latest evidence under evidence/games/246620/, and the hobbyos-game-compat / hobbyos-rootfs-packaging skills where relevant.

Parallel-safe VM ownership:
- Create your own dedicated HobbyOS VM for this game named `plague-inc-evolved` (Proxmox VM name `plague-inc-evolved`; use VMID 1000000+246620, or the next free VMID if it is already occupied) for the duration of this work. Clone the current VM 214 baseline configuration/disk into your own VMID; use a copy-on-write/linked overlay if available to avoid duplicating the 1 TiB disk; give it its own writable ext4 game data volume, unique MAC/IP, and unique guest diag port/URL. Do not start, stop, reconfigure, or share VM 214 or another agent's VM; other Hermes instances are running in parallel.
- Use a software GPU ONLY in your VM: do not attach hardware GPU/hostpci passthrough and do not use NVK/nouveau hardware ICD. Use a virtual display device with Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Snapshot your VM before changes; stop/remove it when finished. Keep the game library on your VM's writable ext4 volume, never on the boot image/FAT16.

Task and constraints:
- Execute this game's plan in `game_plans/246620-plague-inc-evolved.md`, including fixing missing HobbyOS libraries/package-repo entries/kernel Linux compatibility where required. Use parallel subagents for independent local analysis or patches when useful. Keep your VM bootable; do not modify game files, bypass DRM/anti-cheat, commit game assets, or fabricate results. Accept an EULA only where Sarah previously granted permission; decline telemetry/marketing and skip account creation.
- Shared repo coordination: other instances are running in parallel. Only edit your own game's plan/evidence and use `tools/games/progress.py` for board notes; do not edit `games_progress.md` directly or touch another game's files. Do not rewrite `docs/games-report.md` or `evidence/games/acceptance.json`; leave those integrator updates for final aggregation. Avoid changing shared platform source files (kernel/Wine/rootfs/tools) unless necessary; if you must, keep changes minimal, watch for concurrent edits, and record exactly what the integrator needs to merge.
- Run real gate phases on YOUR VM (passing `--vm <your-vmid>` and `--guest-url <your guest diag endpoint>` as needed) into fresh `evidence/games/246620/<UTC>/` directories with serial.log, screenshots, replay.jsonl, manifest.json, e2fsck.txt and verdict.json. Verify with `tools/games/gate.sh` and `tools/games/tests/run_tests.sh`; do not accept a pixel-diff pass if a fatal error dialog is visible—inspect the screenshots.
- Produce an evidence-backed PASS or proven external BLOCKED verdict for this game. Record the exact evidence path, commands/results and any remaining blocker. Never fabricate results.

Status: already full PASS. Treat this run as regression verification/guard; only rerun phases if platform changes could affect it, and preserve the existing PASS evidence path.
```

## 2623190 — The Elder Scrolls IV: Oblivion Remastered

Plan: [`2623190-oblivion-remastered.md`](2623190-oblivion-remastered.md)

```text
/goal Execute the HobbyOS Steam games plan for "The Elder Scrolls IV: Oblivion Remastered" (appid 2623190, plan slug oblivion-remastered) in /home/sarah/Documents/GitHub/HobbyOS.

Read first (in this order): game_plans/2623190-oblivion-remastered.md (this game's plan), game_plans/shared-plan.md, docs/games-report.md, games_progress.md, the latest evidence under evidence/games/2623190/, and the hobbyos-game-compat / hobbyos-rootfs-packaging skills where relevant.

Parallel-safe VM ownership:
- Create your own dedicated HobbyOS VM for this game named `oblivion-remastered` (Proxmox VM name `oblivion-remastered`; use VMID 1000000+2623190, or the next free VMID if it is already occupied) for the duration of this work. Clone the current VM 214 baseline configuration/disk into your own VMID; use a copy-on-write/linked overlay if available to avoid duplicating the 1 TiB disk; give it its own writable ext4 game data volume, unique MAC/IP, and unique guest diag port/URL. Do not start, stop, reconfigure, or share VM 214 or another agent's VM; other Hermes instances are running in parallel.
- Use a software GPU ONLY in your VM: do not attach hardware GPU/hostpci passthrough and do not use NVK/nouveau hardware ICD. Use a virtual display device with Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Snapshot your VM before changes; stop/remove it when finished. Keep the game library on your VM's writable ext4 volume, never on the boot image/FAT16.

Task and constraints:
- Execute this game's plan in `game_plans/2623190-oblivion-remastered.md`, including fixing missing HobbyOS libraries/package-repo entries/kernel Linux compatibility where required. Use parallel subagents for independent local analysis or patches when useful. Keep your VM bootable; do not modify game files, bypass DRM/anti-cheat, commit game assets, or fabricate results. Accept an EULA only where Sarah previously granted permission; decline telemetry/marketing and skip account creation.
- Shared repo coordination: other instances are running in parallel. Only edit your own game's plan/evidence and use `tools/games/progress.py` for board notes; do not edit `games_progress.md` directly or touch another game's files. Do not rewrite `docs/games-report.md` or `evidence/games/acceptance.json`; leave those integrator updates for final aggregation. Avoid changing shared platform source files (kernel/Wine/rootfs/tools) unless necessary; if you must, keep changes minimal, watch for concurrent edits, and record exactly what the integrator needs to merge.
- Run real gate phases on YOUR VM (passing `--vm <your-vmid>` and `--guest-url <your guest diag endpoint>` as needed) into fresh `evidence/games/2623190/<UTC>/` directories with serial.log, screenshots, replay.jsonl, manifest.json, e2fsck.txt and verdict.json. Verify with `tools/games/gate.sh` and `tools/games/tests/run_tests.sh`; do not accept a pixel-diff pass if a fatal error dialog is visible—inspect the screenshots.
- Produce an evidence-backed PASS or proven external BLOCKED verdict for this game. Record the exact evidence path, commands/results and any remaining blocker. Never fabricate results.

Status: PARTIAL. Work the per-game diagnosis/next experiments, pursue shared enablers needed to unblock this title, and produce a real PASS or a proven external BLOCKED verdict.
```

## 275850 — No Man's Sky

Plan: [`275850-no-mans-sky.md`](275850-no-mans-sky.md)

```text
/goal Execute the HobbyOS Steam games plan for "No Man's Sky" (appid 275850, plan slug no-mans-sky) in /home/sarah/Documents/GitHub/HobbyOS.

Read first (in this order): game_plans/275850-no-mans-sky.md (this game's plan), game_plans/shared-plan.md, docs/games-report.md, games_progress.md, the latest evidence under evidence/games/275850/, and the hobbyos-game-compat / hobbyos-rootfs-packaging skills where relevant.

Parallel-safe VM ownership:
- Create your own dedicated HobbyOS VM for this game named `no-mans-sky` (Proxmox VM name `no-mans-sky`; use VMID 1000000+275850, or the next free VMID if it is already occupied) for the duration of this work. Clone the current VM 214 baseline configuration/disk into your own VMID; use a copy-on-write/linked overlay if available to avoid duplicating the 1 TiB disk; give it its own writable ext4 game data volume, unique MAC/IP, and unique guest diag port/URL. Do not start, stop, reconfigure, or share VM 214 or another agent's VM; other Hermes instances are running in parallel.
- Use a software GPU ONLY in your VM: do not attach hardware GPU/hostpci passthrough and do not use NVK/nouveau hardware ICD. Use a virtual display device with Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Snapshot your VM before changes; stop/remove it when finished. Keep the game library on your VM's writable ext4 volume, never on the boot image/FAT16.

Task and constraints:
- Execute this game's plan in `game_plans/275850-no-mans-sky.md`, including fixing missing HobbyOS libraries/package-repo entries/kernel Linux compatibility where required. Use parallel subagents for independent local analysis or patches when useful. Keep your VM bootable; do not modify game files, bypass DRM/anti-cheat, commit game assets, or fabricate results. Accept an EULA only where Sarah previously granted permission; decline telemetry/marketing and skip account creation.
- Shared repo coordination: other instances are running in parallel. Only edit your own game's plan/evidence and use `tools/games/progress.py` for board notes; do not edit `games_progress.md` directly or touch another game's files. Do not rewrite `docs/games-report.md` or `evidence/games/acceptance.json`; leave those integrator updates for final aggregation. Avoid changing shared platform source files (kernel/Wine/rootfs/tools) unless necessary; if you must, keep changes minimal, watch for concurrent edits, and record exactly what the integrator needs to merge.
- Run real gate phases on YOUR VM (passing `--vm <your-vmid>` and `--guest-url <your guest diag endpoint>` as needed) into fresh `evidence/games/275850/<UTC>/` directories with serial.log, screenshots, replay.jsonl, manifest.json, e2fsck.txt and verdict.json. Verify with `tools/games/gate.sh` and `tools/games/tests/run_tests.sh`; do not accept a pixel-diff pass if a fatal error dialog is visible—inspect the screenshots.
- Produce an evidence-backed PASS or proven external BLOCKED verdict for this game. Record the exact evidence path, commands/results and any remaining blocker. Never fabricate results.

Status: PARTIAL. Work the per-game diagnosis/next experiments, pursue shared enablers needed to unblock this title, and produce a real PASS or a proven external BLOCKED verdict.
```

## 294100 — RimWorld

Plan: [`294100-rimworld.md`](294100-rimworld.md)

```text
/goal Execute the HobbyOS Steam games plan for "RimWorld" (appid 294100, plan slug rimworld) in /home/sarah/Documents/GitHub/HobbyOS.

Read first (in this order): game_plans/294100-rimworld.md (this game's plan), game_plans/shared-plan.md, docs/games-report.md, games_progress.md, the latest evidence under evidence/games/294100/, and the hobbyos-game-compat / hobbyos-rootfs-packaging skills where relevant.

Parallel-safe VM ownership:
- Create your own dedicated HobbyOS VM for this game named `rimworld` (Proxmox VM name `rimworld`; use VMID 1000000+294100, or the next free VMID if it is already occupied) for the duration of this work. Clone the current VM 214 baseline configuration/disk into your own VMID; use a copy-on-write/linked overlay if available to avoid duplicating the 1 TiB disk; give it its own writable ext4 game data volume, unique MAC/IP, and unique guest diag port/URL. Do not start, stop, reconfigure, or share VM 214 or another agent's VM; other Hermes instances are running in parallel.
- Use a software GPU ONLY in your VM: do not attach hardware GPU/hostpci passthrough and do not use NVK/nouveau hardware ICD. Use a virtual display device with Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Snapshot your VM before changes; stop/remove it when finished. Keep the game library on your VM's writable ext4 volume, never on the boot image/FAT16.

Task and constraints:
- Execute this game's plan in `game_plans/294100-rimworld.md`, including fixing missing HobbyOS libraries/package-repo entries/kernel Linux compatibility where required. Use parallel subagents for independent local analysis or patches when useful. Keep your VM bootable; do not modify game files, bypass DRM/anti-cheat, commit game assets, or fabricate results. Accept an EULA only where Sarah previously granted permission; decline telemetry/marketing and skip account creation.
- Shared repo coordination: other instances are running in parallel. Only edit your own game's plan/evidence and use `tools/games/progress.py` for board notes; do not edit `games_progress.md` directly or touch another game's files. Do not rewrite `docs/games-report.md` or `evidence/games/acceptance.json`; leave those integrator updates for final aggregation. Avoid changing shared platform source files (kernel/Wine/rootfs/tools) unless necessary; if you must, keep changes minimal, watch for concurrent edits, and record exactly what the integrator needs to merge.
- Run real gate phases on YOUR VM (passing `--vm <your-vmid>` and `--guest-url <your guest diag endpoint>` as needed) into fresh `evidence/games/294100/<UTC>/` directories with serial.log, screenshots, replay.jsonl, manifest.json, e2fsck.txt and verdict.json. Verify with `tools/games/gate.sh` and `tools/games/tests/run_tests.sh`; do not accept a pixel-diff pass if a fatal error dialog is visible—inspect the screenshots.
- Produce an evidence-backed PASS or proven external BLOCKED verdict for this game. Record the exact evidence path, commands/results and any remaining blocker. Never fabricate results.

Status: already full PASS. Treat this run as regression verification/guard; only rerun phases if platform changes could affect it, and preserve the existing PASS evidence path.
```

## 382900 — FINAL FANTASY VI

Plan: [`382900-final-fantasy-vi.md`](382900-final-fantasy-vi.md)

```text
/goal Execute the HobbyOS Steam games plan for "FINAL FANTASY VI" (appid 382900, plan slug final-fantasy-vi) in /home/sarah/Documents/GitHub/HobbyOS.

Read first (in this order): game_plans/382900-final-fantasy-vi.md (this game's plan), game_plans/shared-plan.md, docs/games-report.md, games_progress.md, the latest evidence under evidence/games/382900/, and the hobbyos-game-compat / hobbyos-rootfs-packaging skills where relevant.

Parallel-safe VM ownership:
- Create your own dedicated HobbyOS VM for this game named `final-fantasy-vi` (Proxmox VM name `final-fantasy-vi`; use VMID 1000000+382900, or the next free VMID if it is already occupied) for the duration of this work. Clone the current VM 214 baseline configuration/disk into your own VMID; use a copy-on-write/linked overlay if available to avoid duplicating the 1 TiB disk; give it its own writable ext4 game data volume, unique MAC/IP, and unique guest diag port/URL. Do not start, stop, reconfigure, or share VM 214 or another agent's VM; other Hermes instances are running in parallel.
- Use a software GPU ONLY in your VM: do not attach hardware GPU/hostpci passthrough and do not use NVK/nouveau hardware ICD. Use a virtual display device with Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Snapshot your VM before changes; stop/remove it when finished. Keep the game library on your VM's writable ext4 volume, never on the boot image/FAT16.

Task and constraints:
- Execute this game's plan in `game_plans/382900-final-fantasy-vi.md`, including fixing missing HobbyOS libraries/package-repo entries/kernel Linux compatibility where required. Use parallel subagents for independent local analysis or patches when useful. Keep your VM bootable; do not modify game files, bypass DRM/anti-cheat, commit game assets, or fabricate results. Accept an EULA only where Sarah previously granted permission; decline telemetry/marketing and skip account creation.
- Shared repo coordination: other instances are running in parallel. Only edit your own game's plan/evidence and use `tools/games/progress.py` for board notes; do not edit `games_progress.md` directly or touch another game's files. Do not rewrite `docs/games-report.md` or `evidence/games/acceptance.json`; leave those integrator updates for final aggregation. Avoid changing shared platform source files (kernel/Wine/rootfs/tools) unless necessary; if you must, keep changes minimal, watch for concurrent edits, and record exactly what the integrator needs to merge.
- Run real gate phases on YOUR VM (passing `--vm <your-vmid>` and `--guest-url <your guest diag endpoint>` as needed) into fresh `evidence/games/382900/<UTC>/` directories with serial.log, screenshots, replay.jsonl, manifest.json, e2fsck.txt and verdict.json. Verify with `tools/games/gate.sh` and `tools/games/tests/run_tests.sh`; do not accept a pixel-diff pass if a fatal error dialog is visible—inspect the screenshots.
- Produce an evidence-backed PASS or proven external BLOCKED verdict for this game. Record the exact evidence path, commands/results and any remaining blocker. Never fabricate results.

Status: INCOMPLETE and recorded as a 32-bit PE32 title out of scope by Sarah’s decision. Follow the plan; only build i386 Wine support if scope is reopened, otherwise report out of scope without fabricating evidence.
```

## 386070 — Planetary Annihilation: TITANS

Plan: [`386070-planetary-annihilation-titans.md`](386070-planetary-annihilation-titans.md)

```text
/goal Execute the HobbyOS Steam games plan for "Planetary Annihilation: TITANS" (appid 386070, plan slug planetary-annihilation-titans) in /home/sarah/Documents/GitHub/HobbyOS.

Read first (in this order): game_plans/386070-planetary-annihilation-titans.md (this game's plan), game_plans/shared-plan.md, docs/games-report.md, games_progress.md, the latest evidence under evidence/games/386070/, and the hobbyos-game-compat / hobbyos-rootfs-packaging skills where relevant.

Parallel-safe VM ownership:
- Create your own dedicated HobbyOS VM for this game named `planetary-annihilation-titans` (Proxmox VM name `planetary-annihilation-titans`; use VMID 1000000+386070, or the next free VMID if it is already occupied) for the duration of this work. Clone the current VM 214 baseline configuration/disk into your own VMID; use a copy-on-write/linked overlay if available to avoid duplicating the 1 TiB disk; give it its own writable ext4 game data volume, unique MAC/IP, and unique guest diag port/URL. Do not start, stop, reconfigure, or share VM 214 or another agent's VM; other Hermes instances are running in parallel.
- Use a software GPU ONLY in your VM: do not attach hardware GPU/hostpci passthrough and do not use NVK/nouveau hardware ICD. Use a virtual display device with Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Snapshot your VM before changes; stop/remove it when finished. Keep the game library on your VM's writable ext4 volume, never on the boot image/FAT16.

Task and constraints:
- Execute this game's plan in `game_plans/386070-planetary-annihilation-titans.md`, including fixing missing HobbyOS libraries/package-repo entries/kernel Linux compatibility where required. Use parallel subagents for independent local analysis or patches when useful. Keep your VM bootable; do not modify game files, bypass DRM/anti-cheat, commit game assets, or fabricate results. Accept an EULA only where Sarah previously granted permission; decline telemetry/marketing and skip account creation.
- Shared repo coordination: other instances are running in parallel. Only edit your own game's plan/evidence and use `tools/games/progress.py` for board notes; do not edit `games_progress.md` directly or touch another game's files. Do not rewrite `docs/games-report.md` or `evidence/games/acceptance.json`; leave those integrator updates for final aggregation. Avoid changing shared platform source files (kernel/Wine/rootfs/tools) unless necessary; if you must, keep changes minimal, watch for concurrent edits, and record exactly what the integrator needs to merge.
- Run real gate phases on YOUR VM (passing `--vm <your-vmid>` and `--guest-url <your guest diag endpoint>` as needed) into fresh `evidence/games/386070/<UTC>/` directories with serial.log, screenshots, replay.jsonl, manifest.json, e2fsck.txt and verdict.json. Verify with `tools/games/gate.sh` and `tools/games/tests/run_tests.sh`; do not accept a pixel-diff pass if a fatal error dialog is visible—inspect the screenshots.
- Produce an evidence-backed PASS or proven external BLOCKED verdict for this game. Record the exact evidence path, commands/results and any remaining blocker. Never fabricate results.

Status: PARTIAL. Work the per-game diagnosis/next experiments, pursue shared enablers needed to unblock this title, and produce a real PASS or a proven external BLOCKED verdict.
```

## 403190 — Planetbase

Plan: [`403190-planetbase.md`](403190-planetbase.md)

```text
/goal Execute the HobbyOS Steam games plan for "Planetbase" (appid 403190, plan slug planetbase) in /home/sarah/Documents/GitHub/HobbyOS.

Read first (in this order): game_plans/403190-planetbase.md (this game's plan), game_plans/shared-plan.md, docs/games-report.md, games_progress.md, the latest evidence under evidence/games/403190/, and the hobbyos-game-compat / hobbyos-rootfs-packaging skills where relevant.

Parallel-safe VM ownership:
- Create your own dedicated HobbyOS VM for this game named `planetbase` (Proxmox VM name `planetbase`; use VMID 1000000+403190, or the next free VMID if it is already occupied) for the duration of this work. Clone the current VM 214 baseline configuration/disk into your own VMID; use a copy-on-write/linked overlay if available to avoid duplicating the 1 TiB disk; give it its own writable ext4 game data volume, unique MAC/IP, and unique guest diag port/URL. Do not start, stop, reconfigure, or share VM 214 or another agent's VM; other Hermes instances are running in parallel.
- Use a software GPU ONLY in your VM: do not attach hardware GPU/hostpci passthrough and do not use NVK/nouveau hardware ICD. Use a virtual display device with Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Snapshot your VM before changes; stop/remove it when finished. Keep the game library on your VM's writable ext4 volume, never on the boot image/FAT16.

Task and constraints:
- Execute this game's plan in `game_plans/403190-planetbase.md`, including fixing missing HobbyOS libraries/package-repo entries/kernel Linux compatibility where required. Use parallel subagents for independent local analysis or patches when useful. Keep your VM bootable; do not modify game files, bypass DRM/anti-cheat, commit game assets, or fabricate results. Accept an EULA only where Sarah previously granted permission; decline telemetry/marketing and skip account creation.
- Shared repo coordination: other instances are running in parallel. Only edit your own game's plan/evidence and use `tools/games/progress.py` for board notes; do not edit `games_progress.md` directly or touch another game's files. Do not rewrite `docs/games-report.md` or `evidence/games/acceptance.json`; leave those integrator updates for final aggregation. Avoid changing shared platform source files (kernel/Wine/rootfs/tools) unless necessary; if you must, keep changes minimal, watch for concurrent edits, and record exactly what the integrator needs to merge.
- Run real gate phases on YOUR VM (passing `--vm <your-vmid>` and `--guest-url <your guest diag endpoint>` as needed) into fresh `evidence/games/403190/<UTC>/` directories with serial.log, screenshots, replay.jsonl, manifest.json, e2fsck.txt and verdict.json. Verify with `tools/games/gate.sh` and `tools/games/tests/run_tests.sh`; do not accept a pixel-diff pass if a fatal error dialog is visible—inspect the screenshots.
- Produce an evidence-backed PASS or proven external BLOCKED verdict for this game. Record the exact evidence path, commands/results and any remaining blocker. Never fabricate results.

Status: PARTIAL. Work the per-game diagnosis/next experiments, pursue shared enablers needed to unblock this title, and produce a real PASS or a proven external BLOCKED verdict.
```

## 526870 — Satisfactory

Plan: [`526870-satisfactory.md`](526870-satisfactory.md)

```text
/goal Execute the HobbyOS Steam games plan for "Satisfactory" (appid 526870, plan slug satisfactory) in /home/sarah/Documents/GitHub/HobbyOS.

Read first (in this order): game_plans/526870-satisfactory.md (this game's plan), game_plans/shared-plan.md, docs/games-report.md, games_progress.md, the latest evidence under evidence/games/526870/, and the hobbyos-game-compat / hobbyos-rootfs-packaging skills where relevant.

Parallel-safe VM ownership:
- Create your own dedicated HobbyOS VM for this game named `satisfactory` (Proxmox VM name `satisfactory`; use VMID 1000000+526870, or the next free VMID if it is already occupied) for the duration of this work. Clone the current VM 214 baseline configuration/disk into your own VMID; use a copy-on-write/linked overlay if available to avoid duplicating the 1 TiB disk; give it its own writable ext4 game data volume, unique MAC/IP, and unique guest diag port/URL. Do not start, stop, reconfigure, or share VM 214 or another agent's VM; other Hermes instances are running in parallel.
- Use a software GPU ONLY in your VM: do not attach hardware GPU/hostpci passthrough and do not use NVK/nouveau hardware ICD. Use a virtual display device with Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Snapshot your VM before changes; stop/remove it when finished. Keep the game library on your VM's writable ext4 volume, never on the boot image/FAT16.

Task and constraints:
- Execute this game's plan in `game_plans/526870-satisfactory.md`, including fixing missing HobbyOS libraries/package-repo entries/kernel Linux compatibility where required. Use parallel subagents for independent local analysis or patches when useful. Keep your VM bootable; do not modify game files, bypass DRM/anti-cheat, commit game assets, or fabricate results. Accept an EULA only where Sarah previously granted permission; decline telemetry/marketing and skip account creation.
- Shared repo coordination: other instances are running in parallel. Only edit your own game's plan/evidence and use `tools/games/progress.py` for board notes; do not edit `games_progress.md` directly or touch another game's files. Do not rewrite `docs/games-report.md` or `evidence/games/acceptance.json`; leave those integrator updates for final aggregation. Avoid changing shared platform source files (kernel/Wine/rootfs/tools) unless necessary; if you must, keep changes minimal, watch for concurrent edits, and record exactly what the integrator needs to merge.
- Run real gate phases on YOUR VM (passing `--vm <your-vmid>` and `--guest-url <your guest diag endpoint>` as needed) into fresh `evidence/games/526870/<UTC>/` directories with serial.log, screenshots, replay.jsonl, manifest.json, e2fsck.txt and verdict.json. Verify with `tools/games/gate.sh` and `tools/games/tests/run_tests.sh`; do not accept a pixel-diff pass if a fatal error dialog is visible—inspect the screenshots.
- Produce an evidence-backed PASS or proven external BLOCKED verdict for this game. Record the exact evidence path, commands/results and any remaining blocker. Never fabricate results.

Status: PARTIAL. Work the per-game diagnosis/next experiments, pursue shared enablers needed to unblock this title, and produce a real PASS or a proven external BLOCKED verdict.
```

## 9350 — Supreme Commander

Plan: [`9350-supreme-commander.md`](9350-supreme-commander.md)

```text
/goal Execute the HobbyOS Steam games plan for "Supreme Commander" (appid 9350, plan slug supreme-commander) in /home/sarah/Documents/GitHub/HobbyOS.

Read first (in this order): game_plans/9350-supreme-commander.md (this game's plan), game_plans/shared-plan.md, docs/games-report.md, games_progress.md, the latest evidence under evidence/games/9350/, and the hobbyos-game-compat / hobbyos-rootfs-packaging skills where relevant.

Parallel-safe VM ownership:
- Create your own dedicated HobbyOS VM for this game named `supreme-commander` (Proxmox VM name `supreme-commander`; use VMID 1000000+9350, or the next free VMID if it is already occupied) for the duration of this work. Clone the current VM 214 baseline configuration/disk into your own VMID; use a copy-on-write/linked overlay if available to avoid duplicating the 1 TiB disk; give it its own writable ext4 game data volume, unique MAC/IP, and unique guest diag port/URL. Do not start, stop, reconfigure, or share VM 214 or another agent's VM; other Hermes instances are running in parallel.
- Use a software GPU ONLY in your VM: do not attach hardware GPU/hostpci passthrough and do not use NVK/nouveau hardware ICD. Use a virtual display device with Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Snapshot your VM before changes; stop/remove it when finished. Keep the game library on your VM's writable ext4 volume, never on the boot image/FAT16.

Task and constraints:
- Execute this game's plan in `game_plans/9350-supreme-commander.md`, including fixing missing HobbyOS libraries/package-repo entries/kernel Linux compatibility where required. Use parallel subagents for independent local analysis or patches when useful. Keep your VM bootable; do not modify game files, bypass DRM/anti-cheat, commit game assets, or fabricate results. Accept an EULA only where Sarah previously granted permission; decline telemetry/marketing and skip account creation.
- Shared repo coordination: other instances are running in parallel. Only edit your own game's plan/evidence and use `tools/games/progress.py` for board notes; do not edit `games_progress.md` directly or touch another game's files. Do not rewrite `docs/games-report.md` or `evidence/games/acceptance.json`; leave those integrator updates for final aggregation. Avoid changing shared platform source files (kernel/Wine/rootfs/tools) unless necessary; if you must, keep changes minimal, watch for concurrent edits, and record exactly what the integrator needs to merge.
- Run real gate phases on YOUR VM (passing `--vm <your-vmid>` and `--guest-url <your guest diag endpoint>` as needed) into fresh `evidence/games/9350/<UTC>/` directories with serial.log, screenshots, replay.jsonl, manifest.json, e2fsck.txt and verdict.json. Verify with `tools/games/gate.sh` and `tools/games/tests/run_tests.sh`; do not accept a pixel-diff pass if a fatal error dialog is visible—inspect the screenshots.
- Produce an evidence-backed PASS or proven external BLOCKED verdict for this game. Record the exact evidence path, commands/results and any remaining blocker. Never fabricate results.

Status: INCOMPLETE and recorded as a 32-bit PE32 title out of scope by Sarah’s decision. Follow the plan; only build i386 Wine support if scope is reopened, otherwise report out of scope without fabricating evidence.
```

## 9420 — Supreme Commander: Forged Alliance

Plan: [`9420-supreme-commander-forged-alliance.md`](9420-supreme-commander-forged-alliance.md)

```text
/goal Execute the HobbyOS Steam games plan for "Supreme Commander: Forged Alliance" (appid 9420, plan slug supreme-commander-forged-alliance) in /home/sarah/Documents/GitHub/HobbyOS.

Read first (in this order): game_plans/9420-supreme-commander-forged-alliance.md (this game's plan), game_plans/shared-plan.md, docs/games-report.md, games_progress.md, the latest evidence under evidence/games/9420/, and the hobbyos-game-compat / hobbyos-rootfs-packaging skills where relevant.

Parallel-safe VM ownership:
- Create your own dedicated HobbyOS VM for this game named `supreme-commander-forged-alliance` (Proxmox VM name `supreme-commander-forged-alliance`; use VMID 1000000+9420, or the next free VMID if it is already occupied) for the duration of this work. Clone the current VM 214 baseline configuration/disk into your own VMID; use a copy-on-write/linked overlay if available to avoid duplicating the 1 TiB disk; give it its own writable ext4 game data volume, unique MAC/IP, and unique guest diag port/URL. Do not start, stop, reconfigure, or share VM 214 or another agent's VM; other Hermes instances are running in parallel.
- Use a software GPU ONLY in your VM: do not attach hardware GPU/hostpci passthrough and do not use NVK/nouveau hardware ICD. Use a virtual display device with Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Snapshot your VM before changes; stop/remove it when finished. Keep the game library on your VM's writable ext4 volume, never on the boot image/FAT16.

Task and constraints:
- Execute this game's plan in `game_plans/9420-supreme-commander-forged-alliance.md`, including fixing missing HobbyOS libraries/package-repo entries/kernel Linux compatibility where required. Use parallel subagents for independent local analysis or patches when useful. Keep your VM bootable; do not modify game files, bypass DRM/anti-cheat, commit game assets, or fabricate results. Accept an EULA only where Sarah previously granted permission; decline telemetry/marketing and skip account creation.
- Shared repo coordination: other instances are running in parallel. Only edit your own game's plan/evidence and use `tools/games/progress.py` for board notes; do not edit `games_progress.md` directly or touch another game's files. Do not rewrite `docs/games-report.md` or `evidence/games/acceptance.json`; leave those integrator updates for final aggregation. Avoid changing shared platform source files (kernel/Wine/rootfs/tools) unless necessary; if you must, keep changes minimal, watch for concurrent edits, and record exactly what the integrator needs to merge.
- Run real gate phases on YOUR VM (passing `--vm <your-vmid>` and `--guest-url <your guest diag endpoint>` as needed) into fresh `evidence/games/9420/<UTC>/` directories with serial.log, screenshots, replay.jsonl, manifest.json, e2fsck.txt and verdict.json. Verify with `tools/games/gate.sh` and `tools/games/tests/run_tests.sh`; do not accept a pixel-diff pass if a fatal error dialog is visible—inspect the screenshots.
- Produce an evidence-backed PASS or proven external BLOCKED verdict for this game. Record the exact evidence path, commands/results and any remaining blocker. Never fabricate results.

Status: INCOMPLETE and recorded as a 32-bit PE32 title out of scope by Sarah’s decision. Follow the plan; only build i386 Wine support if scope is reopened, otherwise report out of scope without fabricating evidence.
```

## 945360 — Among Us

Plan: [`945360-among-us.md`](945360-among-us.md)

```text
/goal Execute the HobbyOS Steam games plan for "Among Us" (appid 945360, plan slug among-us) in /home/sarah/Documents/GitHub/HobbyOS.

Read first (in this order): game_plans/945360-among-us.md (this game's plan), game_plans/shared-plan.md, docs/games-report.md, games_progress.md, the latest evidence under evidence/games/945360/, and the hobbyos-game-compat / hobbyos-rootfs-packaging skills where relevant.

Parallel-safe VM ownership:
- Create your own dedicated HobbyOS VM for this game named `among-us` (Proxmox VM name `among-us`; use VMID 1000000+945360, or the next free VMID if it is already occupied) for the duration of this work. Clone the current VM 214 baseline configuration/disk into your own VMID; use a copy-on-write/linked overlay if available to avoid duplicating the 1 TiB disk; give it its own writable ext4 game data volume, unique MAC/IP, and unique guest diag port/URL. Do not start, stop, reconfigure, or share VM 214 or another agent's VM; other Hermes instances are running in parallel.
- Use a software GPU ONLY in your VM: do not attach hardware GPU/hostpci passthrough and do not use NVK/nouveau hardware ICD. Use a virtual display device with Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Snapshot your VM before changes; stop/remove it when finished. Keep the game library on your VM's writable ext4 volume, never on the boot image/FAT16.

Task and constraints:
- Execute this game's plan in `game_plans/945360-among-us.md`, including fixing missing HobbyOS libraries/package-repo entries/kernel Linux compatibility where required. Use parallel subagents for independent local analysis or patches when useful. Keep your VM bootable; do not modify game files, bypass DRM/anti-cheat, commit game assets, or fabricate results. Accept an EULA only where Sarah previously granted permission; decline telemetry/marketing and skip account creation.
- Shared repo coordination: other instances are running in parallel. Only edit your own game's plan/evidence and use `tools/games/progress.py` for board notes; do not edit `games_progress.md` directly or touch another game's files. Do not rewrite `docs/games-report.md` or `evidence/games/acceptance.json`; leave those integrator updates for final aggregation. Avoid changing shared platform source files (kernel/Wine/rootfs/tools) unless necessary; if you must, keep changes minimal, watch for concurrent edits, and record exactly what the integrator needs to merge.
- Run real gate phases on YOUR VM (passing `--vm <your-vmid>` and `--guest-url <your guest diag endpoint>` as needed) into fresh `evidence/games/945360/<UTC>/` directories with serial.log, screenshots, replay.jsonl, manifest.json, e2fsck.txt and verdict.json. Verify with `tools/games/gate.sh` and `tools/games/tests/run_tests.sh`; do not accept a pixel-diff pass if a fatal error dialog is visible—inspect the screenshots.
- Produce an evidence-backed PASS or proven external BLOCKED verdict for this game. Record the exact evidence path, commands/results and any remaining blocker. Never fabricate results.

Status: already full PASS. Treat this run as regression verification/guard; only rerun phases if platform changes could affect it, and preserve the existing PASS evidence path.
```

## 2899050 — Desert Stalker

Plan: [`2899050-desert-stalker.md`](2899050-desert-stalker.md)

```text
/goal Execute the HobbyOS Steam games plan for "Desert Stalker" (appid 2899050, plan slug desert-stalker) in /home/sarah/Documents/GitHub/HobbyOS.

Read first (in this order): game_plans/2899050-desert-stalker.md (this game's plan), game_plans/shared-plan.md, docs/games-report.md, games_progress.md, the latest evidence under evidence/games/2899050/, and the hobbyos-game-compat / hobbyos-rootfs-packaging skills where relevant.

Parallel-safe VM ownership:
- Create your own dedicated HobbyOS VM for this game named `desert-stalker` (Proxmox VM name `desert-stalker`; use VMID 1000000+2899050, or the next free VMID if it is already occupied) for the duration of this work. Clone the current VM 214 baseline configuration/disk into your own VMID; use a copy-on-write/linked overlay if available to avoid duplicating the 1 TiB disk; give it its own writable ext4 game data volume, unique MAC/IP, and unique guest diag port/URL. Do not start, stop, reconfigure, or share VM 214 or another agent's VM; other Hermes instances are running in parallel.
- Use a software GPU ONLY in your VM: do not attach hardware GPU/hostpci passthrough and do not use NVK/nouveau hardware ICD. Use a virtual display device with Mesa software rendering: `LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (lavapipe).
- Snapshot your VM before changes; stop/remove it when finished. Keep the game library on your VM's writable ext4 volume, never on the boot image/FAT16.

Task and constraints:
- Execute this game's plan in `game_plans/2899050-desert-stalker.md`, including fixing missing HobbyOS libraries/package-repo entries/kernel Linux compatibility where required. Use parallel subagents for independent local analysis or patches when useful. Keep your VM bootable; do not modify game files, bypass DRM/anti-cheat, commit game assets, or fabricate results. Accept an EULA only where Sarah previously granted permission; decline telemetry/marketing and skip account creation.
- Shared repo coordination: other instances are running in parallel. Only edit your own game's plan/evidence and use `tools/games/progress.py` for board notes; do not edit `games_progress.md` directly or touch another game's files. Do not rewrite `docs/games-report.md` or `evidence/games/acceptance.json`; leave those integrator updates for final aggregation. Avoid changing shared platform source files (kernel/Wine/rootfs/tools) unless necessary; if you must, keep changes minimal, watch for concurrent edits, and record exactly what the integrator needs to merge.
- Run real gate phases on YOUR VM (passing `--vm <your-vmid>` and `--guest-url <your guest diag endpoint>` as needed) into fresh `evidence/games/2899050/<UTC>/` directories with serial.log, screenshots, replay.jsonl, manifest.json, e2fsck.txt and verdict.json. Verify with `tools/games/gate.sh` and `tools/games/tests/run_tests.sh`; do not accept a pixel-diff pass if a fatal error dialog is visible—inspect the screenshots.
- Produce an evidence-backed PASS or proven external BLOCKED verdict for this game. Record the exact evidence path, commands/results and any remaining blocker. Never fabricate results.

Status: already full PASS. Treat this run as regression verification/guard; only rerun phases if platform changes could affect it, and preserve the existing PASS evidence path.
```
