# HobbyOS Steam Games — Harness & Evidence Schema

**Interfaces:** `games_plan.md` §7.3 (F1 inventory, F2 evidence bundle, F3 gate CLI,
F7 progress board).  **Status:** v1 (2026-12-19).  All scripts live in
`tools/games/`; game assets never enter git.

---

## 1. Commands (F3, frozen CLI)

```bash
# Per-game gate (install → launch → play → save)
bash tools/games/gate.sh --appid <id> --phase install --evidence evidence/games/<id>/<UTC>
bash tools/games/gate.sh --appid <id> --phase launch  --evidence evidence/games/<id>/<UTC>
bash tools/games/gate.sh --appid <id> --phase play    --evidence evidence/games/<id>/<UTC>
bash tools/games/gate.sh --appid <id> --phase save    --evidence evidence/games/<id>/<UTC>

# Whole matrix
bash tools/games/gate_all.sh --nas /mnt/fast/games --out evidence/games/acceptance.json
```

Frozen options: `--appid`, `--phase install|launch|play|save`, `--evidence <dir>`,
`--vm <id>` (default `214`), `--clone <dir>` (see §7).

Extra harness options (all optional):

| Option | Meaning |
|---|---|
| `--nas <path>` | Steam library source (default `/mnt/fast/games`) |
| `--inventory <path>` | F1 inventory JSON (default `evidence/games/inventory.json`) |
| `--direct <cmd>` | launch directly in the guest instead of via Steam (implies `--method direct`) |
| `--method steam\|steam-ui\|direct` | launch strategy (default `steam` = guest `/usr/bin/steam -applaunch <appid>`) |
| `--launch-timeout <s>` | wait for changed non-black frame + game process (default 180) |
| `--play-seconds <n>` | play duration; **default 300**; values `< 300` are recorded as `short_play` smoke runs and **cannot PASS** (exit non-zero) |
| `--input-script <json>` | JSON list of play input actions (see §4) |
| `--save-path <path>` | extra guest save path (`:` separated) for the save locator |
| `--reboot-timeout <s>` | VM reboot wait (default 300) |
| `--skip-install-check` | launch without requiring `phases.install.status == PASS` |
| `--replace` | install_game may remove an existing target with different content |
| `--force` | override inventory/source mismatches in install_game (recorded as warnings) |
| `--timeout <s>` | install timeout (default 7200) |
| `--port <n>` | stage_server port (default 0 = ephemeral) |
| `--ws-ip <ip>` | workstation IP the guest fetches from (default autodetect) |
| `--c2-host <host>` | Proxmox host SSH target (default `root@c2.localdomain`) |
| `--guest-url <url>` | guest diag service (default `http://192.168.0.160:9999`) |

**Exit codes:** `0` only when the requested phase produced real evidence and passed
(phase status `PASS`). `1` when the phase failed or could not be measured (the reason is
in `verdict.json`); `2` usage error. `gate.sh` never fabricates a pass when a capability
is missing: serial capture unavailable, no save artifacts, `e2fsck != 0`, a black screen,
no changed window, or `< 300 s` play all fail the phase.

**Phase prerequisites:**
`install` standalone; `launch` requires `install == PASS` (unless `--skip-install-check`);
`play` requires `install` + `launch` PASS and a live game process; `save` requires
`install` + `launch` + `play` PASS.  Each phase updates `verdict.json`; `verdict` becomes
`PASS` only when all four phases are `PASS`.

---

## 2. Evidence bundle layout (F2, frozen)

