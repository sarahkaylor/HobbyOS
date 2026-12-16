#!/bin/sh
# gen-icewm-menu.sh DISK DESKTOP_C OUT_DIR [MDIR]
#
# Generates IceWM's start menu (/ICEWM/menu) and toolbar (/ICEWM/toolbar)
# for a DESKTOP=icewm disk so they mirror the default HobbyOS desktop's
# Apps menu (icewm.md §9):
#
#   Apps          RimWorld (when RWLAUNCH.BIN is on the disk) first, then the
#                 desktop's pinned_apps[], in order (read out of
#                 src/user/desktop.c itself -- the single source of truth,
#                 so the two menus cannot drift)
#   Games         pinned_games[] (in order) + every .BIN/ELF in /GAMES
#   All programs  every other root .BIN on THIS disk (sorted, in submenus of
#                 at most 24), i.e. what the desktop's menu lists
#   XEyes / XCalc the real-Xlib clients, as before
#
# Native entries run through the host:  HBHOST.BIN <NAME.BIN>.  Only files
# that are really on the disk are listed.  Writes OUT_DIR/menu and
# OUT_DIR/toolbar.
set -eu
DISK=$1
DESK=$2
OUT=$3
MDIR=${4:-mdir}

[ -f "$DESK" ] || { echo "[icewm-menu] ERROR: $DESK missing"; exit 1; }
mkdir -p "$OUT"

pinned() { # pinned_apps | pinned_games -> one NAME.BIN per line, in order
  awk -v arr="$1" '
    index($0, "const pinned_" arr "[]") || index($0, arr "[] = {") { on = 1 }
    on { print }
    on && /};/ { exit }' "$DESK" | grep -o '"[^"]*"' | tr -d '"'
}
APPS=$(pinned apps)
GAMES=$(pinned games)
[ -n "$APPS" ] || { echo "[icewm-menu] ERROR: no pinned_apps in $DESK"; exit 1; }

# Root and /GAMES listings (upper-case 8.3 names, as the kernel reports them).
if [ -d "$DISK" ]; then
  ROOT=$(ls -1A "$DISK" 2>/dev/null | tr 'a-z' 'A-Z' | sort -u)
  GDIR=$(ls -1A "$DISK/GAMES" 2>/dev/null | tr 'a-z' 'A-Z' | sort -u || true)
else
  ROOT=$("$MDIR" -b -i "$DISK" ::/ 2>/dev/null | sed -n 's|^::/||p' | tr 'a-z' 'A-Z' | sort -u)
  GDIR=$("$MDIR" -b -i "$DISK" ::/GAMES 2>/dev/null | sed -n 's|^::/GAMES/||p' | tr 'a-z' 'A-Z' | sort -u || true)
fi
on_disk() { printf '%s\n' "$ROOT" | grep -qx "$1"; }
# IceWM takes the first '_' of a label as the hotkey marker and drops it
# (APPS_T showed as "APPST"); a leading '_' absorbs that so names keep theirs.
label() { case "${1%.BIN}" in *_*) printf '_%s' "${1%.BIN}" ;; *) printf '%s' "${1%.BIN}" ;; esac; }

# X-stack / session binaries are not desktop apps (and XEYESR/XCALCR keep
# their own real-X entries below). LibreOffice apps are native X11 apps in Office menu.
# RTXLAUNCH.BIN is a mode-parameterized GPU launcher exposed via curated entries below.
SKIP="XSESSION.BIN XHOBBY.BIN ICEWM.BIN ICEWMBG.BIN ICEWMHNT.BIN ICESH.BIN HBHOST.BIN XFILES.BIN XEYESR.BIN XCALCR.BIN DOOML.BIN SOFFICE.BIN SWRITER.BIN SCALC.BIN SIMPRESS.BIN SDRAW.BIN SMATH.BIN SBASE.BIN RTXLAUNCH.BIN"
skipped() { for s in $SKIP; do [ "$1" = "$s" ] && return 0; done; return 1; }
in_list() { printf '%s\n' "$2" | grep -qx "$1"; }

has_rtx_rw() {
  on_disk RTXLAUNCH.BIN || return 1
  on_disk RTXRW && return 0
  if [ -d "$DISK" ]; then
    [ -f "$DISK/EXT/rimworld/RimWorldLinux" ] && return 0
    [ -f "$DISK/EXT/rimworld/RimWorldLinux.x86_64" ] && return 0
    [ -f "$DISK/GAMES/RIMWORLD/RimWorldLinux" ] && return 0
  fi
  return 1
}

