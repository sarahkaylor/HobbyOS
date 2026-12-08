#!/usr/bin/env bash
# tools/flash_usb.sh -- Safely write hobbyos-usb.img to a removable USB drive.
# Supports macOS (diskutil) and Linux (lsblk + dd). Refuses internal disks and
# requires explicit typed "YES" confirmation before writing any blocks.

set -euo pipefail

IMAGE="hobbyos-usb.img"
DEVICE=""
DRY_RUN=0

usage() {
  cat <<'EOF'
Usage: tools/flash_usb.sh [OPTIONS]

Safely flash a bootable HobbyOS USB image to an external USB drive.

Options:
  --image <path>    Path to USB image (default: hobbyos-usb.img)
  --device <dev>    Target block device (e.g. /dev/disk2 on macOS, /dev/sdb on Linux)
  --dry-run         Validate image/device safety and print commands without writing
  -h, --help        Show this help message

Safety guarantees:
  - Refuses internal / non-removable disks (macOS Internal=Yes, Linux RM=0)
  - Never flashes /dev/disk0 or mounted system disks
  - Requires explicit uppercase typed "YES" confirmation before writing
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --image)
      [[ $# -ge 2 ]] || { echo "Error: --image requires a path" >&2; exit 1; }
      IMAGE="$2"
      shift 2
      ;;
    --device)
      [[ $# -ge 2 ]] || { echo "Error: --device requires a device path" >&2; exit 1; }
      DEVICE="$2"
      shift 2
      ;;
    --dry-run)
      DRY_RUN=1
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "Error: unknown option '$1'" >&2
      usage >&2
      exit 1
      ;;
  esac
done

HOST_OS="$(uname -s)"
case "$HOST_OS" in
  Darwin) PLATFORM="macos" ;;
  Linux)  PLATFORM="linux" ;;
  *)
    echo "Error: unsupported OS '$HOST_OS' (only macOS and Linux are supported)" >&2
    exit 1
    ;;
esac

if [[ ! -f "$IMAGE" ]]; then
  echo "Error: image not found: $IMAGE" >&2
  exit 1
fi

IMG_SIZE=$(wc -c < "$IMAGE" | tr -d ' ')
if [[ "$IMG_SIZE" -lt 1048576 ]]; then
  echo "Error: image '$IMAGE' is too small ($IMG_SIZE bytes)" >&2
  exit 1
fi

# Verify protective MBR (0x55AA at 510) or GPT header ("EFI PART" at 512)
MBR_SIG=$(dd if="$IMAGE" bs=1 skip=510 count=2 2>/dev/null | od -An -tx1 | tr -d ' \n')
GPT_SIG=$(dd if="$IMAGE" bs=1 skip=512 count=8 2>/dev/null || true)
if [[ "$MBR_SIG" != "55aa" ]] && [[ "$GPT_SIG" != "EFI PART" ]]; then
  echo "Error: '$IMAGE' does not have a valid MBR/GPT boot signature" >&2
  exit 1
fi

list_usb_devices() {
  echo "=== Detected Removable / External Disks ($PLATFORM) ==="
  if [[ "$PLATFORM" == "macos" ]]; then
    diskutil list external || true
  else
    lsblk -d -o NAME,RM,SIZE,MODEL,TRAN || true
  fi
  echo "======================================================"
}

if [[ -z "$DEVICE" ]]; then
  list_usb_devices
  if [[ "$DRY_RUN" -eq 1 ]]; then
    echo "[dry-run] No --device specified; select an external device above."
    if [[ "$PLATFORM" == "macos" ]]; then
      echo "[dry-run] Example: $0 --image \"$IMAGE\" --device /dev/disk2"
    else
      echo "[dry-run] Example: $0 --image \"$IMAGE\" --device /dev/sdb"
    fi
    exit 0
  fi
  if [[ ! -t 0 ]]; then
    echo "Error: --device is required when running non-interactively" >&2
    exit 1
  fi
  if [[ "$PLATFORM" == "macos" ]]; then
    read -r -p "Enter target external device (e.g. /dev/disk2): " DEVICE
  else
    read -r -p "Enter target removable device (e.g. /dev/sdb): " DEVICE
  fi
fi

# Normalize macOS rdisk -> disk for diskutil metadata/safety checks
if [[ "$PLATFORM" == "macos" ]]; then
  DEVICE="${DEVICE/\/dev\/rdisk/\/dev\/disk}"
  # Strip slice suffix if user accidentally passed /dev/disk2s1
  if [[ "$DEVICE" =~ ^(/dev/disk[0-9]+)s[0-9]+$ ]]; then
    echo "Error: specify the whole disk (${BASH_REMATCH[1]}), not a partition ($DEVICE)" >&2
    exit 1
  fi
  if [[ ! "$DEVICE" =~ ^/dev/disk[0-9]+$ ]]; then
    echo "Error: invalid macOS disk path '$DEVICE' (expected /dev/diskN)" >&2
    exit 1
  fi
  if [[ "$DEVICE" == "/dev/disk0" ]]; then
    echo "REFUSED: /dev/disk0 is the primary system disk." >&2
    exit 1
  fi

  RAW_DEV="${DEVICE/\/dev\/disk/\/dev\/rdisk}"
  if [[ -e "$DEVICE" ]]; then
    DISK_INFO="$(diskutil info "$DEVICE" 2>&1 || true)"
    if echo "$DISK_INFO" | grep -qiE "Device Location:[[:space:]]*Internal|Internal:[[:space:]]*Yes"; then
      echo "REFUSED: $DEVICE is an INTERNAL disk. Only external/removable drives are allowed." >&2
      exit 1
    fi
    if ! echo "$DISK_INFO" | grep -qiE "Device Location:[[:space:]]*External|Removable Media:[[:space:]]*(Removable|Yes)"; then
      echo "REFUSED: $DEVICE does not report as External/Removable." >&2
      exit 1
    fi
  elif [[ "$DRY_RUN" -eq 0 ]]; then
    echo "Error: device '$DEVICE' does not exist" >&2
    exit 1
  else
    echo "[dry-run] Note: $DEVICE is not currently attached; safety check simulated."
  fi
