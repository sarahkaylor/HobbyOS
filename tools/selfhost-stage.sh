#!/usr/bin/env bash
#
# selfhost-stage.sh — stage the in-OS build payload into a FAT16 disk image.
#
# HOST-side tool for the HobbyOS self-hosting program (lane L5, wave 1).  It
# copies the payload that the in-OS toolchain needs (frozen interface F2) into
# /SRC on a FAT16 image, using mtools (mcopy -s for recursive/creates dirs,
# mmd for directories).  It is idempotent: with -f it replaces an existing /SRC.
#
# Usage:
#   tools/selfhost-stage.sh [-f] [image]
#     -f      force: replace any existing /SRC on the image (recursive delete
#             + fresh copy).  Without -f, an image that already has /SRC is
#             left untouched and the script aborts.
#     image   FAT16 image path (default: disk.img).  Must exist and be a
#             formatted FAT filesystem (e.g. created with mkfs.fat -F 16).
#   tools/selfhost-stage.sh --tools [-f] [image]
#     [v3+v5] stage ONLY the in-OS toolchain to /TOOLS (frozen F1 layout:
#     /TOOLS/{CLANG.BIN, LLD.BIN, LLVMAR.BIN, OBJCOPY.BIN, MAKE.BIN,
#     MCOPY.BIN, MDEL.BIN, MMD.BIN, MKFSFAT.BIN, SH.BIN, RM.BIN, TAR.BIN}
#     + /TOOLS/RESDIR/include/**)
#     and leave /SRC untouched.  With -f the existing /TOOLS tree is deleted
#     first; without it, files are overwritten in place (-o).  The disk.img
#     recipe invokes this variant; the SELFHOST harness keeps staging /SRC in
#     its own -f run, so the two payloads never clobber each other.
#     [v5] the LLVM distribution ELFs (clang-21, lld, llvm-ar, llvm-objcopy)
#     are converted at STAGE TIME to FLAT .bin images via the host
#     llvm-objcopy -O binary (the M2 step) — the in-OS loader executes a flat
#     .bin at file offset 0 with entry == USER_IMG_BASE, so a raw ELF executes
#     its \x7fELF header and faults instantly (w4-clang b1).  Each ELF is
#     sanity-checked (e_entry == 0x1000000000 == first PT_LOAD p_vaddr, flat
#     head == ELF first-LOAD content) before staging; an already-flat tool is
#     skipped cleanly.  See stage_tools() elf_flat().
#   tools/selfhost-stage.sh --src [-f] [image]
#     [v4] stage ONLY the BUILD-REQUIRED source subset to /SRC — the kernel
#     sources, shared headers, libc (for the future in-OS libc rebuild), the
#     acceptance user set, Makefile.hobbyos, the limine/EFI boot assets the
#     in-OS S2/S3 disk recipe needs, the carried host build products
#     (libc.a + DESKTOP/CONSOLE/SH for the S5 desktop-path OUT.IMG layout),
#     and SELFHOST.RUN + SELFHOST.SH.  Pre-creates /SRC/obj/arm + /SRC/bin
#     (single-level FAT mkdir; MKDIR.BIN fails on EEXIST so the in-OS
#     recipes never mkdir them).  ~4 MiB, vs 28.7 MiB for the full payload.
#     Source of the LLVM tools: obj/selfhost/dist-staging (override with
#     DIST_STAGING=<path>); the ported tools come from obj/arm/*.bin
#     (override per-tool with the same names as the Makefile vars).
#     Absent staging is a WARNING + skip, not a failure — the M2 install
#     recipe owns producing dist-staging, and trees without it must still
#     build a bootable disk.img.
#
# Payload (frozen F2 shape, refined with measurements from the workstation
# tree on 2026-10-14 — see docs/selfhost/acceptance.md §2; wave-2 additions
# marked [v2]):
#   /SRC/src/**                   615 files, 22.33 MiB   (real source tree, AD-11)
#   /SRC/Makefile.hobbyos         (optional — absent today, warned if missing)
#   /SRC/tools/**                  26 files, 0.37 MiB   (small host-side tools)
#   /SRC/bootloader/BOOTAA64.EFI   (1 file, 308 KiB — the only EFI the in-OS
#                                   disk recipe mounts; other arch EFIs are not
#                                   part of the ARM acceptance)
#   /SRC/limine.conf               (template, copied verbatim from the Makefile
#                                   arm branch, Makefile:1763-1768)
#   /SRC/third_party/libcxx-21.1.8/src/llvm-project-21.1.8.src/libcxx/include/**
#                                  (C++ include subset; 1681 files, 11.72 MiB;
#                                   AD-9 freeze — DEFAULT OFF (STAGE_LIBCXX=0):
#                                   no acceptance-set TU is C++, re-enable with
#                                   STAGE_LIBCXX=1 when a C++ TU enters the
#                                   in-OS user set)
#   /SRC/SELFHOST.RUN              [v2] the in-OS build driver script
#                                  (src/user/selfhost/SELFHOST.RUN)
#   /SRC/SELFHOST.SH               [v4] the in-OS cwd wrapper the RUN stages
#                                  invoke (`sh /SRC/SELFHOST.SH <target>`)
#   /SELFHOST.BIN                  [v2] the in-OS build driver binary
#                                  (obj/arm/selfhost.bin by default; override
#                                  with SELFHOST_BIN=<path>.  Skipped with a
#                                  WARNING when not built yet)
#   /tmp                           [v2] base dir ensured on the image
#
# Output: a size report (mdir totals | files | bytes) and an informational
# count of payload entries whose basenames exceed FAT 8.3 (informational for
# F8; long names are written for real — LFN is proven, lane L3).
#
# Exits non-zero on any mcopy/mmd failure.
#
# HOST script — bash is fine, but keep it shell-conservative.