has_rtx_cp() {
  on_disk RTXLAUNCH.BIN || return 1
  on_disk RTXGAME && return 0
  [ -d "$DISK" ] && [ -f "$DISK/EXT/game/bin/x64/Cyberpunk2077.exe" ] && return 0
  return 1
}

# Linux-ABI app installers/launchers: the Chrome and Steam installer scripts
# and their IceWM launchers are staged under /usr/local/bin on non-FAT rootfs
# trees (Makefile disk.img, mkusb.py, Debian 13 rootfs builders).  Emit the
# Start-menu entries whenever the script/launcher exists on THIS rootfs.
emit_linux_app_entries() {
  [ -d "$DISK" ] || return 0
  if [ -f "$DISK/usr/local/bin/hobbyos-launch-chrome" ] || [ -f "$DISK/usr/bin/google-chrome-stable" ]; then
    echo 'prog "Google Chrome" app /usr/local/bin/hobbyos-launch-chrome'
  fi
  if [ -f "$DISK/usr/local/bin/hobbyos-install-chrome" ]; then
    echo 'prog "Install Google Chrome" app /usr/local/bin/hobbyos-install-chrome'
  fi
  if [ -f "$DISK/usr/local/bin/hobbyos-launch-steam" ] || [ -f "$DISK/usr/bin/steam" ]; then
    echo 'prog "Steam" app /usr/local/bin/hobbyos-launch-steam'
  fi
  if [ -f "$DISK/usr/local/bin/hobbyos-install-steam" ]; then
    echo 'prog "Install Steam" app /usr/local/bin/hobbyos-install-steam'
  fi
  return 0
}

