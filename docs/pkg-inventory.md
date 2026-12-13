# HobbyOS optional application & library inventory

Status: **v1, measured** (2026-12-12). Lane `pkg/pkg-inventory`, branch `pkg/pkg-inventory`,
base `origin/main` = `ae45e484`. Companion machine-readable file: `tools/pkg/inventory.json`.

This document answers one question for the packaging work: **what optional program or library
exists in the tree, what does it need, and where does the runtime expect it to be installed.**
It is deliberately exhaustive rather than curated — the v0.1 package set in
`docs/pkg-repo-plan.md` §7 is a subset of what is listed here.

---

## 1. Method, and what counts as optional

**The rule** (from the plan, `docs/pkg-repo-plan.md:221-223`): *a package exists iff the binary
is not required to boot to a shell/desktop.* Applied literally, and cross-checked against the
kernel: `src/kernel/main.c:687` spawns `SH.BIN` and `:1343,1353` spawn `DESKTOP.BIN`; on a
framebuffer desktop the shell is itself spawned by `CONSOLE.BIN` (`src/user/console.c:8,38`), the
only terminal surface there is — the kernel's serial console is the fallback. Those three are
core and are **not** packaged. Everything else in the tree is optional.

**Evidence discipline.** Every row cites its source. Four classes of evidence are used, and they
are not mixed:

| Class | What it proves | Where it comes from |
|---|---|---|
| Makefile declaration | a binary exists, how it is built, what its source is | `NAME_BIN = $(OBJ_DIR)/x.bin` and the rule that produces it |
| Staging line | the exact on-image path the runtime opens | `$(call STG_PUT,$(NAME_BIN),/DEST)` in the `disk.img:` recipe, or a stage script |
| Measured artefact | size, ELF class, `DT_NEEDED`, `PT_INTERP` | `stat` / `llvm-readelf` on `obj/**`, `third_party/**/build/**` |
| Documented fact | sizes and dependency sets of payloads that are **not in the tree** | a cited `docs/*.md` line or a stage script's own comment |

**Unbuilt is a first-class answer.** If a binary is not built in this tree, its size is reported as
`unbuilt` (or `—`) and never estimated. Rows whose size is a partial sum say so in their notes with a
`[size is partial: N of M files measured]` prefix.

### 1.1 Provenance of the measured numbers

`origin/main` is a source tree: it has no `obj/`. All sizes and ELF facts below were measured on the
local build tree `/Users/sarah/Documents/GitHub/HobbyOS` — an **`ARCH=arm`** build dated
2026-12-12 12:10 (`obj/arm/`, 905 entries) plus the X11 stack under `third_party/x11/build/arm`.
That build tree is local `main` = `27efb335`, which is **two commits ahead** of this lane's base:
`1985322e compat: run the real Steam installer (steamrt64)` and `27efb335 steam: record the
clone(CLONE_FILES) refusal`. Both touch only `docs/steam.md` and `tools/steam/`, i.e. nothing that
any packaged binary is built from. The `steam` row below is the one entry that depends on that
delta and is flagged as such.

`intel` (x86_64) artefacts were not built in that tree (`obj/intel/` holds only mode stamps), so
every size quoted is the **arm64** build of the same source. Native `.BIN` payloads differ by a few
percent between arches; none of the size classes change.

---

## 2. Headline numbers

| Metric | Value |
|---|---|
| `*_BIN` declarations in the Makefile | 173 |
| … optional programs (in a package) | 87 |
| … core programs (not packaged) | 3 |
| … tests / probes / smoke binaries (excluded) | 83 |
| Further optional payload artefacts that are not `*_BIN` (X stack, toolchain, DSOs, browser, SRC.TAR) | 21 |
| Program/artefact rows in table A | 111 (3 core + 108 optional) |
| Proposed packages | 38 |
| File entries across those packages | 154 |
| Packages in `main` | 26 — 100.2 MiB of measured payload |
| Packages in `hobbyos` | 12 — 3.67 GiB of measured/documented payload |

Package kinds: **data** 3, **library** 5, **linux-elf** 6, **meta** 2, **native-flat** 22.

Two numbers worth reading twice:

* The optional payload adds up to **3.77 GiB**, but four items — Steam (2.2 GB
  installed), RimWorld (806 MB), Chrome (286 MiB), Proton (202 MiB) — are external payloads that no
  HobbyOS package builds or owns. Excluding those, the *shipped-in-tree* optional set is
  **507.4 MiB**, of which the WebKit browser (100.3 MiB) and the LLVM toolchain
  (167.4 MiB) are more than half.
* The **1 MiB flat-loader ceiling** (`MAX_PROGRAM_SIZE 0x100000`, `src/include/process.h:126`) is
  the single most important packaging constraint. 83 of the 87 optional `.BIN`
  programs are built here; 76 fit under the cap and the 7 exceptions are exactly
  the LibreOffice apps (2.2–3.0 MiB). The browser (99.4 MiB) is far over it too. Anything above
  the cap only loads
  through the address-space path (`USER_IMG_SIZE` = 128 MiB, `src/include/vm.h:45`).

---

## 3. Table A — every optional program and payload artefact

`kind`: GUI = draws through the desktop's window/graphics surface; TUI = full-screen terminal app;
CLI = line-oriented. `dest` is **what the current recipe does**, not what the plan proposes — the
two differ for `/APPS` and `/GAMES` (see §8).

### 3.1 Core (not packaged, listed for completeness)

| binary | kind | source | dest | size | evidence |
|---|---|---|---|---|---|
| `CONSOLE.BIN` | GUI | `src/user/console.c` | `/CONSOLE.BIN` | 53 KiB | Makefile:805,3271 |
| `DESKTOP.BIN` | GUI | `src/user/desktop.c` | `/DESKTOP.BIN` | 560 KiB | Makefile:823,3282 |
| `SH.BIN` | CLI | `src/user/sh.c` | `/SH.BIN` | 205 KiB | Makefile:901,3326 |

### 3.2 Optional programs and artefacts