set -u

# GNU stat -c%s vs BSD/macOS stat -f%z (same helper as third_party/icu-78.3
# build-host.sh and third_party/webkit-hobbyos/build.sh).
size_of() { if [ "$(uname -s)" = "Darwin" ]; then stat -f%z "$1"; else stat -c%s "$1"; fi; }

# The Makefile hardcodes the Homebrew LLVM bin dir on macOS (CC/OBJCOPY/AR
# at /opt/homebrew/opt/llvm/bin) but that dir is not necessarily on PATH;
# prepend it so host `llvm-objcopy` is found for the ELF->flat conversion.
# On Linux the tools are expected on PATH, as in the Makefile's linux branch.
case "$(uname -s)" in
  Darwin)
    if [ -d /opt/homebrew/opt/llvm/bin ] && ! printf ':%s:' "$PATH" | grep -q ":/opt/homebrew/opt/llvm/bin:"; then
      PATH="/opt/homebrew/opt/llvm/bin:$PATH"
      export PATH
    fi
    ;;
esac

# GNU du -sb vs BSD/macOS du -sk (*1024).  Allocated-vs-apparent slight
# difference is irrelevant — the value only feeds the informational size
# report.  macOS can emit one line per mount, so sum the lines.
size_dir_bytes() {
  if [ "$(uname -s)" = "Darwin" ]; then du -sk "$1" | awk '{s+=$1} END {printf "%d", s*1024}'
  else du -sb "$1" | awk 'END {printf "%d", $1}'; fi
}

IMAGE="disk.img"
FORCE=0
MODE="payload"   # payload (default) | tools (--tools; /TOOLS only) | src (--src; /SRC build subset)
if [ "${1:-}" = "--tools" ]; then
  MODE="tools"
  shift || true
elif [ "${1:-}" = "--src" ]; then
  MODE="src"
  shift || true
fi
if [ "${1:-}" = "-f" ]; then
  FORCE=1
  IMAGE="${2:-disk.img}"
elif [ -n "${1:-}" ]; then
  IMAGE="$1"
fi

# Payload root = repo root (this script lives in tools/).
REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$REPO_ROOT"

LIBCXX_INC="${LIBCXX_INC_DIR:-third_party/libcxx-21.1.8/src/llvm-project-21.1.8.src/libcxx/include}"
# AD-9 freeze (w4-src, wave 4): STAGE_LIBCXX defaults to OFF (0).  Evidence:
# every TU the S0..S3 in-OS path compiles is C — check/kernel are C+asm, and
# the acceptance user set (HELLO SH LS CAT) plus DESKTOP (C, src/user/
# desktop.c, built with USER_CFLAGS) never touch the libcxx include tree;
# only CXX_LIBCXX_USER_FLAGS programs outside the acceptance set (browser/
# ICU/libcxx tiers) would.  Re-enable with STAGE_LIBCXX=1 when a C++ TU
# enters the in-OS user set (then both modes stage the subset below).
STAGE_LIBCXX="${STAGE_LIBCXX:-0}"
# [v3] Sources for the /TOOLS toolchain staging (--tools): the wave-2 LLVM
# distribution staging, and the ported build tools from obj/arm.
# Default search order: the build-tree staging (obj/...), then the
# persistent copy under third_party that SURVIVES `make clean` (which
# removes obj/).  An explicit DIST_STAGING=<path> overrides both.
if [ -z "${DIST_STAGING:-}" ]; then
  if [ -f obj/selfhost/dist-staging/usr/local/bin/clang-21 ]; then
    DIST_STAGING="obj/selfhost/dist-staging"
  elif [ -f third_party/llvm-21.1.8/dist-staging/usr/local/bin/clang-21 ]; then
    DIST_STAGING="third_party/llvm-21.1.8/dist-staging"
  else
    DIST_STAGING="obj/selfhost/dist-staging"
  fi
fi
RESDIR_SRC="$DIST_STAGING/usr/local/lib/clang/21/include"
TOOL_SPLIT=" "  # list below

fail() { echo "selfhost-stage: ERROR: $*" >&2; exit 1; }
warn() { echo "selfhost-stage: WARNING: $*" >&2; }

STAGE_IS_DIR=0
if [ -d "$IMAGE" ]; then
  STAGE_IS_DIR=1
  _stg_map() {
    local p="${1#::}"
    p="${p#/}"
    p="${p%/.}"
    printf '%s/%s' "$IMAGE" "$p"
  }
  mdir() {
    local rec=0 tgt=""
    while [ $# -gt 0 ]; do
      case "$1" in
        -i) shift 2 ;;
        -/) rec=1; shift ;;
        -*) shift ;;
        *) tgt="$1"; shift ;;
      esac
    done
    local p; p="$(_stg_map "$tgt")"
    [ -e "$p" ] || return 1
    if [ "$rec" -eq 1 ]; then
      find "$p" -type f 2>/dev/null
    else
      ls -la "$p" 2>/dev/null
    fi
  }
  mmd() {
    local args=()
    while [ $# -gt 0 ]; do
      case "$1" in
        -i) shift 2 ;;
        -*) shift ;;
        *) args+=("$1"); shift ;;
      esac
    done
    for a in "${args[@]}"; do
      mkdir -p "$(_stg_map "$a")" || return 1
    done
  }
  mdeltree() {
    local args=()
    while [ $# -gt 0 ]; do
      case "$1" in
        -i) shift 2 ;;
        -*) shift ;;
        *) args+=("$1"); shift ;;
      esac
    done
    for a in "${args[@]}"; do
      rm -rf "$(_stg_map "$a")" || return 1
    done
  }
  mcopy() {
    local rec=0 args=()
    while [ $# -gt 0 ]; do
      case "$1" in
        -i) shift 2 ;;
        -s) rec=1; shift ;;
        -o|-n|-m|-Q) shift ;;
        *) args+=("$1"); shift ;;
      esac
    done
    local n=${#args[@]}
    local dst="${args[$((n-1))]}"
    local dpath; dpath="$(_stg_map "$dst")"
    if [ "${args[0]}" = "-" ]; then
      mkdir -p "$(dirname "$dpath")"
      cat > "$dpath"
      return $?
    fi
    local i=0
    while [ "$i" -lt $((n - 1)) ]; do
      local src="${args[$i]}"
      if [ "$rec" -eq 1 ] || [ "${dst%/}" != "$dst" ] || [ "${dst%/.}" != "$dst" ]; then
        mkdir -p "$dpath"
        cp -R "$src" "$dpath/" || return 1
      else
        mkdir -p "$(dirname "$dpath")"
        cp -f "$src" "$dpath" || return 1
      fi
      i=$((i + 1))
    done
  }