```
evidence/games/<appid>/<YYYY-MM-DDTHHMMSSZ>/
  verdict.json       # schema below; appid, title, track, git rev, VM, verdict, phases, blockers
  serial.log         # raw VM serial bytes captured via /var/run/qemu-server/<vm>.serial0
  commands.log       # exact commands, env, timings, rc (one line per command/event)
  replay.jsonl       # QMP input events + timestamps (one JSON object per line)
  manifest.json      # inventory match + sha256 of manifests/launch binaries; install checks
  screenshots.md     # each PNG: phase, time, size, sha256, luma/non-black, frame diff, OCR, description
  00_launch.png ...  # QMP screenshots (PNG); fixed names where required
  e2fsck.txt         # host e2fsck -fn transcript + "exit_code: <n>" after save
  audio.txt          # measured audio probe + "disposition: ..." line
  perf.json          # measured launch→first frame s, RSS, threads, fps if measurable (null otherwise)
  install.log        # optional extra: guest installer log tail
  launch-guest.log   # optional extra: guest launch log tail
  save-pre.json      # optional extra: save/prefix locator snapshot before reboot
  save-post.json     # optional extra: locator snapshot after reboot+relaunch
```

Lanes may add files but must not rename/remove the required ones.  `gate_all.sh`
requires every file above except the optional extras for a `PASS` row.

### 2.1 `verdict.json` (`hobbyos-games-verdict-v1`)

```jsonc
{
  "schema": "hobbyos-games-verdict-v1",
  "appid": 1169040,
  "title": "Necesse",
  "track": "native",                    // "native" | "windows"
  "git_rev": "<repo HEAD>",
  "vm": "214",
  "clone_dir": null,                    // or --clone dir
  "created_at": "...Z", "updated_at": "...Z",
  "verdict": "PASS",                    // PASS | PARTIAL | BLOCKED (external) | INCOMPLETE
  "phases": {
    "install": {"status": "PASS", "detail": "...", "checks": {...}, "guest_assertions": {...},
                "started_at": null, "finished_at": "...Z", "duration_s": 1.2},
    "launch":  {"status": "PASS", "detail": "...", "checks": {...}, "launch_window": {...}},
    "play":    {"status": "PASS", "detail": "...", "checks": {...}},
    "save":    {"status": "PASS", "detail": "...", "checks": {...}}
  },
  "blockers": [],                       // see §2.3 for BLOCKED (external)
  "audio": {"disposition": "SILENT (...)", "measured_at": "...Z"}
}
```

Phase `status` values: `NOT_RUN`, `PASS`, `FAIL`.  `verdict` recomputation:
all four phases `PASS` → `PASS`; otherwise any valid external blocker → `BLOCKED (external)`;
otherwise any phase `PASS`/`FAIL` → `PARTIAL`; otherwise `INCOMPLETE`.

Key `checks` fields used by `gate_all.sh` validation of a `PASS`:

* **install:** `manifest_source_sha256_match`, `acf_exists`, `acf_stateflags_installed`
  (`StateFlags == "4"`), `acf_buildid_match`, `acf_sizeondisk_match`,
  `libraryfolders_has_appid`, `content_matches_source`, `launch_exes_sha256_match`,
  `owner_target_hobby`, `owner_acf_hobby`.
* **launch:** `screenshot_nonblack == true`, `window_changed == true`, `process_alive == true`,
  `serial_clean == true`, `serial_capture.connected == true`, `method`, `pids`, `ocr_text`.
* **play:** `duration_actual_s >= 300`, `short_play == false`, `process_alive_end == true`,
  `two_distinct_screenshots == true` (frame diff), `serial_clean == true`,
  `input_actions_sent`, `screenshots` list.
* **save:** `save_persistence.all_present == true`, `e2fsck.rc == 0` and `e2fsck.ok == true`,
  `relaunch_screenshot_nonblack == true`, `relaunch_process_alive == true`,
  `content_intact == true`, `serial_clean == true`, `reboot.method`.

### 2.2 `manifest.json` (`hobbyos-games-manifest-v1`)

Written by `install_game.py`, augmented by `phase-install`:

```jsonc
{
  "schema": "hobbyos-games-manifest-v1",
  "appid": 1169040, "name": "Necesse", "track": "native",
  "installdir": "Necesse", "buildid": "27112537", "size_bytes": 540696815,
  "stateflags": {"source": "6", "staged": "4"},
  "manifest_source_sha256": "<NAS appmanifest sha256>",
  "manifest_staged_sha256": "<sha256 of the staged ACF (StateFlags=4)>",
  "inventory_manifest_sha256": "<from inventory.json>",
  "manifest_matches_inventory": true,
  "acf_stateflags_rewritten": true,
  "exes": [{"path": "jre/bin/java", "sha256": "...", "expected_sha256": "...", "match": true, ...}],
  "content": {"source_files": 335, "source_bytes": 540696815,
              "source_digest": "<sha256 of sorted F/L path+size lines>",
              "size_matches_inventory": true},
  "guest": {"target": ".../common/Necesse", "acf": ".../appmanifest_1169040.acf", ...},
  "guest_result": {...}, "checks": {"phase_install": {...}},
  "evidence_files": {"commands.log": "<sha256>", "...": "..."}
}
```

`source_digest` scheme (same in `stage_server.tree_digest`, guest installer/assert,
and save locator): lines `F\t<rel>\t<size>` for regular files and
`L\t<rel>\t<target>` for symlinks, sorted, newline-terminated, SHA-256.
Game files are never modified; the only manifest change is `StateFlags → 4` when the
source manifest is 6 or 38 and every file was copied.

### 2.3 `BLOCKED (external)`

Only a proven external blocker (e.g. kernel anti-cheat refusal, online service refusal)
may use this verdict.  It requires `blockers` entries:

```json
{
  "type": "external",
  "reason": "EasyAntiCheat refuses the kernel/compat environment (exact message ...)",
  "evidence": "blocker-eac.txt",          // file in the evidence dir (non-empty)
  "retest_trigger": "EAC ships a Linux-native or Wine-supported build",
  "recorded_at": "...Z",
  "summary": "..."
}
```

Record the raw evidence file in the bundle (screenshot/log/transcript).  `gate_all.sh`
rejects `BLOCKED (external)` without a reason, evidence file, and retest trigger.
Use: `python3 tools/games/run_game.py block-external --appid <id> --evidence <dir>
--reason ... --evidence-file blocker-eac.txt --retest-trigger ...`
(a HobbyOS gap is never a valid external blocker — keep it `PARTIAL`/tracked task).

### 2.4 Other files

* **`commands.log`** — one line per command/event:
  `[<UTC>] rc=<n> dur=<s>s cmd=<shell-quoted argv> env={<json>} note=<...>`.
* **`replay.jsonl`** — `{ts, epoch, phase, action, ...}`; actions:
  `click` (`x`,`y`), `move`, `key` (`keys` list of qcodes), `type` (`text`), `drag`,
  `launch` (`method`,`appid`,`direct_cmd`), `input_error`/`screenshot_error`.
  Play input default schedule (relative seconds): click center (2 s), `ret` (5 s),
  `spc` (10 s), `down` (18 s), `ret` (22 s), `right` (32 s), `ret` (40 s), then a
  30 s cycle of `ret`/click/`down`/`ret`/`spc`.  `--input-script` overrides with a JSON
  list of actions, each `{"at": <seconds>, "type": "click|key|type|move|drag", ...}`.
* **`screenshots.md`** — sections per PNG with `not_black`, `mean_luma`,
  `nonblack_fraction`, `sha256`, `frame_diff`, `ocr_text`, and `visual_description`.
  The harness records objective metrics + OCR automatically; **an agent must open and
  describe each claimed frame before final sign-off** (update `visual_description`).
  Naming: `00_launch.png` (launch primary), `10_play_start.png`,
  `11_play_after_input.png`, `12_play_mid.png`, `13_play_end.png`,
  `19_save_reboot_desktop.png`, `20_save_relaunch.png`, `21_save_after_fsck.png`.
  Launch/relaunch pass requires: non-black (sampled mean luma ≥ 2 or non-black pixel
  fraction ≥ 0.5 %) **and** frame changed vs the pre-launch frame (`changed_fraction > 1 %`
  or `mean_abs_diff > 1.0`, sampled every 4th pixel) **and** a matching game process in
  the guest `/proc`.  Play "distinct" threshold: `changed_fraction > 0.2 %` or
  `mean_abs_diff > 0.4`.