| binary | kind | source | dest | package | size | evidence |
|---|---|---|---|---|---|---|
| `DOOM.BIN` | GUI | `src/user/doom/doom.c` | `/DOOM.BIN` | doom | 918 KiB | Makefile:1035,3442 |
| `DOOML.BIN` | CLI | `src/user/doomlaunch.c` | `/DOOML.BIN` | doom-linux | 68 KiB | Makefile:899,3443 |
| `BROWSER.BIN` | GUI | `third_party/webkit-hobbyos (WebProcess)` | `/BROWSER.BIN` | hobbyos-browser | 99.4 MiB | Makefile:154-172,3283-3285 |
| `MAKE.BIN` | CLI | `src/user/make/main.c (+ ~40 TUs)` | `/MAKE.BIN` | hobbyos-build-tools | 321 KiB | Makefile:954,3362 |
| `MCOPY.BIN` | CLI | `src/user/mtools/mtools_port.c (+ engine)` | `/TOOLS/MCOPY.BIN` | hobbyos-build-tools | 197 KiB | Makefile:964,3478 |
| `MDEL.BIN` | CLI | `src/user/mtools/mtools_port.c (+ engine)` | `/TOOLS/MDEL.BIN` | hobbyos-build-tools | 197 KiB | Makefile:965,3479 |
| `MKFSFAT.BIN` | CLI | `src/user/mkfs/mkfs.fat.c` | `/MKFSFAT.BIN` | hobbyos-build-tools | 162 KiB | Makefile:974,3483 |
| `MMD.BIN` | CLI | `src/user/mtools/mtools_port.c (+ engine)` | `/TOOLS/MMD.BIN` | hobbyos-build-tools | 197 KiB | Makefile:966,3480 |
| `TAR.BIN` | CLI | `src/user/tar.c` | `/TOOLS/TAR.BIN` | hobbyos-build-tools | 154 KiB | Makefile:928 |
| `CURSES.BIN` | TUI | `src/user/curses_demo.c` | `/CURSES.BIN` | hobbyos-curses | unbuilt | Makefile:2039,3469 |
| `CALC.BIN` | GUI | `src/user/calc.c` | `/CALC.BIN` | hobbyos-desktop-apps | 73 KiB | Makefile:1051,3454 |
| `CLOCK.BIN` | GUI | `src/user/clock.c` | `/CLOCK.BIN` | hobbyos-desktop-apps | 77 KiB | Makefile:1056,3459 |
| `DIFF.BIN` | GUI | `src/user/diff.c` | `/DIFF.BIN` | hobbyos-desktop-apps | 212 KiB | Makefile:1061,3464 |
| `EDITOR.BIN` | GUI | `src/user/editor.c` | `/EDITOR.BIN` | hobbyos-desktop-apps | 99 KiB | Makefile:824,3293 |
| `FILES.BIN` | GUI | `src/user/files.c` | `/FILES.BIN` | hobbyos-desktop-apps | 144 KiB | Makefile:1050,3453 |
| `FIND.BIN` | GUI | `src/user/find.c` | `/FIND.BIN` | hobbyos-desktop-apps | 80 KiB | Makefile:1060,3463 |
| `HEX.BIN` | GUI | `src/user/hex.c` | `/HEX.BIN` | hobbyos-desktop-apps | 106 KiB | Makefile:1058,3461 |
| `NOTES.BIN` | GUI | `src/user/notes.c` | `/NOTES.BIN` | hobbyos-desktop-apps | 86 KiB | Makefile:1062,3465 |
| `SYSMON.BIN` | GUI | `src/user/sysmon.c` | `/SYSMON.BIN` | hobbyos-desktop-apps | 180 KiB | Makefile:1057,3460 |
| `TASKS.BIN` | GUI | `src/user/tasks.c` | `/TASKS.BIN` | hobbyos-desktop-apps | 92 KiB | Makefile:1059,3462 |
| `UNIT.BIN` | GUI | `src/user/unit.c` | `/UNIT.BIN` | hobbyos-desktop-apps | 70 KiB | Makefile:1063,3466 |
| `FBCON.BIN` | CLI | `src/user/installer/fbcon_host.c` | `/FBCON.BIN` | hobbyos-fbcon | 275 KiB | Makefile:2292,3412 |
| `FSCK_EXT4.BIN` | CLI | `src/user/fsck_ext4.c` | `/FSCKEXT4.BIN` | hobbyos-fsck | 218 KiB | Makefile:1008,3405 |
| `MILLIPEDE.BIN` | GUI | `src/user/millipede.c` | `/MILLIPED.BIN` | hobbyos-games | 85 KiB | Makefile:1034,3441 |
| `NES.BIN` | GUI | `src/user/nes/main.c` | `/NES.BIN` | hobbyos-games | 178 KiB | Makefile:946,3475 |
| `PONG.BIN` | GUI | `src/user/pong.c` | `/PONG.BIN` | hobbyos-games | 77 KiB | Makefile:1033,3440 |
| `STARDUST.BIN` | GUI | `src/user/stardust.c` | `/STARDUST.BIN` | hobbyos-games | 79 KiB | Makefile:1047,3452 |
| `CKSUM.BIN` | CLI | `src/user/cksum_gnu.c` | `/CKSUM.BIN` | hobbyos-gnu-tools | 101 KiB | Makefile:1002,3374 |
| `CMP.BIN` | CLI | `src/user/cmp_gnu.c` | `/CMP.BIN` | hobbyos-gnu-tools | 106 KiB | Makefile:1013,3424 |
| `COMM.BIN` | CLI | `src/user/comm_gnu.c` | `/COMM.BIN` | hobbyos-gnu-tools | 101 KiB | Makefile:994,3370 |
| `CUT.BIN` | CLI | `src/user/cut_gnu.c` | `/CUT.BIN` | hobbyos-gnu-tools | 104 KiB | Makefile:984,3365 |
| `EXPAND.BIN` | CLI | `src/user/expand_gnu.c` | `/EXPAND.BIN` | hobbyos-gnu-tools | 102 KiB | Makefile:998,3372 |
| `FOLD.BIN` | CLI | `src/user/fold_gnu.c` | `/FOLD.BIN` | hobbyos-gnu-tools | 102 KiB | Makefile:990,3368 |
| `GREP.BIN` | CLI | `src/user/grep/*.c (GREP_OBJS)` | `/GREP.BIN` | hobbyos-gnu-tools | 198 KiB | Makefile:904,3330 |
| `HEDGNU.BIN` | CLI | `src/user/head_gnu.c` | `/HEDGNU.BIN` | hobbyos-gnu-tools | 102 KiB | Makefile:975,3363 |
| `MD5SUM.BIN` | CLI | `src/user/md5sum_gnu.c` | `/MD5SUM.BIN` | hobbyos-gnu-tools | 108 KiB | Makefile:1009,3375 |
| `NL.BIN` | CLI | `src/user/nl_gnu.c` | `/NL.BIN` | hobbyos-gnu-tools | 158 KiB | Makefile:992,3369 |
| `PASTE.BIN` | CLI | `src/user/paste_gnu.c` | `/PASTE.BIN` | hobbyos-gnu-tools | 101 KiB | Makefile:988,3367 |
| `SED.BIN` | CLI | `src/user/sed/ (SED_OBJS, 18 TUs + gnulib)` | `/SED.BIN` | hobbyos-gnu-tools | 254 KiB | Makefile:932,3361 |
| `TAC.BIN` | CLI | `src/user/tac_gnu.c` | `/TAC.BIN` | hobbyos-gnu-tools | 164 KiB | Makefile:1011,3422 |
| `TAILGNU.BIN` | CLI | `src/user/tail_gnu.c` | `/TAILGN.BIN` | hobbyos-gnu-tools | 113 KiB | Makefile:983,3364 |
| `TR.BIN` | CLI | `src/user/tr_gnu.c` | `/TR.BIN` | hobbyos-gnu-tools | 118 KiB | Makefile:986,3366 |
| `TSORT.BIN` | CLI | `src/user/tsort_gnu.c` | `/TSORT.BIN` | hobbyos-gnu-tools | 102 KiB | Makefile:996,3371 |
| `UNEXPAND.BIN` | CLI | `src/user/unexpand_gnu.c` | `/UNEXPAND.BIN` | hobbyos-gnu-tools | 102 KiB | Makefile:1000,3373 |
| `WC.BIN` | CLI | `src/user/wc.c` | `/WC.BIN` | hobbyos-gnu-tools | 103 KiB | Makefile:931,3360 |
| `GTK.BIN` | GUI | `src/user/gtk_demo.c` | `/GTK.BIN` | hobbyos-gtk | unbuilt | Makefile:2063,3471 |
| `INSTALL.BIN` | TUI | `src/user/installer/main.c (+tui/wizard/engine)` | `/INSTALL.BIN` | hobbyos-installer | 510 KiB | Makefile:2291,3410 |
| `CATDYN.BIN` | CLI | `src/user/cat.c (PIC)` | `/CATDYN.BIN` | hobbyos-ldso | 8 KiB | Makefile:3609-3615,3547 |
| `HDYN.BIN` | CLI | `src/libc/crt0_dyn.c` | `/HDYN.BIN` | hobbyos-ldso | 9 KiB | Makefile:3576,3545 |
| `LDHOBBY.SO` | library | `src/user/ld/ldso.c` | `/LDHOBBY.SO` | hobbyos-ldso | 26 KiB | Makefile:3581-3583,3543 |
| `LIBC.SO` | library | `tools/build_libs.sh` | `/LIBC.SO` | hobbyos-ldso | 439 KiB | Makefile:3578-3579,3544 |
| `LSDYN.BIN` | CLI | `src/user/ls.c (PIC)` | `/LSDYN.BIN` | hobbyos-ldso | 8 KiB | Makefile:3599-3605,3546 |
| `SBASE.BIN` | GUI | `src/user/libreoffice/base/base_main.c` | `/SBASE.BIN` | hobbyos-libreoffice | 2.7 MiB | Makefile:2876,3347 |
| `SCALC.BIN` | GUI | `src/user/libreoffice/calc/calc_main.c` | `/SCALC.BIN` | hobbyos-libreoffice | 2.9 MiB | Makefile:2872,3343 |
| `SDRAW.BIN` | GUI | `src/user/libreoffice/draw/draw_main.c` | `/SDRAW.BIN` | hobbyos-libreoffice | 2.2 MiB | Makefile:2874,3345 |
| `SIMPRESS.BIN` | GUI | `src/user/libreoffice/impress/impress_main.c` | `/SIMPRESS.BIN` | hobbyos-libreoffice | 2.2 MiB | Makefile:2873,3344 |
| `SMATH.BIN` | GUI | `src/user/libreoffice/math/math_main.c` | `/SMATH.BIN` | hobbyos-libreoffice | 2.2 MiB | Makefile:2875,3346 |
| `SOFFICE.BIN` | GUI | `src/user/libreoffice/soffice/soffice_main.c` | `/SOFFICE.BIN` | hobbyos-libreoffice | 3.0 MiB | Makefile:2870,3341 |
| `SWRITER.BIN` | GUI | `src/user/libreoffice/writer/writer_main.c` | `/SWRITER.BIN` | hobbyos-libreoffice | 2.2 MiB | Makefile:2871,3342 |
| `NANO.BIN` | TUI | `src/user/nano/nano.c (+17 TUs, hb_curses.c)` | `/NANO.BIN` | hobbyos-nano | 523 KiB | Makefile:944,3467 |
| `IFCONFIG.BIN` | CLI | `src/user/ifconfig.c` | `/IFCONFIG.BIN` | hobbyos-net-tools | 53 KiB | Makefile:1027,3436 |
| `NC.BIN` | CLI | `src/user/nc.c` | `/NC.BIN` | hobbyos-net-tools | 53 KiB | Makefile:1026,3435 |
| `PING.BIN` | CLI | `src/user/ping.c` | `/PING.BIN` | hobbyos-net-tools | 53 KiB | Makefile:1025,3434 |
| `PAROLE.BIN` | GUI | `third_party/parole/ (build.sh)` | `/PAROLE.BIN` | hobbyos-parole | unbuilt | Makefile:2118,3472 |
| `FREE.BIN` | CLI | `src/user/free.c` | `/FREE.BIN` | hobbyos-proc-tools | 53 KiB | Makefile:916,3336 |
| `KILL.BIN` | CLI | `src/user/kill.c` | `/KILL.BIN` | hobbyos-proc-tools | 53 KiB | Makefile:918,3350 |
| `MONITOR.BIN` | CLI | `src/user/monitor.c` | `/MONITOR.BIN` | hobbyos-proc-tools | 54 KiB | Makefile:1028,3512 |
| `PS.BIN` | CLI | `src/user/ps.c` | `/PS.BIN` | hobbyos-proc-tools | 53 KiB | Makefile:915,3335 |
| `UPTIME.BIN` | CLI | `src/user/uptime.c` | `/UPTIME.BIN` | hobbyos-proc-tools | 53 KiB | Makefile:917,3349 |
| `SELFHOST.BIN` | CLI | `src/user/selfhost/selfhost.c` | `/SELFHOST.BIN` | hobbyos-selfhost | 60 KiB | Makefile:1666,3325 |
| `SRC.TAR` | data | `tools/selfhost-src-tar.sh` | `/SRC.TAR` | hobbyos-selfhost-src | 45.8 MiB | Makefile:3508-3509 |
| `BASENAME.BIN` | CLI | `src/user/basename.c` | `/BASENAME.BIN` | hobbyos-shell-utils | 97 KiB | Makefile:919,3351 |
| `CAT.BIN` | CLI | `src/user/cat.c` | `/CAT.BIN` | hobbyos-shell-utils | 53 KiB | Makefile:903,3328 |
| `CP.BIN` | CLI | `src/user/cp.c` | `/CP.BIN` | hobbyos-shell-utils | 53 KiB | Makefile:924,3356 |
| `DIRNAME.BIN` | CLI | `src/user/dirname.c` | `/DIRNAME.BIN` | hobbyos-shell-utils | 97 KiB | Makefile:920,3352 |
| `EXPR.BIN` | CLI | `src/user/expr.c` | `/EXPR.BIN` | hobbyos-shell-utils | 153 KiB | Makefile:922,3354 |
| `HEAD.BIN` | CLI | `src/user/head.c` | `/HEAD.BIN` | hobbyos-shell-utils | 53 KiB | Makefile:912,3333 |
| `LESS.BIN` | CLI | `src/user/less.c` | `/LESS.BIN` | hobbyos-shell-utils | 66 KiB | Makefile:910,3331 |
| `LS.BIN` | CLI | `src/user/ls.c` | `/LS.BIN` | hobbyos-shell-utils | 53 KiB | Makefile:902,3327 |
| `MKDIR.BIN` | CLI | `src/user/mkdir.c` | `/MKDIR.BIN` | hobbyos-shell-utils | 53 KiB | Makefile:1031,3438 |
| `MV.BIN` | CLI | `src/user/mv.c` | `/MV.BIN` | hobbyos-shell-utils | 52 KiB | Makefile:929,3358 |
| `RM.BIN` | CLI | `src/user/rm.c` | `/RM.BIN` | hobbyos-shell-utils | 53 KiB | Makefile:925,3357 |
| `SEQ.BIN` | CLI | `src/user/seq.c` | `/SEQ.BIN` | hobbyos-shell-utils | 97 KiB | Makefile:921,3353 |
| `SORT.BIN` | CLI | `src/user/sort.c` | `/SORT.BIN` | hobbyos-shell-utils | 70 KiB | Makefile:1023,3432 |
| `TAIL.BIN` | CLI | `src/user/tail.c` | `/TAIL.BIN` | hobbyos-shell-utils | 78 KiB | Makefile:911,3332 |
| `TESTGNU.BIN` | CLI | `src/user/testgnu.c` | `/TEST.BIN` | hobbyos-shell-utils | 98 KiB | Makefile:923,3355 |
| `TOUCH.BIN` | CLI | `src/user/touch.c` | `/TOUCH.BIN` | hobbyos-shell-utils | 53 KiB | Makefile:930,3359 |
| `UNIQ.BIN` | CLI | `src/user/uniq.c` | `/UNIQ.BIN` | hobbyos-shell-utils | 53 KiB | Makefile:1024,3433 |
| `CLANG.BIN` | CLI | `LLVM 21.1.8 dist-staging` | `/TOOLS/CLANG.BIN` | hobbyos-toolchain-llvm | 89.8 MiB | selfhost-stage.sh:405 |
| `LLD.BIN` | CLI | `LLVM 21.1.8 dist-staging` | `/TOOLS/LLD.BIN` | hobbyos-toolchain-llvm | 50.8 MiB | selfhost-stage.sh:406 |
| `LLVMAR.BIN` | CLI | `LLVM 21.1.8 dist-staging` | `/TOOLS/LLVMAR.BIN` | hobbyos-toolchain-llvm | 8.0 MiB | selfhost-stage.sh:407 |
| `OBJCOPY.BIN` | CLI | `LLVM 21.1.8 dist-staging` | `/TOOLS/OBJCOPY.BIN` | hobbyos-toolchain-llvm | 4.8 MiB | selfhost-stage.sh:408 |
| `VLC.BIN` | GUI | `third_party/vlc/ (build.sh, static_modules.c)` | `(built, never staged)` | hobbyos-vlc | unbuilt | Makefile:2138 |
| `HBHOST.BIN` | GUI | `src/user/hbhost (pixel-mode window host)` | `/HBHOST.BIN` | hobbyos-x11 | 1.6 MiB | stage-disk.sh:25-58 |
| `ICESH.BIN` | CLI | `third_party/x11/build-icewm.sh` | `/ICESH.BIN` | hobbyos-x11 | 1.4 MiB | stage-disk.sh:25-58 |
| `ICEWM.BIN` | GUI | `third_party/x11/build-icewm.sh (IceWM 4.1.0)` | `/ICEWM.BIN` | hobbyos-x11 | 4.4 MiB | stage-disk.sh:25-58 |
| `ICEWMBG.BIN` | GUI | `third_party/x11/build-icewm.sh` | `/ICEWMBG.BIN` | hobbyos-x11 | 3.5 MiB | stage-disk.sh:25-58 |
| `ICEWMHNT.BIN` | CLI | `third_party/x11/build-icewm.sh` | `/ICEWMHNT.BIN` | hobbyos-x11 | 1.2 MiB | stage-disk.sh:25-58 |
| `XCALCR.BIN` | GUI | `src/user/x11/apps/xcalc (real libX11)` | `/XCALCR.BIN` | hobbyos-x11 | 1.0 MiB | third_party/x11/README.md:189 |
| `XDEPTH8.BIN` | GUI | `third_party/x11/build-clients.sh` | `/XDEPTH8.BIN` | hobbyos-x11 | 1.1 MiB | build-clients.sh:38-55 |
| `XEYESR.BIN` | GUI | `src/user/x11/apps/xeyes (real libX11)` | `/XEYESR.BIN` | hobbyos-x11 | 1.0 MiB | third_party/x11/README.md:189 |
| `XFILES.BIN` | GUI | `third_party/x11/build-clients.sh` | `/XFILES.BIN` | hobbyos-x11 | 2.7 MiB | build-clients.sh:17-33 |
| `XHOBBY.BIN` | GUI | `third_party/x11/build-server.sh (X.Org 21.1.25)` | `/XHOBBY.BIN` | hobbyos-x11 | 2.7 MiB | stage-disk.sh:25-58 |
| `XSESSION.BIN` | GUI | `src/user/x11sess/xsession.c` | `/XSESSION.BIN` | hobbyos-x11 | unbuilt | Makefile:2971-2980,3558 |
| `ANTFARM.BIN` | GUI | `src/user/x11/apps/antfarm/main.c` | `/ANTFARM.BIN` | hobbyos-x11-apps | 122 KiB | Makefile:1053,3456 |
| `XCALC.BIN` | GUI | `src/user/x11/apps/xcalc/main.c` | `/XCALC.BIN` | hobbyos-x11-apps | 104 KiB | Makefile:1052,3455 |
| `XEYES.BIN` | GUI | `src/user/x11/apps/xeyes/main.c` | `/XEYES.BIN` | hobbyos-x11-apps | 89 KiB | Makefile:1054,3457 |
| `XNIBBLER.BIN` | GUI | `src/user/x11/apps/xnibbler/main.c` | `/XNIBBLER.BIN (+ /GAMES)` | hobbyos-x11-apps | 93 KiB | Makefile:1055,3194 |