fi

# mmkdir_p — create a directory path on the image one component at a time
# (mtools 4.x mmd does not create parent dirs, and mcopy will not create the
# destination's parent chain either).
mmkdir_p() {
  local p="$1" cur="" comp
  p="${p#::}"
  while [ -n "$p" ]; do
    p="${p#/}"
    comp="${p%%/*}"
    [ -z "$comp" ] && break
    cur="$cur/$comp"
    if ! mdir -i "$IMAGE" "$cur" >/dev/null 2>&1; then
      mmd -i "$IMAGE" "$cur" || { echo "mmd failed: $cur" >&2; return 1; }
    fi
    p="${p#$comp}"
  done
  return 0
}

# ---- [v5] FLAT .bin conversion (the M2 step, now in the staging pipeline) ----
# The in-OS loader executes a flat .bin at file offset 0 with entry ==
# USER_IMG_BASE (0x1000000000) — it does NOT parse ELF.  The LLVM
# distribution tools are raw aarch64-none-elf ELF (entry == first PT_LOAD
# vaddr == 0x1000000000, but FILE offset 0 holds the ELF header), so a raw
# ELF staged as .BIN executes "\x7fELF" and faults on entry (lane w4-clang,
# docs/selfhost/lanes/w4-clang-report.json b1, serial EC=0 at
# ELR=0x1000000000).  w4-clang PROVED the fix: llvm-objcopy -O binary of the
# same clang runs in-OS printing its full version banner (94 MB flat, pages
# prefetched, exit 0).  This block makes that conversion a function of the
# --tools staging so a normal `make disk.img` yields a RUNNABLE /TOOLS.
#
# Sanity checks (llvm-objcopy -O binary is silent about ill-formed input, so
# we verify the contract the loader depends on):
#   * the source must be an ELF (magic 7f 45 4c 46) — anything else is
#     already flat (ported obj/arm/*.bin) and is skipped cleanly;
#   * e_entry must equal USER_IMG_BASE (0x1000000000);
#   * the FIRST PT_LOAD p_vaddr must equal e_entry (so flat offset 0 IS
#     _start — the loader's entry-at-0 contract);
#   * after conversion, the flat image head (64 B) must be byte-identical
#     to the ELF's first-LOAD file content (w4-clang's verified invariant:
#     flat[0] == ELF[file offset 0x10000]).
# Any check failure aborts the staging (a broken toolchain must not land
# silently on the image).
USER_IMG_BASE="0x0000001000000000"

# le64 <file> <offset> — 8 little-endian bytes as 0x%016x (ELF field reader).
# NOTE: macOS od splits -tu1 output across lines, so `awk` would otherwise run
# once per byte and concatenate repeated values (0x00b70x0000) — merge lines
# (and -v to stop od collapsing repeats) so the body runs on ONE record.
le64() { od -An -v -tu1 -j "$2" -N8 "$1" | tr '\n' ' ' | awk '{ v=0; for (i=1; i<=NF; i++) v += $i * 256^(i-1); printf "0x%016x", v }'; }
# le32 <file> <offset> — 4 little-endian bytes as 0x%08x
le32() { od -An -v -tu1 -j "$2" -N4 "$1" | tr '\n' ' ' | awk '{ v=0; for (i=1; i<=NF; i++) v += $i * 256^(i-1); printf "0x%08x", v }'; }
# le16 <file> <offset> — 2 little-endian bytes as 0x%04x
le16() { od -An -v -tu1 -j "$2" -N2 "$1" | tr '\n' ' ' | awk '{ v=0; for (i=1; i<=NF; i++) v += $i * 256^(i-1); printf "0x%04x", v }'; }