* **`perf.json`** (`hobbyos-games-perf-v1`) — `launch_to_first_frame_s`,
  `launch_method`, `rss_kb_at_launch`, `threads_at_launch`, `first_frame_stats`,
  nested `play` (`duration_s`, `rss_kb_max`, `threads_max`, `max_changed_fraction`,
  `alive_samples`, `dead_samples`) and `save` (`reboot_total_s`, `e2fsck_rc`,
  `relaunch_to_first_frame_s`).  `fps` is `null` when the game exposes no counter;
  values must come from the run.
* **`audio.txt`** (`hobbyos-games-audio-v1`) — `disposition:` line from a measured
  guest probe (`pulseaudio` process, `pactl info/sinks/sink-inputs`, `/dev/snd`,
  `/var/log/hobbyos-pulse.log` tail, ALSA bridge log tail).  Example dispositions:
  `PULSE_STREAM_PRESENT (...)`, `SILENT (PulseAudio running with null sink only; QEMU
  audiodev none)`, `NO_PULSEAUDIO_PROCESS`, `UNMEASURED (...)`.
* **`e2fsck.txt`** — host transcript: VM stop, sparse copy of the disk on `c2`,
  `losetup -r -P`, `e2fsck -fn <lopp2>`, exit code, VM restart + ping/Steam status.
  Contains `exit_code: <n>` and the raw `e2fsck` output; PASS requires exit code 0.
* **`serial.log`** — raw serial bytes captured on `c2` from
  `/var/run/qemu-server/<vm>.serial0` (reconnecting helper; raw data only, capture
  metadata goes to `commands.log`).  Fault scan regex:
  `PANIC|FATAL|#PF|#GP|#UD|\[KERNEL\].*fault` — must have zero matches for PASS.
  If serial capture cannot connect, the phase fails rather than silently skipping.

---

## 3. Install pipeline (`install_game.py` / `stage_server.py`)

* `stage_server.py --root <nas> --port <p>` (read-only): `/health`, `/tar?rel=common/<dir>`
  (PAX tar stream, members prefixed with `rel/`), `/file?rel=steamapps/appmanifest_<id>.acf`,
  `/stat?rel=...`.  Path traversal is rejected.
* `install_game.py --appid <id> --nas <path> [--inventory ...] [--evidence <dir>]
  [--dry-run] [--replace] [--force]`:
  1. verifies NAS manifest sha256 and launch-binary sha256 against inventory (no game
     files touched);
  2. stages `common/<installdir>` with `curl | tar -xf - -C steamapps` and the ACF with
     `curl`; verifies the staged ACF sha256 before placing it;
  3. sets `StateFlags=4` only when source is 6/38 (keeps `buildid`/`SizeOnDisk`),
     updates `libraryfolders.vdf` to list the appid under the Steam root library;
  4. `sudo -n chown -R hobby:hobby` target + ACF inside the guest;
  5. verifies tree digest/count/bytes, launch exe hashes, ACF fields, ownership; writes
     `manifest.json` + `install.log`; exits 0 only on full pass.
* `--dry-run` performs steps 1–2 source checks and emits the planned manifest JSON
  without touching the guest.

---

## 4. Playback and save/reboot specifics

* **play** requires the game process alive at start; sends the scripted QMP input
  schedule, captures at least 4 screenshots (start/after-input/mid/end), checks the game
  process every 8 s, checks frames are not all identical, captures serial throughout.
  PASS requires ≥ 300 s alive, ≥ 2 distinct screenshots, serial clean, process alive at end.