Notes on individual rows:

* `GREP.BIN` is GNU grep 2.5.4 (`src/user/grep/`), not the 87-line legacy grep that
  `docs/gnu-ports.md:60` still describes — the rule at `Makefile:2348` links `$(GREP_OBJS)`.
* `TAILGNU.BIN`/`HEDGNU.BIN` exist because the legacy `HEAD.BIN`/`TAIL.BIN` stay in the shell's
  PATH; the GNU ports cannot take those names (`Makefile:1990-1996`).
* `TESTGNU.BIN` is installed as `/TEST.BIN` (`Makefile:3355`). The shell also implements
  `test`/`[` as builtins (`src/user/sh.c:2167`), so this binary is only reached when a path
  resolves it explicitly.
* `DOOML.BIN` is the depth-8 screen launcher for the Linux-ELF Doom, not a game
  (`src/user/doomlaunch.c:1-12`).
* `VLC.BIN` is built but appears in **no** staging line — see §10, item 1.
* `XFILES.BIN` and `XDEPTH8.BIN` exist only in the intel build directory in this tree; the
  clients stage builds them for either arch (`third_party/x11/build-clients.sh:29,51`), so their
  arch is recorded as `both` with that caveat.

---

## 4. Table B — package decomposition

Grouping rules applied (plan §2.2/§2.4 plus §7): bundle the GNU textutils; bundle small desktop
apps that share the GUI toolkit; split game engines from large data; keep the browser and the LLVM
toolchain in the `hobbyos` component because of size; put runtime/platform pieces in `main` so a
minimal system can live on `main` alone.