# elf_flat <elf> <flat> — convert an ELF tool to a flat image in place via
# llvm-objcopy -O binary, returning 0 (converted), 1 (not an ELF — already
# flat, skip), or 2 (ELF but a sanity check failed; message on stderr).
elf_flat() {
  local elf="$1" flat="$2" magic
  magic="$(od -An -tx1 -N4 "$elf" | tr -d ' \n')"
  # ELF magic + 64-bit class (EI_CLASS, byte 4 = 2) + e_machine=EM_AARCH64 (0x00b7)
  [ "$magic" = "7f454c46" ] && [ "$(od -An -tu1 -j 4 -N1 "$elf" | tr -d ' ')" = "2" ] && \
    [ "$(le16 "$elf" 0x12)" = "0x00b7" ] || {
    echo "elf_flat: $elf is not a 64-bit AArch64 ELF (magic=$magic) — skipping flat conversion" >&2
    return 1
  }
  command -v llvm-objcopy >/dev/null 2>&1 || {
    echo "elf_flat: llvm-objcopy not found on HOST — cannot convert $elf to flat .bin (M2 step)" >&2
    return 2
  }
  local entry phoff phentsize phnum i off ptype poff pvaddr
  entry="$(le64 "$elf" 0x18)"
  [ "$entry" = "$USER_IMG_BASE" ] || {
    echo "elf_flat: $elf e_entry=$entry != $USER_IMG_BASE (loader entry-at-0 contract)" >&2
    return 2
  }
  phoff="$(le64 "$elf" 0x20)"; phoff=$((phoff))
  phentsize="$(le32 "$elf" 0x36)"; phentsize=$((phentsize))
  phnum="$(le32 "$elf" 0x38)"; phnum=$((phnum))
  poff=""; pvaddr=""
  i=0
  while [ "$i" -lt "$phnum" ]; do
    off=$((phoff + i*phentsize))
    if [ "$(le32 "$elf" "$off")" = "0x00000001" ]; then   # PT_LOAD
      pvaddr="$(le64 "$elf" $((off+16)))"
      if [ "$pvaddr" != "$entry" ]; then
        echo "elf_flat: $elf first PT_LOAD vaddr=$pvaddr != e_entry=$entry (flat image would not start at _start)" >&2
        return 2
      fi
      poff="$(le64 "$elf" $((off+8)))"; poff=$((poff))
      break
    fi
    i=$((i+1))
  done
  [ -n "$poff" ] || { echo "elf_flat: $elf has no PT_LOAD — cannot flat-convert" >&2; return 2; }
  if ! llvm-objcopy -O binary "$elf" "$flat"; then
    echo "elf_flat: llvm-objcopy -O binary failed on $elf" >&2
    return 2
  fi
  # flat head (64 B) must match the ELF's first-LOAD file content
  local head_elf head_flat
  head_elf="$(mktemp)"; head_flat="$(mktemp)"
  dd if="$elf" bs=1 skip="$poff" count=64 2>/dev/null > "$head_elf"
  dd if="$flat" bs=1 count=64 2>/dev/null > "$head_flat"
  if ! cmp -s "$head_elf" "$head_flat"; then
    echo "elf_flat: $elf flat head != ELF first-LOAD content (offset $poff) — conversion broken" >&2
    rm -f "$head_elf" "$head_flat"
    return 2
  fi
  rm -f "$head_elf" "$head_flat"
  return 0
}

