# shellcheck shell=bash
# build-curses.sh -- stage `curses` (lane curses), sourced by build.sh.
#
# Builds ncurses 6.5 as a static library pair for the HobbyOS sysroot:
#   lib/libncursesw.a  libtinfo.a  (panel/menu/form/c++ archives also land)
#   include/ncursesw/  ncurses.h, curses.h, term.h, panel.h, ...
#
# The target terminal is the desktop's terminal-mode grid.  The two
# patches/curses patches make the stock ncurses behave on it:
#   0001  Enter arrives as CR (no line discipline; the port's termios
#         reports ICRNL, so ncurses applies the ICRNL translation itself);
#   0002  TERM unset (the kernel desktop spawns children with an empty
#         environment) defaults to hbterm.
#
# The compiled hbterm description is produced here, not by ncurses' own
# terminfo database: curses/terminfo.src is compiled with the host `tic`
# into the disk tree at /TERMINFO/h/hbterm and into the prefix.  The
# library is configured with --disable-ext-colors: extended color pairs
# pull in <search.h> (tsearch), which the sysroot does not provide, and
# the HobbyOS terminal is monochrome anyway.

_curses_tic() {
  local tic
  for tic in "${HB_TIC:-}" /usr/bin/tic /opt/homebrew/bin/tic; do
    [ -n "$tic" ] && [ -x "$tic" ] && { printf '%s\n' "$tic"; return 0; }
  done
  hb_die "curses: no host tic found (needed to compile terminfo.src)"
}

_curses_terminfo() {
  local tic tmp; tic="$(_curses_tic)"
  tmp="$(mktemp -d "${TMPDIR:-/tmp}/hbterm.XXXXXX")"
  rm -rf "$tmp/out"; mkdir -p "$tmp/out"
  "$tic" -x -o "$tmp/out" "$HB_X11_DIR/curses/terminfo.src"
  # The HOST tic decides the database layout (macOS writes hashed
  # directories, Linux writes <first-char>/).  The HobbyOS ncurses build
  # has no hashed-db support, so it always looks under TERMINFO/h/: place
  # the compiled entry there explicitly instead of trusting tic's layout.
  local ent
  ent="$(find "$tmp/out" -type f -name hbterm | head -n 1)"
  test -n "$ent" || hb_die "curses: tic produced no hbterm entry"
  mkdir -p "$HB_PREFIX/share/terminfo/h" "$HB_DISK_DIR/TERMINFO/h"
  cp -f "$ent" "$HB_PREFIX/share/terminfo/h/hbterm"
  cp -f "$ent" "$HB_DISK_DIR/TERMINFO/h/hbterm"
  rm -rf "$tmp"
  test -s "$HB_DISK_DIR/TERMINFO/h/hbterm" \
    || hb_die "curses: TERMINFO/h/hbterm is empty"
  hb_log "curses: terminfo $(wc -c < "$HB_DISK_DIR/TERMINFO/h/hbterm") bytes -> TERMINFO/h/hbterm"
}

stage_curses() {
  local tb=ncurses-6.5.tar.gz
  # --disable-ext-colors: no <search.h> (see the header comment).
  # --without-progs: tic/infocmp are host tools here, not HobbyOS programs.
  # --disable-home-terminfo: no $HOME/.terminfo lookup on FAT.
  local cfg=(
    --without-progs --without-ada --without-manpages --without-tests
    --with-termlib --with-default-terminfo-dir=/TERMINFO
    --disable-home-terminfo --disable-ext-colors
    --with-build-cc="${CC_FOR_BUILD:-cc}"
    --with-tic-path="$(_curses_tic)"
    --with-infocmp-path="${HB_INFOCMP:-$(command -v infocmp || true)}"
  )
  hb_autotools ncurses "$tb" --install "install.libs install.includes" -- "${cfg[@]}"
  _curses_terminfo
}