Size classes: **S** < 1 MiB, **M** 1–10 MiB, **L** 10–100 MiB, **XL** ≥ 100 MiB.

| package | contents | arch | Depends | component | class | size | basis | risk |
|---|---|---|---|---|---|---|---|---|
| **doom** | DOOM.BIN | both | hobbyos-base, hobbyos-gui, freedoom-wad | main | S | 918 KiB | measured | 918 KiB — 10% under the 1 MiB cap |
| **doom-linux** | DOOM.ELF, DOOML.BIN | intel | hobbyos-glibc231, hobbyos-xcompat, hobbyos-x11 | main | S | 68 KiB † | partial | unbuilt; needs depth-8 screen (:0.1) |
| **freedoom-wad** | DOOM1.WAD | all | — | main | L | 27.5 MiB | measured | 28 MB data; Freedoom (BSD) so redistributable |
| **hobbyos-archive-keyring** | hobbyos-archive.gpg, hobbyos.sources, 99hobbyos, 10hobbyos | all | — | main | ? | unbuilt | — | unbuilt; key is gitignored |
| **hobbyos-base** | (no payload — runtime marker) | all | — | main | — | 0 B (marker) | — | — |
| **hobbyos-build-tools** | MAKE.BIN, MCOPY.BIN, MDEL.BIN, MMD.BIN, MKFSFAT.BIN, TAR.BIN | both | hobbyos-base | main | M | 1.4 MiB | measured | tar is dyn-convertible; /TOOLS paths frozen |
| **hobbyos-curses** | CURSES.BIN | both | hobbyos-base, hobbyos-console | main | ? | unbuilt | — | unbuilt; icewm-only stage |
| **hobbyos-desktop-apps** | CALC.BIN, NOTES.BIN, CLOCK.BIN, HEX.BIN, TASKS.BIN, FIND.BIN, +5 more | both | hobbyos-base, hobbyos-gui | main | M | 1.2 MiB | measured | /APPS not scanned; 8.3 names |
| **hobbyos-fbcon** | FBCON.BIN | both | hobbyos-base | main | S | 275 KiB | measured | — |
| **hobbyos-fsck** | FSCKEXT4.BIN, fsck.ext4 | both | hobbyos-base | main | S | 654 KiB | measured | really base content on ext4 roots |
| **hobbyos-games** | PONG.BIN, MILLIPED.BIN, STARDUST.BIN, XNIBBLER.BIN, NES.BIN | both | hobbyos-base, hobbyos-gui | main | S | 512 KiB | measured | recipe installs at /, not /GAMES |
| **hobbyos-glibc231** | ld-linux-x86-64.so.2, libc.so.6, libm.so.6, libpthread.so.0, libdl.so.2, librt.so.1, +2 more | intel | — | main | ? | unbuilt | — | outside the tree; must never meet the Debian namespace |
| **hobbyos-gnu-tools** | WC.BIN, HEDGNU.BIN, TAILGN.BIN, CUT.BIN, TR.BIN, PASTE.BIN, +12 more | both | hobbyos-base | main | M | 2.2 MiB | measured | DYN/ override pulls in hobbyos-ldso |
| **hobbyos-gtk** | GTK.BIN | both | hobbyos-base, hobbyos-x11 | main | ? | unbuilt | — | unbuilt; icewm-only stage |
| **hobbyos-installer** | INSTALL.BIN, hobbyos-install | both | hobbyos-base | main | S | 1020 KiB | measured | links the ncurses stage |
| **hobbyos-ldso** | LDHOBBY.SO, LIBC.SO, HDYN.BIN, LSDYN.BIN, CATDYN.BIN | both | hobbyos-base | main | S | 490 KiB | measured | must be installed before a DYN-populated image |
| **hobbyos-mesa** | libGL.so.1, libGLX.so.0 | intel | hobbyos-glibc231, hobbyos-xcompat | main | L | 38.1 MiB | documented | size is documented, not measured; no DT_NEEDED |
| **hobbyos-nano** | NANO.BIN | both | hobbyos-base, hobbyos-console | main | S | 523 KiB | measured | needs console window |
| **hobbyos-net-tools** | PING.BIN, NC.BIN, IFCONFIG.BIN | both | hobbyos-base | main | S | 159 KiB | measured | DYN/ override pulls in hobbyos-ldso |
| **hobbyos-proc-tools** | PS.BIN, FREE.BIN, UPTIME.BIN, KILL.BIN, MONITOR.BIN | both | hobbyos-base | main | S | 264 KiB | measured | DYN/ override pulls in hobbyos-ldso |
| **hobbyos-selfhost** | SELFHOST.BIN, BUILD_KERNEL.SH | both | hobbyos-base, hobbyos-build-tools | main | S | 67 KiB | measured | needs /TOOLS toolchain present |
| **hobbyos-shell-utils** | LS.BIN, CAT.BIN, LESS.BIN, HEAD.BIN, TAIL.BIN, CP.BIN, +11 more | both | hobbyos-base | main | M | 1.2 MiB | measured | DYN/ override pulls in hobbyos-ldso |
| **hobbyos-x11** | XHOBBY.BIN, ICEWM.BIN, ICEWMBG.BIN, ICESH.BIN, ICEWMHNT.BIN, HBHOST.BIN, +6 more | both | hobbyos-base | main | L | 23.3 MiB † | partial | icewm-only stage; 8.3 truncation of ICEWMHNT |
| **hobbyos-x11-apps** | XCALC.BIN, ANTFARM.BIN, XEYES.BIN, XNIBBLER.BIN | both | hobbyos-base, hobbyos-x11 | main | S | 409 KiB | measured | needs a running X server |
| **hobbyos-xcompat** | libX11.so.6, libXi.so.6, libasound.so.2, libpulse.so.0, libpulse-simple.so.0, libudev.so.1, +1 more | intel | hobbyos-glibc231 | main | S | 50 KiB † | partial | intel only; zero-DT_NEEDED contract is the load-bearing rule |
| **sqlite** | (no payload) | both | — | main | ? | unbuilt | — | static only — nothing to install |
| **debian13-rootfs** | a whole Debian 13 userland (432 dpkg packages) built by tools/chrome/mk_debian13_rootfs.sh | both | — | hobbyos | ? | unbuilt | — | not ours; 432 packages, own dpkg DB |
| **google-chrome** | chrome, chrome-sandbox, google-chrome | both | debian13-rootfs, hobbyos-x11 | hobbyos | XL | 286.0 MiB | documented | not ours; chrome-sandbox 04755 needs ext2 |
| **hobbyos-browser** | BROWSER.BIN, DEJAVU.TTF, CA.PEM | both | hobbyos-base, hobbyos-gui | hobbyos | XL | 100.3 MiB | measured | 100 MB → AS path; CA bundle otherwise https fails |
| **hobbyos-jdk** | JDK, modules | intel | hobbyos-glibc231 | hobbyos | ? | unbuilt | — | 140 MiB jimage needs VM_OBJ_MAX_BYTES raised |
| **hobbyos-libreoffice** | SOFFICE.BIN, SWRITER.BIN, SCALC.BIN, SIMPRESS.BIN, SDRAW.BIN, SMATH.BIN, +1 more | both | hobbyos-base, hobbyos-x11 | hobbyos | L | 17.4 MiB | measured | >1 MiB flat cap → AS path; LO_ON_DISK gate |
| **hobbyos-parole** | PAROLE.BIN | both | hobbyos-base, hobbyos-x11, hobbyos-gtk | hobbyos | L | 42.7 MiB | measured | obj copy never made; 42.7 MB static |
| **hobbyos-selfhost-src** | SRC.TAR, SRC | all | hobbyos-base, hobbyos-selfhost, hobbyos-toolchain-llvm | hobbyos | L | 57.0 MiB | measured | 57 MB; STAGE_TOOLS=0 silently drops it |
| **hobbyos-toolchain-llvm** | CLANG.BIN, LLD.BIN, LLVMAR.BIN, OBJCOPY.BIN, RESDIR | both | hobbyos-base | hobbyos | XL | 167.4 MiB | measured | 167 MB; dist-staging optional at build time |
| **hobbyos-vlc** | VLC.BIN | both | hobbyos-base, hobbyos-x11 | hobbyos | L | 22.5 MiB | measured | built but never staged anywhere |
| **rimworld** | RIMWORLD, UnityPlayer.so, RimWorldLinux | intel | hobbyos-glibc231, hobbyos-xcompat, hobbyos-mesa, hobbyos-x11 | hobbyos | XL | 768.7 MiB | documented | proprietary; shipped ET_EXEC stub must be replaced |
| **steam** | STEAM | intel | hobbyos-glibc231 | hobbyos | XL | 2.05 GiB | documented | 2.2 GB; dies on missing GLib stack |
| **steam-proton** | WINE | intel | hobbyos-glibc231, hobbyos-mesa, hobbyos-xcompat | hobbyos | XL | 202.0 MiB | documented | research lane, no staging recipe |