# ---- [v3] /TOOLS toolchain staging (--tools; frozen F1 layout) ----
# The in-OS build tools on the startup image: /TOOLS/{CLANG.BIN, LLD.BIN,
# LLVMAR.BIN, OBJCOPY.BIN, MAKE.BIN, MCOPY.BIN, MDEL.BIN, MMD.BIN,
# MKFSFAT.BIN} + /TOOLS/RESDIR/include/** (clang builtin headers, staged
# FAITHFULLY with long names — F8 decision: LFN covers them, see
# docs/selfhost/llvm-bootstrap.md §6.2).  The LLVM binaries are staged as the
# raw aarch64-none-elf ELF install-distribution outputs for now; M2 replaces
# them with stripped flat .bin images under the SAME frozen names.  Runs
# standalone (--tools) so the disk.img recipe and the SELFHOST harness stage
# /TOOLS and /SRC independently.
stage_tools() {
  local n=0 total_bytes=0
  echo "selfhost-stage: staging in-OS toolchain to ::/TOOLS (F1 layout)"
  if [ "$FORCE" -eq 1 ] && mdir -i "$IMAGE" ::/TOOLS >/dev/null 2>&1; then
    echo "selfhost-stage: replacing existing ::/TOOLS on $IMAGE"
    mdeltree -i "$IMAGE" ::/TOOLS 2>/dev/null || fail "could not delete existing /TOOLS (mdeltree)"
  fi
  mmkdir_p "::/TOOLS" || fail "mmkdir_p ::/TOOLS"

  # LLVM distribution tools (skip-with-warning when the M2 staging is absent).
  # [v5] every ELF here is converted at stage time to a FLAT .bin via the
  # host llvm-objcopy -O binary (elf_flat above, with sanity checks) — the
  # M2 step previously recorded as pending.  The frozen /TOOLS names are
  # unchanged; only the staged content is now runnable in-OS.  Already-flat
  # sources (not ELF) are skipped cleanly and copied verbatim.
  if [ -f "$DIST_STAGING/usr/local/bin/clang-21" ]; then
    local flatdir
    flatdir="$(mktemp -d)" || fail "mktemp for flat conversion"
    stage_flat() {  # stage_flat <elf> <flatname>  — convert-if-ELF then mcopy
      local elf="$1" fname="$2" flat fl
      flat="$flatdir/$fname"
      if elf_flat "$elf" "$flat"; then
        fl=converted
      elif [ $? -eq 1 ]; then
        fl=flat-copy; cp "$elf" "$flat"
      else
        rm -rf "$flatdir"; fail "flat conversion of $elf failed (see messages above)"
      fi
      mcopy -o -i "$IMAGE" "$flat" "::/TOOLS/$fname" || { rm -rf "$flatdir"; fail "mcopy $fname"; }
      n=$((n + 1))
      total_bytes=$((total_bytes + $(size_of "$flat")))
      echo "selfhost-stage:   $fname <- $elf ($fl, $(size_of "$flat") B)"
    }
    stage_flat "$DIST_STAGING/usr/local/bin/clang-21"      CLANG.BIN
    stage_flat "$DIST_STAGING/usr/local/bin/lld"           LLD.BIN
    stage_flat "$DIST_STAGING/usr/local/bin/llvm-ar"       LLVMAR.BIN
    stage_flat "$DIST_STAGING/usr/local/bin/llvm-objcopy"  OBJCOPY.BIN
    rm -rf "$flatdir"
  else
    warn "/TOOLS toolchain not staged: LLVM distribution staging missing at $DIST_STAGING (build it per docs/selfhost/llvm-bootstrap.md §6 — install-distribution, or restore the persistent copy at third_party/llvm-21.1.8/dist-staging — see docs/selfhost/inos-build-kernel.md and .gitignore)"
  fi

  # Ported build tools — frozen 8.3 names.  The Makefile's own mcopy lines
  # put MCOPY/MDEL/MMD (and MAKE at ::/MAKE.BIN, MKFSFAT at ::/MKFSFAT.BIN)
  # on the image; these -o copies finish the F1 /TOOLS set, idempotently.
  mmkdir_p "::/TOOLS" || fail "mmkdir_p ::/TOOLS"
  local spec src dst
  for spec in "obj/arm/make.bin MAKE.BIN" "obj/arm/mcopy.bin MCOPY.BIN" \
              "obj/arm/mdel.bin MDEL.BIN"   "obj/arm/mmd.bin MMD.BIN" \
              "obj/arm/mkfsfat.bin MKFSFAT.BIN" "obj/arm/sh.bin SH.BIN" \
              "obj/arm/rm.bin RM.BIN" \
              "obj/arm/tar.bin TAR.BIN"; do
    src="${spec% *}"; dst="${spec#* }"
    if [ -f "$src" ]; then
      mcopy -o -i "$IMAGE" "$src" "::/TOOLS/$dst" || fail "mcopy ::/TOOLS/$dst"
      n=$((n + 1))
      total_bytes=$((total_bytes + $(size_of "$src")))
    else
      warn "tool not built ($src) — ::/TOOLS/$dst not staged (make $src)"
    fi
  done

  # Resource dir — faithful long-name tree incl. wrapper subdirs (272 files).
  if [ -d "$RESDIR_SRC" ]; then
    if [ "$FORCE" -eq 1 ] && mdir -i "$IMAGE" ::/TOOLS/RESDIR >/dev/null 2>&1; then
      mdeltree -i "$IMAGE" ::/TOOLS/RESDIR 2>/dev/null || fail "mdeltree ::/TOOLS/RESDIR"
    fi
    mmkdir_p "::/TOOLS/RESDIR" || fail "mmkdir_p ::/TOOLS/RESDIR"
    mcopy -s -o -i "$IMAGE" "$RESDIR_SRC" "::/TOOLS/RESDIR/./" || fail "mcopy RESDIR include tree"
    local cnt; cnt=$(find "$RESDIR_SRC" -type f | wc -l)
    n=$((n + cnt))
    total_bytes=$((total_bytes + $(size_dir_bytes "$RESDIR_SRC" | awk '{print $1}')))
  else
    warn "clang resource dir missing at $RESDIR_SRC — /TOOLS/RESDIR not staged (stage the LLVM distribution first)"
  fi

  echo "selfhost-stage: staged $n files, $total_bytes bytes into ::/TOOLS"
  echo "  --- ::/TOOLS (mdir) ---"
  mdir -i "$IMAGE" ::/TOOLS 2>&1 | tail -5
  echo "  --- ::/TOOLS/RESDIR/include count ---"
  mdir -i "$IMAGE" -/ ::/TOOLS/RESDIR/include 2>&1 | tail -3
}

# --tools: stage /TOOLS only and exit before any /SRC logic (the harness's
# own -f run owns /SRC; the two payloads are independent).
if [ "$MODE" = "tools" ]; then
  [ -e "$IMAGE" ] || fail "image not found: $IMAGE (create it, e.g. truncate -s 256M scratch.img && mkfs.fat -F 16 scratch.img)"
  if [ "$STAGE_IS_DIR" -eq 0 ]; then
    for t in mcopy mmd mdir mdeltree; do
      command -v "$t" >/dev/null 2>&1 || fail "required tool not found: $t"
    done
  fi
  stage_tools
  echo "selfhost-stage: done"
  exit 0
fi

if [ "$STAGE_IS_DIR" -eq 0 ]; then
  for t in mcopy mmd mdir mdeltree; do
    command -v "$t" >/dev/null 2>&1 || fail "required tool not found: $t"
  done
fi

[ -e "$IMAGE" ] || fail "image not found: $IMAGE (create it, e.g. truncate -s 256M scratch.img && mkfs.fat -F 16 scratch.img)"

# ---- does /SRC already exist? (mdir returns 0 even on empty, so probe the
# dir).  NOTE: the disk.img recipe pre-creates ::/src (the L3 LFN fixture
# dirs, Makefile 1865-1874) which IS the same FAT dir as /SRC — so --src
# mode must tolerate an existing /SRC and merge (mcopy -o) instead of
# failing or deleting the fixtures.  The default payload mode keeps its
# fail-without--f / delete-with--f contract. ----
if mdir -i "$IMAGE" ::/SRC >/dev/null 2>&1; then
  if [ "$FORCE" -ne 1 ] && [ "$MODE" != "src" ]; then
    fail "image '$IMAGE' already contains /SRC — pass -f to replace it (idempotent)"
  fi
  if [ "$FORCE" -eq 1 ]; then
    echo "selfhost-stage: replacing existing /SRC on $IMAGE"
    mdeltree -i "$IMAGE" ::/SRC 2>/dev/null || fail "could not delete existing /SRC (mdeltree)"
  fi
fi

