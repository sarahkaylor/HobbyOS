#!/bin/sh
# stage-disk.sh DISK X11_BUILD_DIR XSESSION_BIN [MCOPY] [MMD]
#
# Puts the DESKTOP=icewm payload on a freshly built HobbyOS disk image
# (icewm.md §4.3/§4.4).  Called from the Makefile disk.img recipe only when
# DESKTOP=icewm, after every DESKTOP=hobby file is already on the disk.
#
#   X11_BUILD_DIR/bin/*.BIN  -> ::/<NAME>.BIN   (8.3 uppercase names)
#   X11_BUILD_DIR/disk/<tree> -> ::/<tree>      (e.g. /X11, /ICEWM; VFAT long
#                                                names are kept — the kernel's
#                                                FAT16 driver reads and writes
#                                                them, case-insensitively)
#   XSESSION_BIN              -> ::/XSESSION.BIN (always this tree's build)
set -eu
DISK=$1
XDIR=$2
XSESS=$3
MCOPY=${4:-mcopy}
MMD=${5:-mmd}

[ -f "$XSESS" ] || { echo "[x11-stage] ERROR: $XSESS missing"; exit 1; }
[ -d "$XDIR/bin" ] || { echo "[x11-stage] ERROR: $XDIR/bin missing"; exit 1; }

if [ -d "$DISK" ]; then
  n=0
  for f in "$XDIR"/bin/*; do
    [ -f "$f" ] || continue
    name=$(basename "$f")
    case "$name" in
      XSESSION.BIN) continue ;;
    esac
    cp -f "$f" "$DISK/$name"
    n=$((n + 1))
  done
  for b in XHOBBY.BIN ICEWM.BIN ICEWMBG.BIN; do
    [ -f "$XDIR/bin/$b" ] || echo "[x11-stage] WARN: $XDIR/bin/$b missing"
  done
  cp -f "$XSESS" "$DISK/XSESSION.BIN"
  echo "[x11-stage] $n binaries from $XDIR/bin + XSESSION.BIN"

  if [ -d "$XDIR/disk" ]; then
    (cd "$XDIR/disk" && find . -mindepth 1 -type d | sort) | while read -r d; do
      d=${d#./}
      mkdir -p "$DISK/$d"
    done
    list=$(mktemp)
    (cd "$XDIR/disk" && find . -type f | sort) > "$list"
    m=0
    while IFS= read -r f; do
      f=${f#./}
      mkdir -p "$(dirname "$DISK/$f")"
      cp -f "$XDIR/disk/$f" "$DISK/$f"
      m=$((m + 1))
    done < "$list"
    rm -f "$list"
    echo "[x11-stage] $m data files from $XDIR/disk"
  else
    echo "[x11-stage] WARN: $XDIR/disk missing - no /X11 or /ICEWM data tree on the disk"
  fi

  HERE=$(cd "$(dirname "$0")" && pwd)
  REPO=$(cd "$HERE/../../.." && pwd)

  if [ -d "$HERE/icons" ]; then
    mkdir -p "$DISK/ICEWM/icons"
    for ic in "$HERE/icons"/*.xpm; do
      [ -f "$ic" ] || continue
      cp -f "$ic" "$DISK/ICEWM/icons/$(basename "$ic")"
    done
    echo "[x11-stage] staged branded icons from $HERE/icons to ::/ICEWM/icons"
  fi

  gen=$(mktemp -d)
  sh "$HERE/gen-icewm-menu.sh" "$DISK" "$REPO/src/user/desktop.c" "$gen"
  mkdir -p "$DISK/ICEWM"
  cp -f "$gen/menu" "$DISK/ICEWM/menu"
  cp -f "$gen/toolbar" "$DISK/ICEWM/toolbar"
  rm -rf "$gen"
  exit 0
fi

n=0
for f in "$XDIR"/bin/*; do
  [ -f "$f" ] || continue
  name=$(basename "$f")
  case "$name" in
    XSESSION.BIN) continue ;; # ours wins (below)
  esac
  "$MCOPY" -o -i "$DISK" "$f" "::/$name"
  n=$((n + 1))
done
for b in XHOBBY.BIN ICEWM.BIN ICEWMBG.BIN; do
  [ -f "$XDIR/bin/$b" ] || echo "[x11-stage] WARN: $XDIR/bin/$b missing"
done
"$MCOPY" -o -i "$DISK" "$XSESS" ::/XSESSION.BIN
echo "[x11-stage] $n binaries from $XDIR/bin + XSESSION.BIN"

if [ -d "$XDIR/disk" ]; then
  # Recreate the directory tree first (mmd ignores nothing, so test each),
  # then copy the files one by one; mcopy -s would choke on dirs that
  # already exist on the image (e.g. /tmp, /home).
  (cd "$XDIR/disk" && find . -mindepth 1 -type d | sort) | while read -r d; do
    d=${d#./}
    mdir -i "$DISK" "::/$d" >/dev/null 2>&1 || "$MMD" -i "$DISK" "::/$d"
  done
  list=$(mktemp)
  (cd "$XDIR/disk" && find . -type f | sort) > "$list"
  m=0
  while IFS= read -r f; do
    f=${f#./}
    "$MCOPY" -o -i "$DISK" "$XDIR/disk/$f" "::/$f"
    m=$((m + 1))
  done < "$list"
  rm -f "$list"
  echo "[x11-stage] $m data files from $XDIR/disk"
else
  echo "[x11-stage] WARN: $XDIR/disk missing - no /X11 or /ICEWM data tree on the disk"
fi

# icewm.md §9: IceWM's start menu + toolbar mirror the default desktop's
# Apps menu (pinned lists read from desktop.c; files from THIS disk).
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../../.." && pwd)

if [ -d "$HERE/icons" ]; then
  mdir -i "$DISK" ::/ICEWM >/dev/null 2>&1 || "$MMD" -i "$DISK" ::/ICEWM
  mdir -i "$DISK" ::/ICEWM/icons >/dev/null 2>&1 || "$MMD" -i "$DISK" ::/ICEWM/icons
  for ic in "$HERE/icons"/*.xpm; do
    [ -f "$ic" ] || continue
    "$MCOPY" -o -i "$DISK" "$ic" "::/ICEWM/icons/$(basename "$ic")"
  done
  echo "[x11-stage] staged branded icons from $HERE/icons to ::/ICEWM/icons"
fi

gen=$(mktemp -d)
sh "$HERE/gen-icewm-menu.sh" "$DISK" "$REPO/src/user/desktop.c" "$gen"
mdir -i "$DISK" ::/ICEWM >/dev/null 2>&1 || "$MMD" -i "$DISK" ::/ICEWM
"$MCOPY" -o -i "$DISK" "$gen/menu" ::/ICEWM/menu
"$MCOPY" -o -i "$DISK" "$gen/toolbar" ::/ICEWM/toolbar
rm -rf "$gen"
