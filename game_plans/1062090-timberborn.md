# 1062090 — Timberborn

## Dedicated VM and software GPU policy

- **Dedicated HobbyOS VM:** dedicated VMID **2062090** named `timberborn` (Proxmox config `args` has root disk, writable ext4 game volume and virtio tablet/sound); VM 214 and other agents' VMs were not used. Snapshot/baseline existed before changes.
- **Software GPU only:** no GPU passthrough; Wine 11 (`/CP/WINE`) + DXVK in the Wine prefix + Mesa llvmpipe/lavapipe (`LIBGL_ALWAYS_SOFTWARE=1`, `GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=llvmpipe`, `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json`). No NVK/nouveau hardware ICD was used.
- Keep the game library on the dedicated VM's writable ext4 data volume; evidence is under `evidence/games/1062090/20261222T0637Z/`.

- **Verdict:** PASS
- **Track:** windows
- **Evidence:** [`evidence/games/1062090/20261222T0637Z`](../evidence/games/1062090/20261222T0637Z)
- **Phases:** install=PASS (16 checks), launch=PASS (17.03s, serial clean), play=PASS (302.0s, 4 screenshots / 6 distinct pairs / 18 inputs), save=PASS (qm-reset + e2fsck rc=0 + relaunch 70.51s; 1 save path persisted), audio=NO_PULSEAUDIO_PROCESS, perf=PASS (17.03s launch; 302s play, max RSS ~4.84 GB, 107 threads)

## Phase status

| Phase | Status |
|---|---|
| install | PASS |
| launch | PASS |
| visible/play | PASS |
| interactive | PASS |
| save | PASS |
| audio | NO_PULSEAUDIO_PROCESS (no PulseAudio daemon on HobbyOS; not blocking) |
| perf | PASS (launch 17.03s; play 302.0s) |

## Evidence and commands

Evidence bundle: `evidence/games/1062090/20261222T0637Z` (verdict PASS; install.log, manifest.json, serial.log, replay.jsonl, screenshots 00_launch.png / 10_play_start.png / 11_play_after_input.png / 12_play_mid.png / 13_play_end.png / 19_save_reboot_desktop.png / 20_save_relaunch.png, e2fsck.txt, save-pre.json, save-post.json, perf.json).

All four gate phases were run against VM 2062090 and `http://192.168.0.142:9999` with `HOBBIOS_SHOT_MODE=guest` (guest X11 XGetImage capture; the QEMU screendump sometimes lags the guest X server):

```bash
HOBBIOS_SHOT_MODE=guest bash tools/games/gate.sh --appid 1062090 --phase install \
  --evidence evidence/games/1062090/20261222T0637Z --vm 2062090 \
  --guest-url http://192.168.0.142:9999 --nas <local NAS mirror> \
  --inventory <local inventory.json> --ws-ip 192.168.0.251 --c2-host root@c2.localdomain
# launch + save used --direct /home/hobby/.local/bin/run-tb-gate.sh --launch-timeout 180
# play used --input-script <play_tb.json> --play-seconds 300
# save used --save-path '/home/hobby/.wine-au2/drive_c/users/hobby/Documents/Timberborn' --reboot-timeout 300
```

- **install PASS**: 16 checks (`install.log`); canonical Steam library + `appmanifest_1062090.acf` verified; original `/EXT/Timberborn` stayed byte-identical to the canonical game tree.
- **launch PASS**: first frame 17.03s, serial capture connected, 0 serial faults; screen is the clean Timberborn main menu (mean_luma 65.524).
- **play PASS**: 302.0s alive (38 liveness samples, 0 dead), 4 screenshots, 6 distinct pairs, 18 inputs, max changed fraction 0.99296. Input drove: main menu → New game → Folktails → Lakes → Normal → loading → settlement name `gate` → Start! → active gameplay HUD (mid/end screenshots show the world, HUD, beaver colony and building toolbar; inspected visually, no fatal dialog). A real game save was created via the in-game Escape → Save game menu: `/home/hobby/.wine-au2/drive_c/users/hobby/Documents/Timberborn/Saves/gate/2026-12-22 06h53m, Day 1-1.autosave.timber` (519,177 bytes), plus `PlayerData/player.data`.
- **save PASS**: reboot (qm-reset), `e2fsck -fn` on root partition p2 via read-only qemu-nbd: rc=0; relaunch first frame 70.51s; `save_persistence.all_present=true`, digest unchanged (`396a9ef8974a51da6367a1c6bb6b40190b6a59b9045c932aab7f0342489acc59`); installed game content/acf intact; serial clean. Earlier failed e2fsck attempts exposed host-side issues (losetup cannot open qcow2; qemu-img full-disk conversion of the 1 TiB sparse/backed qcow2 is impractical) and pre-existing root-filesystem metadata errors, which were fixed on our VM with `e2fsck -fy` over qemu-nbd before the passing save run.