# ---- payload sources (tolerate absence of the optional ones) ----
[ -d src ] || fail "no src/ at repo root ($REPO_ROOT) — run from the repo root"
[ -d tools ] || warn "tools/ missing — skipping payload tools/**"
[ -f bootloader/BOOTAA64.EFI ] || warn "bootloader/BOOTAA64.EFI missing — skipping"
[ -f Makefile.hobbyos ] || warn "Makefile.hobbyos absent (lands in a later wave) — staging without it"
if [ "$STAGE_LIBCXX" = "1" ]; then
  [ -d "$LIBCXX_INC" ] || warn "libcxx include subset missing — skipping C++ set (STAGE_LIBCXX=0 to silence)"
else
  echo "selfhost-stage: STAGE_LIBCXX=0 — skipping C++ libcxx include subset"
fi

# ---- dry-run 8.3 excess count + file/byte pre-count on the payload ----
# (basename violates 8.3 if the stem is >8 chars or the extension >3 chars)
count_83_excess() {
  find "$@" \( -type f -o -type l \) -printf '%f\n' 2>/dev/null | awk '
    {
      b=$0; e="";
      if (match(b, /\.[^.]*$/)) { e=substr(b, RSTART+1); b=substr(b, 1, RSTART-1) }
      if (length(b) > 8 || length(e) > 3) n++
    }
    END { print n+0 }'
}

payload_files=0
payload_bytes=0
add_payload() {  # add_payload <files> <bytes>  (0 when a count is unavailable)
  payload_files=$((payload_files + ${1:-0}))
  payload_bytes=$((payload_bytes + ${2:-0}))
}

# ---- stage the tree (payload mode; --src exits earlier, below) ----
if [ "$MODE" != "src" ]; then
  mmd -i "$IMAGE" ::/SRC || fail "mmd ::/SRC"
fi

copy_tree() {  # copy_tree <src-dir> <dest-parent-on-image> — copies the dir ITSELF (dir/<basename>)
  local src="$1" dst="$2"
  [ -d "$src" ] || return 0
  # mcopy -s <dir> <existing-dir/> copies the directory into the target as
  # <target>/<basename>; the ./ guard makes the directory-target explicit.
  mcopy -s -i "$IMAGE" "$src" "$dst/./" || { echo "mcopy failed for $src" >&2; return 1; }
  local cnt bytes
  cnt=$(find "$src" -type f | wc -l)
  bytes=$(size_dir_bytes "$src" | awk '{print $1}')
  add_payload "$cnt" "$bytes"
}