* **save** locates save/prefix artifacts (Steam `userdata/<steamid>/<appid>`,
  `compatdata/<appid>`, title/installdir-matching dirs in `$HOME`, `.config`,
  `.local/share`, `.renpy`, save-like subdirs in the game dir, recent save-like dirs;
  `--save-path` adds explicit paths), snapshots digests (`save-pre.json`), reboots the
  VM (`guest sudo -n reboot`; falls back to `qm reset` because HobbyOS has no ACPI
  daemon), runs host `e2fsck -fn` on a sparse disk copy (`e2fsck.txt`), waits for the
  desktop/Steam, relaunches, captures `20_save_relaunch.png`, snapshots saves again
  (`save-post.json`), verifies pre paths still exist and the installed game content/ACF
  is unchanged, scans serial, and PASSes only when all checks hold.

---

## 5. `gate_all.sh`

Reads `inventory.json` (30 manifests = 24 games + 6 tools; NAS manifest hashes verified),
selects the newest timestamped `evidence/games/<appid>/<UTC>/verdict.json` per game,
validates the F2 bundle and phase checks, writes:

* `acceptance.json` (`hobbyos-games-acceptance-v1`): `{schema, generated_at, nas_root,
  evidence_root, inventory_path, inventory_counts, nas_check, counts{total,pass,
  blocked_external,partial,incomplete,invalid,accepted}, ok, rows[]}`; each row has
  `appid,title,track,evidence,install,launch,visible,interactive,save,audio,perf,verdict,
  issues,notes`.
* `acceptance.md` next to `--out`: the 24-row markdown matrix with exact evidence paths.

Exit 0 only when `counts.pass + counts.blocked_external == 24` and NAS/inventory
verification passed; a `PASS` or `BLOCKED (external)` claim that fails bundle validation
is counted `INVALID` and forces exit 1.

---

## 6. `progress.py` (F7)

Locked read-modify-write on `games_progress.md` using `<board>.lock`
(`games_progress.lock`); appends to §5 Event Log.
Commands: `claim|start|update|phase|block|done|note|event|show|list` with
`--id`, `--owner`, `--board`, `--force`, `--evidence`, `--note`, `--notes`,
`--verdict`, `--name/--status` (phase), `--text` (note/event).
Owner guard: editing a row owned by another agent fails unless `--force`.
Event lines: `CLAIM <UTC> <id> <owner>`, `START ...`, `UPDATE ...`, `PHASE ...`,
`BLOCK ...`, `DONE ...`, `NOTE ...`, `EVENT <UTC> <owner> <text>`.

---

## 7. `--clone <dir>`

`--clone <dir>` targets a VM clone instead of VM 214.  The directory must contain a
`clone.json` descriptor:

```json
{
  "vm": "314",
  "c2_host": "root@c2.localdomain",
  "guest_url": "http://192.168.0.161:9999",
  "qmp_socket": "/var/run/qemu-server/314.qmp",
  "serial_socket": "/var/run/qemu-server/314.serial0",
  "disk_path": "/mnt/pve/c2flash/images/314/hobbyos-512g.raw"
}
```

Missing keys fall back to VM 214 defaults; the clone dir is recorded in
`verdict.json` (`clone_dir`).  A missing dir or missing `clone.json` is a hard error.

---

## 8. Invariants

1. Real evidence only: every number, hash, screenshot, serial byte and e2fsck code is
   measured in the run; missing capabilities fail the phase with a reason.
2. No game file is modified; no game assets in git (`tools/cp/check-no-game-files.sh`).
3. VM 214 remains usable: save/fsck stop/start restarts the VM and waits for diag HTTP
   `/ping` + Steam before returning.
4. Never use `ps … | head`-style pipelines in the guest: HobbyOS's Linux-ABI shell can
   wedge on early-closing pipes; the harness scans `/proc` with Python instead.
5. Guest diagnostic `/run` commands are base64-embedded scripts and long operations run
   via `nohup` background jobs with `/tmp/hgos-*.{log,rc,done}` markers, because `/run`
   kills commands at `t=<seconds>` and rejects non-UTF-8 stdout.