M="$OUT/menu"
{
  echo "# /ICEWM/menu -- GENERATED at disk-build time by src/user/x11sess/gen-icewm-menu.sh"
  echo "# from src/user/desktop.c (pinned_apps/pinned_games) and this disk's files."
  echo "# Native HobbyOS programs run in an X window through HBHOST.BIN (icewm.md §9)."
  on_disk XFILES.BIN && echo 'prog "Files (X11)" folder /XFILES.BIN'
  echo 'menu "Office" folder {'
  on_disk SOFFICE.BIN  && echo '    prog "LibreOffice" libreoffice SOFFICE.BIN'
  on_disk SWRITER.BIN  && echo '    prog "LibreOffice Writer" swriter SWRITER.BIN'
  on_disk SCALC.BIN    && echo '    prog "LibreOffice Calc" scalc SCALC.BIN'
  on_disk SIMPRESS.BIN && echo '    prog "LibreOffice Impress" simpress SIMPRESS.BIN'
  on_disk SDRAW.BIN    && echo '    prog "LibreOffice Draw" sdraw SDRAW.BIN'
  on_disk SMATH.BIN    && echo '    prog "LibreOffice Math" smath SMATH.BIN'
  on_disk SBASE.BIN    && echo '    prog "LibreOffice Base" sbase SBASE.BIN'
  echo '}'
  echo 'separator'
  echo 'menu "Apps" folder {'
  # On RTX/GPU disks with RTXLAUNCH.BIN + RimWorld config, launch RimWorld
  # natively against XHOBBY + NVK/Zink via `/RTXLAUNCH.BIN rimworld-app`.
  # Otherwise fall back to the legacy HBHOST.BIN + RWLAUNCH.BIN xcompat path
  # (requires HBHOST's ESC ] X window protocol answer on stdout).
  if has_rtx_rw; then
    echo '    prog "RimWorld" app /RTXLAUNCH.BIN rimworld-app'
  elif on_disk RWLAUNCH.BIN; then
    echo '    prog "RimWorld" app HBHOST.BIN RWLAUNCH.BIN'
  fi
  has_rtx_cp && echo '    prog "Cyberpunk 2077" app /RTXLAUNCH.BIN cp2077-app'
  for a in $APPS; do
    on_disk "$a" && echo "    prog \"$(label "$a")\" app HBHOST.BIN $a"
  done
  echo '}'
  echo 'menu "Games" folder {'
  # The Linux-ELF Doom: DOOML.BIN points the game at the server's depth-8
  # second screen (:0.1) and hands over to /DOOM.ELF.  It must NOT be launched
  # through HBHOST.BIN (that path runs a native program inside an X window on
  # the 24-bit screen, where linuxdoom-1.10 cannot start at all), so it is a
  # curated entry and is excluded from "All programs" below.
  on_disk DOOM.ELF && on_disk DOOML.BIN && \
    echo '    prog "Doom (Linux ELF)" app /DOOML.BIN'
  for g in $GAMES; do
    on_disk "$g" && echo "    prog \"$(label "$g")\" app HBHOST.BIN $g"
  done
  for g in $GDIR; do
    case "$g" in .|..) continue;; esac
    in_list "$g" "$GAMES" && on_disk "$g" && continue
    echo "    prog \"$(label "$g")\" app HBHOST.BIN /GAMES/$g"
  done
  echo '}'
  echo 'menu "All programs" folder {'
  rest=""
  for f in $ROOT; do
    case "$f" in *.BIN) ;; *) continue;; esac
    in_list "$f" "$APPS" && continue
    in_list "$f" "$GAMES" && continue
    # RimWorld has its own hosted entry at the top of Apps; a raw
    # `app RWLAUNCH.BIN` has no window (it needs HBHOST's ESC ] X answer).
    [ "$f" = RWLAUNCH.BIN ] && continue
    skipped "$f" && continue
    rest="$rest $f"
  done
  # submenus of at most 24 entries, named by their first..last program
  set -- $rest
  while [ $# -gt 0 ]; do
    chunk=""; n=0
    while [ $# -gt 0 ] && [ $n -lt 24 ]; do chunk="$chunk $1"; shift; n=$((n + 1)); done
    first=$(echo $chunk | awk '{print $1}'); last=$(echo $chunk | awk '{print $NF}')
    echo "    menu \"_${first%.BIN} - ${last%.BIN}\" folder {"
    for f in $chunk; do echo "        prog \"$(label "$f")\" app HBHOST.BIN $f"; done
    echo '    }'
  done
  echo '}'
  echo 'separator'
  on_disk XEYESR.BIN && echo 'prog "XEyes (X11)" xload XEYESR.BIN'
  on_disk XCALCR.BIN && echo 'prog "XCalc (X11)" app XCALCR.BIN'
  emit_linux_app_entries
  echo 'separator'
  echo 'menufile "Tool bar" folder toolbar'
} > "$M"

T="$OUT/toolbar"
{
  echo "# /ICEWM/toolbar -- GENERATED by src/user/x11sess/gen-icewm-menu.sh"
  # RimWorld goes on the toolbar, not only in the menu: this port's icewm has no
  # working root-menu popup (neither mouse button on the desktop nor Ctrl+Esc /
  # Alt+F1 / Ctrl+Alt+Space open one), but the toolbar buttons launch -- clicking
  # XEyes opened a second xeyes.  So the game needs a button that needs no menu.
  # /ICEWM/keys cannot carry it either: that parser takes a single command token
  # and drops the arguments (measured: `key "Alt+Ctrl+r" HBHOST.BIN RWLAUNCH.BIN`
  # launched nothing), which `app HBHOST.BIN <bin>` here does support.
  if has_rtx_rw; then
    echo 'prog "RimWorld" app /RTXLAUNCH.BIN rimworld-app'
  elif on_disk RWLAUNCH.BIN; then
    echo 'prog "RimWorld" app HBHOST.BIN RWLAUNCH.BIN'
  fi
  has_rtx_cp && echo 'prog "Cyberpunk 2077" app /RTXLAUNCH.BIN cp2077-app'
  for a in CONSOLE.BIN FILES.BIN; do
    on_disk "$a" && echo "prog \"$(label "$a")\" app HBHOST.BIN $a"
  done
  on_disk XFILES.BIN && echo 'prog "Files (X11)" folder XFILES.BIN'
  on_disk SOFFICE.BIN && echo 'prog "LibreOffice" libreoffice SOFFICE.BIN'
  emit_linux_app_entries
  on_disk XEYESR.BIN && echo 'prog "XEyes" xload XEYESR.BIN'
  on_disk XCALCR.BIN && echo 'prog "XCalc" app XCALCR.BIN'
} > "$T"

na=$(grep -c 'HBHOST.BIN' "$M" || true)
echo "[icewm-menu] $M: $na native entries ($(printf '%s\n' $APPS | wc -l) pinned apps, $(printf '%s\n' $GAMES | wc -l) pinned games)"