# ---- [v4] /SRC BUILD-REQUIRED source subset (--src; frozen F2 flavor) ----
# Stages only what the in-OS build recipe needs: the kernel sources, shared
# headers, libc (headers + crt0 + sources — the future in-OS libc rebuild),
# the acceptance user set + the driver script, Makefile.hobbyos, the
# limine/EFI assets the in-OS S3 OUT.IMG recipe references, the carried host
# build products (libc.a for the S1 link; DESKTOP/CONSOLE/SH + OUTMARK for
# the S5 desktop-path OUT.IMG layout, acceptance.md §8.1/§8.3), and the
# SELFHOST.RUN / SELFHOST.SH stage scripts.  Pre-creates /SRC/obj/arm and
# /SRC/bin: the FAT mkdir is one-level and MKDIR.BIN fails on EEXIST, so the
# in-OS make recipes never mkdir these (L4 sketch option (b)).
stage_src() {
  local cnt
  payload_files=0
  payload_bytes=0
  echo "selfhost-stage: staging BUILD-REQUIRED source subset to ::/SRC"
  # Merge into an existing ::/SRC (the disk recipe's ::/src L3 fixture dirs
  # ARE /SRC); -f (payload mode owner) already deleted it above.
  mmkdir_p "::/SRC" || fail "mmkdir_p ::/SRC"
  mmkdir_p "::/SRC/obj/arm" || fail "mmkdir_p ::/SRC/obj/arm"
  mmkdir_p "::/SRC/bin" || fail "mmkdir_p ::/SRC/bin"

  # Subsets land at /SRC/src/... — the SAME nesting the full payload mode
  # produces (copy_tree src) — so the in-OS recipes' relative src/...
  # references resolve with cwd=/SRC.
  mmkdir_p "::/SRC/src" || fail "mmkdir_p ::/SRC/src"
  for d in kernel include user_include libc; do
    mcopy -s -o -i "$IMAGE" "src/$d" "::/SRC/src/./" || fail "mcopy src/$d"
    add_payload "$(find "src/$d" -type f | wc -l)" "$(size_dir_bytes "src/$d" | awk '{print $1}')"
  done

  # User set — the 5 acceptance TUs + user linker script + the driver dir
  # (SELFHOST.RUN/selfhost.c/SELFHOST.SH).  Explicit files, NOT the whole
  # 10.5 MiB src/user (browser/python tiers are not build-required).
  mmkdir_p "::/SRC/src/user" || fail "mmkdir_p ::/SRC/src/user"
  for f in hello.c sh.c sh_aux.c ls.c cat.c linker.ld; do
    mcopy -o -i "$IMAGE" "src/user/$f" "::/SRC/src/user/$f" || fail "mcopy src/user/$f"
    add_payload 1 "$(size_of "src/user/$f")"
  done
  mcopy -s -o -i "$IMAGE" src/user/selfhost "::/SRC/src/user/./" || fail "mcopy src/user/selfhost"
  cnt=$(find src/user/selfhost -type f | wc -l)
  add_payload "$cnt" "$(size_dir_bytes src/user/selfhost | awk '{print $1}')"
  # The driver's default script path is /SRC/SELFHOST.RUN and the RUN file's
  # stages reference /SRC/SELFHOST.SH — both belong at the /SRC ROOT (not
  # just nested under src/user/selfhost), exactly like the payload mode.
  for f in SELFHOST.RUN SELFHOST.SH; do
    if [ -f "src/user/selfhost/$f" ]; then
      mcopy -o -i "$IMAGE" "src/user/selfhost/$f" "::/SRC/$f" || fail "mcopy ::/SRC/$f"
      add_payload 1 "$(size_of "src/user/selfhost/$f")"
    fi
  done

  # Kernel linker script (repo-root linker.ld; the host link uses
  # -T linker.ld, cwd = the script's dir) + the build driver + boot assets.
  mcopy -o -i "$IMAGE" linker.ld ::/SRC/linker.ld || fail "mcopy linker.ld"
  add_payload 1 "$(size_of linker.ld)"
  mcopy -o -i "$IMAGE" Makefile.hobbyos ::/SRC/Makefile.hobbyos || fail "mcopy Makefile.hobbyos"
  add_payload 1 "$(size_of Makefile.hobbyos)"
  if [ -f bootloader/BOOTAA64.EFI ]; then
    mmkdir_p "::/SRC/bootloader" || fail "mmkdir_p ::/SRC/bootloader"
    mcopy -o -i "$IMAGE" bootloader/BOOTAA64.EFI ::/SRC/bootloader/BOOTAA64.EFI || fail "mcopy BOOTAA64.EFI"
    add_payload 1 "$(size_of bootloader/BOOTAA64.EFI)"
  fi

  # limine.conf — the canonical ARM boot config (bootloader/limine-arm.conf;
  # previously a printf of the Makefile arm branch — now one shared file).
  mcopy -o -i "$IMAGE" bootloader/limine-arm.conf ::/SRC/limine.conf || fail "mcopy limine.conf"
  add_payload 1 "$(size_of bootloader/limine-arm.conf)"

  # Carried host build products the v1 in-OS recipes reference (WARNING+skip
  # when not built yet; they are disk.img prerequisites, so by recipe time
  # every one below exists).
  for spec in "obj/arm/libc.a ::/SRC/obj/arm/libc.a" \
              "obj/arm/desktop.bin ::/SRC/bin/DESKTOP.BIN" \
              "obj/arm/console.bin ::/SRC/bin/CONSOLE.BIN" \
              "obj/arm/sh.bin ::/SRC/bin/SH.BIN"; do
    src="${spec%% *}"; dst="${spec#* }"
    if [ -f "$src" ]; then
      mcopy -o -i "$IMAGE" "$src" "$dst" || fail "mcopy $dst"
      add_payload 1 "$(size_of "$src")"
    else
      warn "carried build product not built ($src) — $dst not staged (build the tree first)"
    fi
  done
  printf 'OUTMARK:w4-src:staged-by-selfhost-stage-src\n' | \
    mcopy -o -i "$IMAGE" - ::/SRC/bin/OUTMARK.TXT || fail "mcopy OUTMARK.TXT"
  add_payload 1 42

  if [ "$STAGE_LIBCXX" = "1" ] && [ -d "$LIBCXX_INC" ]; then
    # C++ include subset at the frozen path (acceptance.md §2; opt-in —
    # AD-9 freezes the default OFF).
    local_dst="third_party/libcxx-21.1.8/src/llvm-project-21.1.8.src/libcxx"
    mmkdir_p "::/SRC/$local_dst/include" || fail "mmkdir_p ::/SRC libcxx include"
    mcopy -s -o -i "$IMAGE" "$LIBCXX_INC" "::/SRC/$local_dst/include/" || fail "mcopy libcxx include"
    cnt=$(find "$LIBCXX_INC" -type f | wc -l)
    add_payload "$cnt" "$(size_dir_bytes "$LIBCXX_INC" | awk '{print $1}')"
  fi

  echo
  echo "selfhost-stage: staged BUILD-REQUIRED subset into $IMAGE"
  echo "  payload: $payload_files files, $payload_bytes bytes"
  echo "  --- ::/SRC (mdir) ---"
  mdir -i "$IMAGE" -/ ::/SRC 2>&1 | tail -6
}

# --src: stage the build subset and exit before any full-payload logic.
if [ "$MODE" = "src" ]; then
  [ -e "$IMAGE" ] || fail "image not found: $IMAGE (create it, e.g. truncate -s 1G disk.img && mformat -i disk.img ::)"
  if [ "$STAGE_IS_DIR" -eq 0 ]; then
    for t in mcopy mmd mdir mdeltree; do
      command -v "$t" >/dev/null 2>&1 || fail "required tool not found: $t"
    done
  fi
  stage_src
  echo "selfhost-stage: done"
  exit 0
fi

copy_tree src "::/SRC" || exit 1
copy_tree tools "::/SRC" || exit 1

if [ -f Makefile.hobbyos ]; then
  mcopy -i "$IMAGE" Makefile.hobbyos ::/SRC/Makefile.hobbyos || exit 1
  add_payload 1 "$(size_of Makefile.hobbyos)"
fi

if [ -f bootloader/BOOTAA64.EFI ]; then
  mmd -i "$IMAGE" ::/SRC/bootloader 2>/dev/null || true
  mcopy -i "$IMAGE" bootloader/BOOTAA64.EFI ::/SRC/bootloader/BOOTAA64.EFI || exit 1
  add_payload 1 "$(size_of bootloader/BOOTAA64.EFI)"
fi

# limine.conf — the canonical ARM boot config (bootloader/limine-arm.conf).
mmd -i "$IMAGE" ::/SRC 2>/dev/null || true
mcopy -o -i "$IMAGE" bootloader/limine-arm.conf ::/SRC/limine.conf || exit 1
add_payload 1 "$(size_of bootloader/limine-arm.conf)"