else
  # Linux validation
  if [[ ! "$DEVICE" =~ ^/dev/ ]]; then
    DEVICE="/dev/$DEVICE"
  fi
  if [[ -e "$DEVICE" ]]; then
    if [[ ! -b "$DEVICE" ]]; then
      echo "Error: '$DEVICE' is not a block device" >&2
      exit 1
    fi
    DEV_TYPE="$(lsblk -dn -o TYPE "$DEVICE" 2>/dev/null | tr -d '[:space:]')"
    if [[ "$DEV_TYPE" != "disk" ]]; then
      echo "REFUSED: '$DEVICE' is type '$DEV_TYPE', not a whole disk." >&2
      exit 1
    fi
    DEV_RM="$(lsblk -dn -o RM "$DEVICE" 2>/dev/null | tr -d '[:space:]')"
    DEV_TRAN="$(lsblk -dn -o TRAN "$DEVICE" 2>/dev/null | tr -d '[:space:]')"
    if [[ "$DEV_RM" != "1" ]]; then
      echo "REFUSED: $DEVICE has RM=$DEV_RM (non-removable internal disk)." >&2
      exit 1
    fi
    if lsblk -n -o MOUNTPOINT "$DEVICE" | grep -qE '^/(boot|home|usr|var)?$'; then
      echo "REFUSED: $DEVICE has system mountpoints!" >&2
      exit 1
    fi
  elif [[ "$DRY_RUN" -eq 0 ]]; then
    echo "Error: device '$DEVICE' does not exist" >&2
    exit 1
  else
    echo "[dry-run] Note: $DEVICE is not currently attached; safety check simulated."
  fi
fi

IMG_MB=$(( (IMG_SIZE + 1048575) / 1048576 ))
echo ""
echo "Ready to flash HobbyOS USB Installer:"
echo "  Image:    $IMAGE ($IMG_MB MiB)"
echo "  Target:   $DEVICE ($PLATFORM)"
if [[ "$PLATFORM" == "macos" && -e "$DEVICE" ]]; then
  echo "$DISK_INFO" | grep -E "Device / Media Name:|Disk Size:|Protocol:|Device Location:" | sed 's/^/  /' || true
elif [[ "$PLATFORM" == "linux" && -e "$DEVICE" ]]; then
  lsblk -d -o NAME,RM,SIZE,MODEL,TRAN "$DEVICE" | sed 's/^/  /' || true
fi
echo ""

SUDO=""
if [[ "$(id -u)" -ne 0 ]]; then
  SUDO="sudo "
fi

if [[ "$DRY_RUN" -eq 1 ]]; then
  echo "[dry-run] Would prompt user to type 'YES' to confirm overwriting $DEVICE."
  echo "[dry-run] Commands that would run:"
  if [[ "$PLATFORM" == "macos" ]]; then
    echo "  diskutil unmountDisk \"$DEVICE\""
    echo "  ${SUDO}dd if=\"$IMAGE\" of=\"$RAW_DEV\" bs=4m status=progress"
    echo "  sync"
    echo "  diskutil eject \"$DEVICE\""
  else
    echo "  ${SUDO}umount \"${DEVICE}\"* 2>/dev/null || true"
    echo "  ${SUDO}dd if=\"$IMAGE\" of=\"$DEVICE\" bs=4M status=progress conv=fsync"
    echo "  sync"
  fi
  exit 0
fi

if [[ ! -t 0 ]]; then
  echo "REFUSED: interactive terminal required for confirmation prompt." >&2
  exit 1
fi

echo "WARNING: ALL DATA ON $DEVICE WILL BE PERMANENTLY ERASED!"
read -r -p "Type YES in all caps to proceed: " CONFIRM
if [[ "$CONFIRM" != "YES" ]]; then
  echo "Aborted (confirmation did not match 'YES')."
  exit 1
fi

if [[ "$PLATFORM" == "macos" ]]; then
  echo "Unmounting $DEVICE..."
  diskutil unmountDisk "$DEVICE"
  echo "Writing $IMAGE -> $RAW_DEV (this may take a moment)..."
  ${SUDO}dd if="$IMAGE" of="$RAW_DEV" bs=4m status=progress
  sync
  echo "Ejecting $DEVICE..."
  diskutil eject "$DEVICE"
else
  echo "Unmounting any mounted partitions on $DEVICE..."
  for part in "${DEVICE}"*; do
    [[ "$part" == "$DEVICE" ]] && continue
    ${SUDO}umount "$part" 2>/dev/null || true
  done
  echo "Writing $IMAGE -> $DEVICE..."
  ${SUDO}dd if="$IMAGE" of="$DEVICE" bs=4M status=progress conv=fsync
  sync
fi

echo "Done! Safely flashed $IMAGE to $DEVICE."