`basis`: *measured* = every file was stat'ed in this tree; *partial* (†) = the size is the sum of
the files that exist, with the rest unbuilt or outside the tree (each row's notes say which);
*documented* = no artefact exists here, so the size comes from a cited doc; *—* = unbuilt, no size.
A † therefore means **the real package is larger than the number shown**.

Two virtual packages appear in `Depends` and are intentionally not in the JSON (they have no
payload of their own):

* **`hobbyos-gui`** — provided by the base image: `DESKTOP.BIN` plus the window/graphics runtime
  (`src/user/graphics/window.c`, `graphics.c`, linked into every GUI app). This matches the plan's
  definition of a virtual provided by the framebuffer/window runtime
  (`docs/pkg-repo-plan.md:110-111`).
* **`hobbyos-console`** — provided by the base image: `CONSOLE.BIN`, the terminal window that
  terminal programs (`NANO`, `CURSES`) draw into.

---

## 5. Top 20 packages by size

| # | package | size | class | component | basis |
|---|---|---|---|---|---|
| 1 | **steam** | 2.05 GiB | XL | hobbyos | documented |
| 2 | **rimworld** | 768.7 MiB | XL | hobbyos | documented |
| 3 | **google-chrome** | 286.0 MiB | XL | hobbyos | documented |
| 4 | **steam-proton** | 202.0 MiB | XL | hobbyos | documented |
| 5 | **hobbyos-toolchain-llvm** | 167.4 MiB | XL | hobbyos | measured |
| 6 | **hobbyos-browser** | 100.3 MiB | XL | hobbyos | measured |
| 7 | **hobbyos-selfhost-src** | 57.0 MiB | L | hobbyos | measured |
| 8 | **hobbyos-parole** | 42.7 MiB | L | hobbyos | measured |
| 9 | **hobbyos-mesa** | 38.1 MiB | L | main | documented |
| 10 | **freedoom-wad** | 27.5 MiB | L | main | measured |
| 11 | **hobbyos-x11** | 23.3 MiB | L | main | partial |
| 12 | **hobbyos-vlc** | 22.5 MiB | L | hobbyos | measured |
| 13 | **hobbyos-libreoffice** | 17.4 MiB | L | hobbyos | measured |
| 14 | **hobbyos-gnu-tools** | 2.2 MiB | M | main | measured |
| 15 | **hobbyos-build-tools** | 1.4 MiB | M | main | measured |
| 16 | **hobbyos-shell-utils** | 1.2 MiB | M | main | measured |
| 17 | **hobbyos-desktop-apps** | 1.2 MiB | M | main | measured |
| 18 | **hobbyos-installer** | 1020 KiB | S | main | measured |
| 19 | **doom** | 918 KiB | S | main | measured |
| 20 | **hobbyos-fsck** | 654 KiB | S | main | measured |

The shape of this list is the whole argument for the two-component split: four of the top five are
external payloads no HobbyOS package builds (Steam, RimWorld, Chrome, Proton), the fifth is the
LLVM toolchain, and the first `main` entry is Mesa at 38.1 MiB. Everything above the 2 MiB line
is an external payload, a developer toolchain, an office/media suite, the browser, or the X11
desktop stack — the packages a minimal `DESKTOP=hobby` shell+desktop needs are all under 2 MiB.

---

## 6. Dependency edges that matter

Derived from evidence, not vibes. For native payloads the rule is mechanical: a flat `.BIN` links
`libc.a` statically and calls the desktop's `wm_*`/`graphics` surface, so its edges are
`hobbyos-base` always and `hobbyos-gui` iff it creates a window. For Linux-ABI payloads the edge
must come from `DT_NEEDED` (or, when unbuilt, from the stage script that supplies the sonames).

### 6.1 The edges

| edge | why it is real | evidence |
|---|---|---|
| everything → `hobbyos-base` | the runtime marker; plan §2.4 makes it mandatory | `docs/pkg-repo-plan.md:105-112` |
| GUI apps/games/browser → `hobbyos-gui` | they create windows via `wm_create`/`wm_*` and link `user_graphics.o` + `user_window.o` | `Makefile:1818,1839,2077`; `src/user/graphics/window.c` |
| `hobbyos-x11-apps` → `hobbyos-x11` | they are X clients: they need a server to `XOpenDisplay` | `src/user/x11/xlib_display.c`; `Makefile:2647-2688` |
| `hobbyos-gtk`/`parole`/`vlc`/`libreoffice` → `hobbyos-x11` | same: static X11 clients, launched under the IceWM session | `Makefile:2057-2080,2116-2130,2132-2148,2870-2945` |
| `hobbyos-parole` → `hobbyos-gtk` | Parole links the GTK3 stage (`GTK_STAMP` is a prerequisite) | `Makefile:2120-2126` |
| `hobbyos-glibc231` → `xcompat`, `mesa`, `jdk`, `doom-linux`, `rimworld`, `steam*` | every compat process runs on the 2.31 pin; nothing resolves against the host | `tools/jdk/stage.sh:63-77`; `tools/rw/mkdisk-rimworld.sh:96-113`; `docs/cp-audio.md:202` |
| `hobbyos-mesa` → `xcompat` | libGL has **no** `DT_NEEDED`; all 252 of its undefined symbols must already be in scope, `libX11.so.6` included | `tools/mesa/stage.sh:5-16` |
| `rimworld`, `steam-proton` → `mesa` + `xcompat` | Unity/SDL `dlopen` `libGL.so.1`/`libGLX.so.0` and resolve X11/ALSA/Pulse/udev out of `/LIB64` | `tools/mesa/stage.sh:5-16`; `src/user/xcompat/stage.sh:5-14` |
| `doom-linux` → `xcompat` + `x11` | linuxdoom is an X11 program and needs the depth-8 second screen | `src/user/doomlaunch.c:1-12` |
| `doom` → `freedoom-wad` | the engine searches `<cwd>/doom1.wad` | `tools/fetch_doom_wad.sh:3-4` |
| `google-chrome` → `debian13-rootfs` | Chrome needs glibc 2.41 + its 39-DSO closure; it must never see `/LIB64`'s 2.31 | `docs/chrome-plan.md:22,113` |
| `hobbyos-selfhost-src` → `toolchain-llvm` + `selfhost` | `BUILD_KERNEL.SH` drives `/TOOLS/CLANG.BIN` etc.; `SELFHOST.BIN` runs the stages | `Makefile:3495-3510`; `src/user/selfhost/selfhost.c:1-14` |
| `hobbyos-selfhost` → `build-tools` | the build stages invoke `MAKE.BIN`/`TAR.BIN` | `tools/selfhost-stage.sh:19`; `Makefile:3503-3510` |

### 6.2 The edge nobody expects: `hobbyos-ldso`

No package declares a dependency on `hobbyos-ldso`, and that is a latent bug rather than a design
choice. `tools/dyn-programs.txt` lists 44 programs scheduled for dynamic conversion, and the disk
recipe overwrites the static binary whenever a converted build exists:

```make
# Makefile:3551-3555
@for f in $(OBJ_DIR)/DYN/*.BIN; do \
  [ -f "$$f" ] || continue; \
  b=$$(basename "$$f" | tr 'a-z' 'A-Z'); \
  $(call STG_PUT_O,"$$f",/$$b); \
done
```

Measured with `llvm-readelf` on this tree's arm build: `LSDYN.BIN`, `CATDYN.BIN` and `HDYN.BIN` are
`ET_DYN` with `PT_INTERP /LDHOBBY.SO` and `DT_NEEDED [LIBC.SO]`; `LIBC.SO` carries
`SONAME [LIBC.SO]`; `LDHOBBY.SO` has no `DT_NEEDED`. So the moment `obj/<arch>/DYN/` is populated,
`hobbyos-shell-utils`, `hobbyos-gnu-tools`, `hobbyos-proc-tools`, `hobbyos-net-tools` and
`hobbyos-build-tools` (tar) all silently acquire a hard dependency on `/LDHOBBY.SO` + `/LIBC.SO`.
Either `hobbyos-ldso` becomes a dependency of every package that ships a dyn-convertible
program, or the packaging build runs with an empty `DYN/`; the inventory records
the dependency on the `hobbyos-ldso` row so the decision is explicit.

---

## 7. Linux-ABI payloads: `DT_NEEDED` and the glibc symbol ceiling

**The honest headline: no dynamically linked Linux-ABI payload is built in this tree.** A byte-scan
of all 2,394 ELF files under `obj/` found no Linux-ABI executable at all: the only file that even
contains the string `ld-linux` is a kernel object (`obj/arm/elf_loader.o`). The only shipped compat
artefact that exists here is `/GAMES/SDLTEST.ELF`
(`obj/sdl_test_app_pie`), and `llvm-readelf -d` shows it is **static-pie with no `DT_NEEDED`** at
all. Every other row in this table is therefore *documented*, and says so.

| payload | arch | `DT_NEEDED` evidence | glibc symbol ceiling | installed at | built here? |
|---|---|---|---|---|---|
| `hobbyos-xcompat` (6 DSOs) | intel | **zero** `DT_NEEDED` **by contract** — built `-nostdlib`, raw syscalls, no libc edge | none (no libc edge) | `/LIB64/*.so.*` | no (`obj/xcompat/` absent) |
| `hobbyos-mesa` (`libGL`/`libGLX`) | intel | **none**; 252 undefined symbols must resolve from the process's global scope | ≤ 2.31 (linked against the pin) | `/LIB64/libGL.so.1`, `/LIB64/libGLX.so.0` | no |
| `SDLTEST.ELF` | intel | `llvm-readelf -d`: no `NEEDED` entries (static-pie) | n/a | `/GAMES/SDLTEST.ELF` | **yes** (51,616 B) |
| `hobbyos-glibc231` pin | intel | supplies `libc.so.6`, `libm`, `libpthread`, `libdl`, `librt`, `libgcc_s`, `ld-linux` | **2.31** — the ceiling for everything below | `/LIB64` + `/lib/x86_64-linux-gnu` + `/lib64` | no (outside the tree) |
| `doom-linux` (`DOOM.ELF`) | intel | not measurable (no artefact); X11 + glibc 2.31 by build | ≤ 2.31 | `/GAMES/DOOM.ELF` | no |
| `hobbyos-jdk` | intel | not measurable; the stage script supplies the 2.31 sonames | ≤ 2.31 | `/JDK` | no |
| `rimworld` | intel | not measurable; documented: glibc 2.31, `libX11`, `libGL`, `libz`, `libstdc++` | ≤ 2.31 | `/GAMES/RIMWORLD` + `/RWDSO` | no (proprietary) |
| `steam` (steamrt64) | intel | documented: `libdl libm libpthread libc` + `ld-linux-x86-64.so.2` | **2.30** max (`readelf -V`) | `/EXT/STEAM` | no (lane 2 commits ahead) |
| `steam-proton` (Wine) | intel | not measurable; whole closure audits ≤ 2.31 | ≤ 2.31 | `/CP/WINE` | no |
| `google-chrome` | amd64 + arm64 | **39** external `DT_NEEDED` DSOs + GTK3/NSS/D-Bus/Fontconfig closure | **2.25** max (measured) | `/opt/google/chrome` | no (Google's `.deb`) |

Two consequences for packaging:

1. **Two glibc generations must coexist.** The 2.31 pin (`/LIB64`, `/lib/x86_64-linux-gnu`) serves
   every hand-ported compat payload; the Debian 13 rootfs (2.41) serves Chrome and the `apt`/`dpkg`
   userland. They must not be mixed: Chrome on 2.31 fails at `ld.so`, and a 2.31-built DSO inside
   the Debian namespace resolves against the wrong libc (`docs/chrome-plan.md:109-113`).
2. **`DT_NEEDED` cannot be CI-checked for the payloads that matter** until those payloads are
   fetched. The plan already anticipates this: `verify.py` is supposed to refuse a package whose
   `DT_NEEDED` resolves outside the pin (`docs/pkg-repo-plan.md:231`). That check has nothing to
   read today.

### 7.1 soname → Debian binary package

The task of turning a `DT_NEEDED` into a `Depends:` line needs this mapping. Two groups, with
different confidence:

**(a) The sonames HobbyOS shims or pins itself.** These are the rows a HobbyOS package would
*not* pull from Debian — but the Debian name is what an Ubuntu-sourced fallback would use
(`docs/pkg-repo-plan.md:166-174`). Verify any row with `dpkg -S <soname>` in the guest before
putting it in a `Depends:`; the mapping is standard, not measured here.

| soname | Debian package | shipped by HobbyOS as |
|---|---|---|
| `ld-linux-x86-64.so.2`, `libc.so.6`, `libm.so.6`, `libpthread.so.0`, `libdl.so.2`, `librt.so.1` | **libc6** (`libm`/`libpthread`/`libdl`/`librt` are all inside libc6) | `hobbyos-glibc231` pin |
| `libgcc_s.so.1` | **libgcc-s1** (was `libgcc1` before bullseye) | `hobbyos-glibc231` pin, from `libc6`'s sibling `libgcc-s1_10.5.0` (`docs/cp-pins.md:62`) |
| `libX11.so.6` | **libx11-6** | `hobbyos-xcompat` shim |
| `libXi.so.6` | **libxi6** | `hobbyos-xcompat` shim |
| `libGL.so.1` | **libgl1** | `hobbyos-mesa` |
| `libGLX.so.0` | **libglx0** (from libglvnd) | `hobbyos-mesa`, as a second copy of libGL |
| `libasound.so.2` | **libasound2** — on Debian 13 the real package is `libasound2t64`, which `Provides: libasound2` (`docs/chrome-arm64-abi.md:95`) | `hobbyos-xcompat` shim |
| `libpulse.so.0`, `libpulse-simple.so.0` | **libpulse0** | `hobbyos-xcompat` shim (both sonames from one source) |
| `libudev.so.1` | **libudev1** | `hobbyos-xcompat` shim |
| `libz.so.1` | **zlib1g** | staged from a 2.31-era distro for Mono (`tools/rw/mkdisk-rimworld.sh:160-190`) |
| `libstdc++.so.6` | **libstdc++6** | same |

**(b) Chrome's closure.** Chrome's own `Depends:` line names the packages; the soname list is the
39-entry `DT_NEEDED` set measured from the binary. Both are recorded in
`docs/chrome-evidence-x64.md` — the `Depends:` at `:94`, the sonames at `:145`. Mapping the two:

| Debian package (from Chrome's Depends) | sonames it satisfies |
|---|---|
| `libc6 (>= 2.25)` | `libc.so.6`, `libm.so.6`, `libdl.so.2`, `libpthread.so.0`, `ld-linux-x86-64.so.2` |
| `libgcc-s1` (not named; pulled in by libstdc++6) | `libgcc_s.so.1` |
| `libstdc++6` | `libstdc++.so.6` |
| `libx11-6` | `libX11.so.6` |
| `libxcb1` | `libxcb.so.1` |
| `libxcomposite1` / `libxdamage1` / `libxext6` / `libxfixes3` / `libxrandr2` | `libXcomposite.so.1`, `libXdamage.so.1`, `libXext.so.6`, `libXfixes.so.3`, `libXrandr.so.2` |
| `libxkbcommon0` | `libxkbcommon.so.0` |
| `libgtk-3-0` | pulls `libatk1.0-0` (`libatk-1.0.so.0`), `libatk-bridge2.0-0` (`libatk-bridge-2.0.so.0`), `libatspi2.0-0` (`libatspi.so.0`), `libcairo2` (`libcairo.so.2`), `libpango-1.0-0` (`libpango-1.0.so.0`) |
| `libglib2.0-0` | `libglib-2.0.so.0`, `libgio-2.0.so.0`, `libgobject-2.0.so.0` |
| `libnspr4` / `libnss3` | `libnspr4.so`, `libnss3.so`, `libnssutil3.so`, `libsmime3.so` |
| `libdbus-1-3` | `libdbus-1.so.3` |
| `libexpat1` | `libexpat.so.1` |
| `libgbm1` | `libgbm.so.1` |
| `libcups2` | `libcups.so.2` |
| `libasound2` | `libasound.so.2` |
| `libudev1` | `libudev.so.1` |
| `libvulkan1` | (dlopen'ed, not in the DT_NEEDED set) |
| `libQt5Core.so.5` / `libQt6Core.so.6` and their Gui/Widgets siblings | optional Qt shims; Debian `libqt5core5a`/`libqt5gui5`/`libqt5widgets5`, `libqt6core6`/`libqt6gui6`/`libqt6widgets6`. Not needed for the Chrome UI itself |

The practical consequence: a HobbyOS `Depends:` on the shim side should name **HobbyOS**
packages (`hobbyos-xcompat`, `hobbyos-glibc231`), never these Debian names — the Debian names are
what `verify.py` should map *to* when it has to explain an unresolved soname.

---

## 8. Constraints every package must respect

These are the places where a technically-correct `.deb` still produces a broken image.

| # | constraint | evidence | what it means for packaging |
|---|---|---|---|
| 1 | **1 MiB flat-loader cap** | `MAX_PROGRAM_SIZE 0x100000`, `src/include/process.h:126`; used at `src/kernel/program_loader.c:1663` | classic `.BIN` payloads must stay under 1 MiB. `DOOM.BIN` is at 918 KiB — 10% of headroom left. Above the cap the binary only loads if the process has an address space (128 MiB `USER_IMG_SIZE`, `src/include/vm.h:45`) |
| 2 | **`/APPS` is not scanned** | `src/user/desktop.c:1032` scans `/`, `:1038-1048` scans `/GAMES`; no `/APPS` string under `src/` | the plan's `→ /APPS` destinations (`docs/pkg-repo-plan.md:214`) are proposals. Installing there today makes an app invisible in the menu. Either land the desktop scan first or install to `/` (8.3 names) |
| 3 | **games live at `/`, not `/GAMES`** | `Makefile:3440-3452,3475` vs `:3194` | only `XNIBBLER.BIN` and `SDLTEST.ELF` are in `/GAMES` today. `games_scan.c:84` reads `/GAMES`, so a package installing only there works for *nothing* currently shipped |
| 4 | **FAT16 8.3 names** | `docs/pkg-repo-plan.md:229`; `docs/gnu-ports.md:231-241` (the `EXPANDTEST.BIN` incident) | payload names must be ≤ 8.3 uppercase at the FAT root; long names are written as VFAT LFNs that the kernel's FAT reader does not match. This is why `TAILGNU.BIN`, `MILLIPED.BIN`, `PRB`-style names exist |
| 5 | **FAT has no modes and no symlinks** | `docs/pkg-repo-plan.md:230`; `tools/mesa/stage.sh:14-16` (two copies because no symlinks) | `mode` in the manifests is advisory on FAT. Anything needing `04755` (chrome-sandbox) or a symlink (`/dev/fd`) requires the ext2/ext4 root |
| 6 | **FHS paths exist only on ext2/ext4 roots** | `tools/chrome/mk_chrome_disk.py:5-14` injects native files into a Debian ext2 image; FAT16 roots have no `/usr`, `/lib64` | Linux-ABI packages are ext-root-only. Native packages are the only ones that can install onto a FAT image |
| 7 | **32 KiB FAT clusters** | `Makefile:3159-3164` (mkfs.fat picks 32 KiB at 1 GiB) | every file occupies whole clusters: a 53 KiB binary costs 64 KiB on disk (~+20%), and the 83 native payload files together lose about **1.4 MiB** to slack (computed from the sizes in table A). Relevant for `Installed-Size` honesty, not correctness |
| 8 | **`DYN/` override** | `Makefile:3551-3555`; `tools/dyn-programs.txt` | see §6.2 — a converted program needs `/LDHOBBY.SO` |

---

## 9. What is NOT packaged, and why

| excluded | why | evidence |
|---|---|---|
| kernel `hobbyos.bin` / `hobbyos.elf` | it *is* the OS; a package cannot replace the running kernel, and `apt` must never be allowed to try (the plan's blocklist covers `linux-image`/`grub`/`shim`, `docs/pkg-repo-plan.md:177`) | `Makefile:3222-3238` stages it into `/boot` |
| bootloader `BOOTX64.EFI` / `BOOTAA64.EFI`, `limine.conf` | firmware/boot path, not userland; a bad package bricks the box | `Makefile:3213-3231` |
| `SH.BIN`, `DESKTOP.BIN`, `CONSOLE.BIN` | required to reach a shell/desktop — the plan's own rule | `src/kernel/main.c:687,1343,1353`; `src/user/desktop.c:936` |
| `libc.a`, `libcxx.a`, `crt0.o` | static link inputs, compiled into every `.BIN`; shipping them as a package would imply a dev sysroot this tree does not stage | `Makefile:1554`; every `$(LD) … $(OBJ_DIR)/libc.a` rule |
| `/TERMINFO/h/hbterm` | staged by the base recipe for **every** disk when the X11 stage exists, so it is base-image content, not a package's | `Makefile:3413-3419` |
| `/CERTS/CA.PEM` | packaged with the browser (it is *its* TLS trust store), but it is staged unconditionally today | `Makefile:3176-3181` |
| 83 test / probe / smoke binaries | they exist to prove the OS, not to be used; the task excludes `*_test`/`*_T`/`*_t`. Includes `BIG.BIN` (28.8 MiB of test payload), `CXX_T.BIN` (627 KiB), `SQLTEST.BIN` (757 KiB), `TORTURE.BIN`, `STRESS.BIN` and every `*TEST.BIN` | table A's excluded set; `Makefile:3269-3431` |
| `MONITOR_TEST.BIN`, `APPS_T.BIN`, `EDITOR_T.BIN`, `PONG_T.BIN`, `DIALOG_T.BIN`, `FILEDIAL.BIN` | GUI acceptance harnesses that are also staged on every disk. They are tests even though they look like apps | `Makefile:3295-3298,3513` |
| Debian 13 rootfs (432 packages) | it *is* the Linux-ABI base, built by `tools/chrome/mk_debian13_rootfs.sh`; re-packaging it would duplicate `dpkg`'s own database. Recorded in the JSON as the `debian13-rootfs` node so Chrome's edge is not dangling | `docs/pkg-repo-plan.md:24-26`; `docs/chrome-plan.md:22` |
| Google Chrome | Google's package, Google's version, Google's maintainer scripts. We consume it, we do not rebuild it | `docs/chrome-acceptance-report.md:7,20` |
| RimWorld / Steam / Proton game payloads | proprietary, explicitly forbidden from entering the repo | `tools/rw/mkdisk-rimworld.sh:12-15,236-240` |
| 116 host-side probe/harness sources (`linux_probe_*.c`, `rw*.c`, `gl_*.c`, `*probe.c`) | ABI probes and lane harnesses, not user-facing programs; most have no `.BIN` rule at all, and those that do produce test binaries | `src/user/` listing (glob count); `tools/linux-abi/` |
| `tests/fixtures/**` | test vectors (`E2E.TXT`, LFN fixtures, ELF fixtures); several are staged only to make a test pass | `Makefile:3210-3211,3394-3402` |
| `obj/selfhost/dist-staging` sources | build inputs for the toolchain package, not a payload of their own | `tools/selfhost-stage.sh:142-153` |

---

## 10. What could not be classified, and why

Nothing in the tree is left unclassified, but ten items carry an explicit uncertainty. They are
listed here rather than buried in the notes:

1. **`VLC.BIN`** — built (`third_party/vlc/build/arm/VLC.BIN`, 22.5 MiB) but referenced by no
   staging line and no disk mode. Is it intentionally unshipped, or is the staging line missing?
   The inventory packages it as `hobbyos-vlc` and flags it; it cannot be smoke-tested until
   somebody decides.
2. **`XFILES.BIN` / `XDEPTH8.BIN`** — only the intel artefacts exist here, but the build script
   builds them for any arch. Recorded as `both` with that caveat; if the arm stage really skips
   them, the package's arch field is wrong for those two files.
3. **`hobbyos-glibc231` size** — the pin lives outside the repo (`$GLIBC231`), so no byte count is
   claimed. The seven sonames and their two install trees are certain; the size is not.
4. **`hobbyos-jdk` size** — only `lib/modules` has a documented size (140 MiB). The rest of the
   tree is not in this checkout (`third_party/jdk-27` is a symlink into an empty operator cache).
5. **`hobbyos-mesa` size** — the only basis is the stage script's own comment, *'20 MB twice'*. No
   `obj/mesa/` exists to measure.
6. **`doom-linux` size / `DT_NEEDED`** — `obj/doom-linux/doom10.elf` is absent; only the 68 KiB
   launcher is measured.
7. **`rimworld`, `steam-proton`, `steam`, `google-chrome` sizes** — documented figures (806 MB,
   202 MiB, 2.2 GB, 286 MiB), not measured here. `steam` additionally comes from a commit that is
   not in this lane's base.
8. **`hobbyos-archive-keyring`** — the payload paths are the plan's proposal
   (`docs/pkg-repo-plan.md:87-96`); no keyring, `.sources`, `apt.conf.d` or `preferences.d` file
   exists in `tools/pkg/` yet, so the package cannot be built and its size is `unbuilt`.
9. **`MONITOR.BIN`** — a real CLI utility (`src/user/monitor.c` prints ten sysinfo samples) that is
   *also* the subject of `MONITORT.BIN`. Classified as a utility; if the intent was test-only, it
   should move to the excluded set.
10. **`sqlite`** — there is no SQLite *program*: it is a static library (`sqlite3.o` +
    `sqlite_os.o`, 4.2 MiB) linked into `SQLTEST.BIN` and into every LibreOffice app. It is
    recorded as a `library` package with no runtime file because there is nothing to install; a
    real `-dev` package would need the `.a`, which the tree never stages.

Two smaller judgement calls, recorded for the record: `CONSOLE.BIN` is counted **core** because it
is the only graphical shell surface (a purist could argue the serial console suffices), and
`hobbyos-fsck` is counted **optional** although every ext4-root image needs it before first boot —
if anything in this inventory belongs in `hobbyos-base`, it is that.

---

## 11. What the next lane should do with this

1. **Land the `/APPS` scan before anything installs there** (constraint 2). Until then, native
   `.BIN` packages must install 8.3 names at `/`.
2. **Decide the `DYN/` question** (§6.2) before the first `.deb` is built, because it changes the
   dependency graph of every CLI package.
3. **Fetch the Linux-ABI payloads into a gate tree** so `verify.py` can read real `DT_NEEDED`
   (§7). Today nine of the ten compat rows are documented or unbuilt rather than measured;
   only the SDLTEST.ELF smoke title could be read here.
4. **Do not repackage Chrome, RimWorld, Steam or Proton.** They are external payloads; the
   packaging tool should grow a `fetch:` manifest kind for them rather than a `.deb` that pretends
   to own the bytes.
5. **Re-run this inventory on the `intel` build** once `obj/intel` is populated; the arm64 sizes
   are a good proxy but not the shipping numbers for x86_64.
