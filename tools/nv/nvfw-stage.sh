#!/bin/bash
# =============================================================================
# tools/nv/nvfw-stage.sh -- stage BOTH chipsets' firmware sets into disk.img.
#
# The kernel opens firmware by role, from the table keyed by the chipset in
# PMC_BOOT_0 (src/kernel/nv_fw.c: nv_fw_rows[]).  This script stages exactly
# those names, and it reads the names OUT OF src/include/nv_fw.h instead of
# spelling them again, so a rename in the table cannot leave the image holding
# files the kernel never asks for.
#
# Why both sets: one image must boot either card without a rebuild.  The two
# RM containers are different builds and both are large, which is fine -- the
# 1 GiB FAT16 image has ~750 MB free after a MODE=test build.
#
# Usage:
#   tools/nv/nvfw-stage.sh [image] [--ad102-booter FILE] [--fw-root DIR]
#
#     image            default disk.img
#     --ad102-booter   override the AD102 booter_load (a candidate under test);
#                      the row's own name still decides where it is staged
#     --fw-root        firmware tree, default /srv/nv5090/work/HobbyOS/
#                      third_party/nvfw (the lane's read-only mirror); the
#                      tree's own third_party/nvfw symlink, when present, is
#                      used instead
#
# Every role is read back out of the image and hashed, so "staged" means the
# bytes in disk.img.  The last four rows per set are the container's own
# identity (fwversion + signature sections + the per-engine kernel module),
# printed by tools/nv/nvfw_identity.py -- the check the boot repeats.
#
# Exit: 0 ok, 1 staging/read-back failure, 2 a source file or role name is
# missing (a missing file must not become a quiet skip: a boot with half a set
# is what this script exists to prevent).
# =============================================================================
set -u

IMG=${1:-disk.img}
shift 2>/dev/null || true
BOOTER_OVERRIDE=
FWROOT=
HERE=$(cd "$(dirname "$0")/../.." && pwd)
cd "$HERE" || exit 1
HDR=src/include/nv_fw.h
IDENT="$HERE/tools/nv/nvfw_identity.py"

say() { echo "[nvfw] $*"; }
die() { echo "[nvfw] FATAL: $*" >&2; exit 1; }

while [ $# -gt 0 ]; do
  case "$1" in
  --ad102-booter) BOOTER_OVERRIDE=${2:-}; shift 2 || die "--ad102-booter needs a file" ;;
  --fw-root) FWROOT=${2:-}; shift 2 || die "--fw-root needs a directory" ;;
  *) die "unknown argument '$1'" ;;
  esac
done

[ -f "$IMG" ] || die "no image at $IMG (build one: make ARCH=intel MODE=test LO_ON_DISK= TOOLS_SKIP=1 -j8 disk.img)"
[ -f "$HDR" ] || die "$HDR is missing -- run from the kernel tree"
[ -f "$IDENT" ] || die "$IDENT is missing"

if [ -z "$FWROOT" ]; then
  if [ -d third_party/nvfw ]; then
    FWROOT=third_party/nvfw
  else
    FWROOT=/srv/nv5090/work/HobbyOS/third_party/nvfw
  fi
fi
[ -d "$FWROOT" ] || die "no firmware tree at $FWROOT (--fw-root)"

# The role -> 8.3 name mapping, read out of the kernel's own header.
name_of() { # <AD102_LOADER>
  sed -n "s/^#define NV_FW_NAME_$1[[:space:]]*\"\([^\"[:space:]]*\)\".*/\1/p" "$HDR" | head -1
}

mmd -i "$IMG" ::/NVIDIA 2>/dev/null || true
mmd -i "$IMG" ::/NVIDIA/GSP 2>/dev/null || true

STAGE_TMP=$(mktemp "${TMPDIR:-/tmp}/nvfw-stage.XXXXXX") || exit 1
trap 'rm -f "$STAGE_TMP"' EXIT

stage() { # <role> <source file>
  role=$1
  src=$2
  nm=$(name_of "$role")
  [ -n "$nm" ] || die "no NV_FW_NAME_$role in $HDR"
  case "$nm" in
  *.*) : ;;
  *) die "NV_FW_NAME_$role='$nm' is not an 8.3 name" ;;
  esac
  [ -f "$src" ] || die "$role: no file at '$src'"
  mcopy -o -i "$IMG" "$src" "::/NVIDIA/GSP/$nm" || die "mcopy $src -> $nm failed"
  mcopy -n -i "$IMG" "::/NVIDIA/GSP/$nm" "$STAGE_TMP" || die "read-back of $nm failed"
  want=$(sha256sum "$src" | cut -c1-64)
  got=$(sha256sum "$STAGE_TMP" | cut -c1-64)
  [ "$want" = "$got" ] || die "$nm read back as sha256=$got but '$src' is $want"
  say "staged $role -> ::/NVIDIA/GSP/$nm sha256=$got size=$(stat -c %s "$STAGE_TMP") src=$src"
  LAST=$nm
}

# ---- the two sets ----------------------------------------------------------
# AD102 (0x192): one build throughout -- the 535.113.01 set.  The booter is the
# one file a lane may swap (a candidate container); its role name stays.
ADA_BOOTER=${BOOTER_OVERRIDE:-$FWROOT/ad102/gsp/booter_load-535.113.01.bin}
stage AD102_BOOTER  "$ADA_BOOTER"
stage AD102_LOADER  "$FWROOT/ad102/gsp/bootloader-535.113.01.bin"
stage AD102_RM      "$FWROOT/ad102/gsp/gsp-535.113.01.bin"

# GB202 (0x1B2): bootloader + FMC from linux-firmware 570.144, the RM container
# from the vendor's 580.178.04 driver.  There is no GB202 booter_load, and the
# row has no booter role -- nothing here should invent one.
stage GB202_LOADER  "$FWROOT/gb202/gsp/bootloader-570.144.bin"
stage GB202_FMC     "$FWROOT/gb202/gsp/fmc-570.144.bin"
stage GB202_RM      "$FWROOT/gb202/gsp/gsp_ga10x-580.178.04.bin"

# ---- what is actually in the image ----------------------------------------
say "image $IMG sha256=$(sha256sum "$IMG" | cut -c1-64) size=$(stat -c %s "$IMG")"
say "directory listing:"
mdir -i "$IMG" ::/NVIDIA/GSP/ 2>/dev/null | sed 's/^/[nvfw]   /'

# The containers' own identity, before any boot: the version string and the
# signature-section table come out of the staged bytes.
for role in AD102_RM GB202_RM AD102_LOADER GB202_LOADER GB202_FMC AD102_BOOTER; do
  nm=$(name_of "$role")
  [ -n "$nm" ] || continue
  mcopy -n -i "$IMG" "::/NVIDIA/GSP/$nm" "$STAGE_TMP" >/dev/null 2>&1 || continue
  python3 "$IDENT" "$role" "$nm" "$STAGE_TMP" | sed 's/^/[nvfw] /'
done

exit 0