if [ "$STAGE_LIBCXX" = "1" ] && [ -d "$LIBCXX_INC" ]; then
  # The include root lands at /SRC/third_party/libcxx-21.1.8/src/llvm-project-21.1.8.src/libcxx/include
  local_dst="third_party/libcxx-21.1.8/src/llvm-project-21.1.8.src/libcxx"
  mmkdir_p "::/SRC/$local_dst/include" || exit 1
  # Copy the CONTENTS so the destination keeps the frozen name "include"
  # regardless of the source directory's basename.
  mcopy -s -i "$IMAGE" "$LIBCXX_INC"/* "::/SRC/$local_dst/include/" || exit 1
  add_payload "$(find "$LIBCXX_INC" -type f | wc -l)" "$(size_dir_bytes "$LIBCXX_INC" | awk '{print $1}')"
fi

# [v2] base dirs the in-OS build expects on the boot disk (idempotent:
# mmkdir_p skips components that already exist).  /tmp on a real disk.img
# exists already (Makefile recipe); a minimal scratch image may lack it.
mmkdir_p "::/tmp" || warn "could not ensure ::/tmp on the image"

# [v2] in-OS acceptance driver: stage the binary to the disk ROOT (the
# desktop Apps menu + the shell resolve it from there, acceptance §5.3) and
# its command script to /SRC (the driver's default path).  The binary is a
# build product — tolerate a pre-build invocation with a WARNING instead of
# failing, so `stage` alone can still be a first step in a clean checkout.
SELFHOST_BIN="${SELFHOST_BIN:-obj/arm/selfhost.bin}"
if [ -f "$SELFHOST_BIN" ]; then
  # -o: overwrite without prompting — a previous -f run's ::/SELFHOST.BIN is
  # at the disk ROOT (outside /SRC), so it survives the /SRC mdeltree and
  # must be replaced in place.
  mcopy -o -i "$IMAGE" "$SELFHOST_BIN" ::/SELFHOST.BIN || exit 1
  add_payload 1 "$(size_of "$SELFHOST_BIN")"
else
  warn "SELFHOST driver bin not built ($SELFHOST_BIN) — skipping ::/SELFHOST.BIN (make obj/arm/selfhost.bin)"
fi
if [ -f src/user/selfhost/SELFHOST.RUN ]; then
  mcopy -o -i "$IMAGE" src/user/selfhost/SELFHOST.RUN ::/SRC/SELFHOST.RUN || exit 1
  add_payload 1 "$(size_of src/user/selfhost/SELFHOST.RUN)"
else
  warn "SELFHOST.RUN script missing (src/user/selfhost/SELFHOST.RUN) — skipping ::/SRC/SELFHOST.RUN (driver will report SCRIPT-MISSING)"
fi
# [v4] the cwd wrapper SELFHOST.SH must ride alongside SELFHOST.RUN: the
# RUN file's stages invoke it (`sh /SRC/SELFHOST.SH <target>`).  Without it
# every stage fails at sh's "cannot open /SRC/SELFHOST.SH".
if [ -f src/user/selfhost/SELFHOST.SH ]; then
  mcopy -o -i "$IMAGE" src/user/selfhost/SELFHOST.SH ::/SRC/SELFHOST.SH || exit 1
  add_payload 1 "$(size_of src/user/selfhost/SELFHOST.SH)"
else
  warn "SELFHOST.SH wrapper missing (src/user/selfhost/SELFHOST.SH) — skipping ::/SRC/SELFHOST.SH"
fi

# [v4] carried host build products the in-OS v1 recipes reference (same set
# as --src): the S1 user target links /SRC/obj/arm/libc.a, and the S3 disk
# recipe stages the S5 desktop-path products from /SRC/bin.  Keep the
# payload and --src modes consistent so a harness `--stage` re-stage leaves
# the make recipes runnable.  WARNING+skip pre-build.
mmkdir_p "::/SRC/obj/arm" || warn "could not ensure ::/SRC/obj/arm"
mmkdir_p "::/SRC/bin" || warn "could not ensure ::/SRC/bin"
for spec in "obj/arm/libc.a ::/SRC/obj/arm/libc.a" \
            "obj/arm/desktop.bin ::/SRC/bin/DESKTOP.BIN" \
            "obj/arm/console.bin ::/SRC/bin/CONSOLE.BIN" \
            "obj/arm/sh.bin ::/SRC/bin/SH.BIN"; do
  src_spec="${spec%% *}"; dst_spec="${spec#* }"
  if [ -f "$src_spec" ]; then
    mcopy -o -i "$IMAGE" "$src_spec" "$dst_spec" || exit 1
    add_payload 1 "$(size_of "$src_spec")"
  else
    warn "carried build product not built ($src_spec) — $dst_spec not staged (build the tree first)"
  fi
done
printf 'OUTMARK:w4-src:staged-by-selfhost-stage\n' | \
  mcopy -o -i "$IMAGE" - ::/SRC/bin/OUTMARK.TXT || warn "OUTMARK.TXT not staged"
add_payload 1 42

# ---- report ----
echo
echo "selfhost-stage: staged payload into $IMAGE"
echo "  payload: $payload_files files, $payload_bytes bytes"

excess=$(count_83_excess src tools bootloader/BOOTAA64.EFI Makefile.hobbyos "$LIBCXX_INC" 2>/dev/null)
echo "  8.3-oversized basenames in payload: ${excess:-0} (informational for F8; LFN is proven)"

echo "  --- image report (mdir totals) ---"
mdir -i "$IMAGE" -/ ::/SRC 2>&1 | tail -6
echo "  --- full image ---"
mdir -i "$IMAGE" ::/ 2>&1 | tail -3

echo "selfhost-stage: done"
exit 0