## Diagnosis

- **Rendering was never actually RGB-static.** The apparent corrupted/noisy frames were caused by a bug in `tools/games/run_game.py` `ppm_to_png`: it wrote PNG filter type 0 (None) but encoded per-byte differences against the previous row (Sub-style delta). Decoding the same PPM directly with PIL gave clean, readable 1920x1080 frames (e.g. 608k natural colors vs 145k pure-RGB values through the buggy PNG encoder). Fixed `ppm_to_png` to emit raw rows for filter 0; generated PNGs now match PIL/PPM exactly, and vision inspection of all final screenshots is clean.
- **Input:** Unity 6 uses the Windows pointer API that Wine 11.0 stubs (`EnableMouseInPointer`); the FurkanDGN `unity6-wine-pointer-fix` `version.dll` shim loaded via `WINEDLLOVERRIDES="...;version=n,b"` next to the game restores mouse clicks. It was installed in a symlink farm `/EXT/tbrun-game` (symlinks to `/EXT/Timberborn/*` plus `version.dll`) so original game files were not modified. HobbyOS/IceWM does not reliably give keyboard focus on click; the launcher sets `XSetInputFocus` to the Timberborn window, which makes settlement-name typing work. XTest Escape opens the pause menu (QMP `esc` did not); mouse click activates New game/Next/Start/Save game.
- **Startup flow:** `PlayerData/player.data` has `AnalyticsConsent_IsConsentGiven: "False"` (telemetry declined), language `enUS`, and registry has `DisableIntro=1`; the language dialog is confirmed with OK (no EULA accepted, no account created, no telemetry enabled). The game reaches the main menu in ~17s without the emulated Wine virtual desktop.
- **Steam:** Player.log still logs `Couldn't connect to the Steam client. Is it running and do you have the game in your library?`; game is playable/saveable offline (Steam not required for this title's new-game/save path).
- **Remaining platform note (E2):** Wine 11 tarball still lacks built-in `winegstreamer`/GStreamer Media Foundation support; this run used the guest runtime additions (`winegstreamer`/`libgstlibav` + `gstreamer1.0-tools`) and `DisableIntro`/PlayerData so the menu/gameplay path does not depend on intro MP4 decode. The intro MP4 decode error (`0xc00d36c4` / unsupported bytestream) is not fixed in the shared Wine build and should be addressed by E2 rebuild/repack for the integrator.

### Shared tooling changes to merge (in `tools/games/run_game.py`)

1. `ppm_to_png`: write raw scanlines with PNG filter byte 0 (fixes corrupted evidence PNGs/screenshots/OCR across games).
2. `host_e2fsck`: for qcow2 disks use a read-only `qemu-nbd` mapping and `e2fsck -fn /dev/nbdXp2` (instead of losetup on a qcow2 path / full raw conversion), picking a free /dev/nbdN and disconnecting afterwards. Needed for our dedicated VM's qcow2 root disk.
3. Optional `HOBBIOS_SHOT_MODE=guest` XGetImage screenshot path (Platform.guest_shot) to avoid stale QEMU VGA screendumps; default behavior unchanged.

`bash tools/games/tests/run_tests.sh` passes (29 tests OK).

### Enablers

- E2 (winegstreamer rebuild/rootfs packaging) remains desirable for intro video but did not block this PASS; E7 input/Steam note handled with the version.dll pointer shim + X focus.
