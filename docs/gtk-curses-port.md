# curses + GTK 3 for HobbyOS user programs (IceWM desktop)

Status: both toolkits build from the `third_party/x11` stage pipeline and have
in-tree acceptance programs that run under the IceWM session.

| Toolkit | Version | Artifacts (per arch) | Stage | Acceptance binary |
|---|---|---|---|---|
| ncursesw | 6.5 | `prefix/lib/libncursesw.a`, `libtinfow.a`, `include/ncursesw/` | `--stage curses` | `/CURSES.BIN` |
| GTK | 3.24.43 | `prefix/lib/libgtk-3.a`, `libgdk-3.a`, + static deps | `--stage gtk` | `/GTK.BIN` |

Build (arm shown; `--arch intel` for x86_64):

```sh
bash third_party/x11/build.sh --arch arm --stage curses -j8
bash third_party/x11/build.sh --arch arm --stage gtk    -j8
```

Note: everything is static (`-Ddefault_library=static`). A user program
links `libc.a` plus the vendor archives; the Makefile's `CURSES.BIN`/`GTK.BIN`
rules are the reference link lines. GTK needs `--start-group` because the
archive set is cyclic.

## curses

- `terminfo` entry `hbterm` is compiled with the host `tic` and installed to
  `/TERMINFO/h/hbterm` (HobbyOS ncurses has no hashed database support).
- `TERM=hbterm` is exported by `src/user/x11sess/xsession.c` for every desktop
  child, so menu-launched programs inherit it.
- Three ncurses patches: an empty `TERM` defaults to `hbterm`; TIOCGWINSZ
  works without `isatty()`; and because the desktop terminal sends LF for
  Enter (there is no line discipline), `nonl()` programs see CR — the
  contract a real terminal provides.  This last one is what lets nano's
  `^M`/Enter key binding fire.
- Programs run in the desktop terminal through `HBHOST.BIN <PROG>` (the menu's
  "All programs" entries do exactly this) or via `/XSTART.TXT`.
- The GNU nano 8.7 port now builds against this ncurses (`NANO_OBJS` no
  longer carries the local shim) and links `libncursesw.a`/`libtinfow.a`.
  The old shim (`src/user/nano/hb_curses.[ch]`) remains only for the xcrypt
  roguelike and its host test.
- Terminal size comes from the `ESC ] V 1 ~` / `ESC ] S <rows>;<cols> ~`
  handshake implemented by `src/libc/src/ioctl.c` and
  `src/user/graphics/window.c`; a reflow re-sends the message and ncurses
  raises `KEY_RESIZE`.

Verified (IceWM, QEMU arm, serial + screenshot):

```
[X] [HBHOST] CURSES.BIN pid=17 window=0xa00002
[CURSES] init term=hbterm rows=53 cols=99 colors=0 tigetstr(cup)=1
[CURSES] exit keys=10 frames=911 f1=0 enter=0
```

The window shows the demo's dashed box, numbered menu, progress bar and help
line at full size.

## GTK 3

Static GTK 3.24.43 with the X11 backend, built on the native X11 stack:

- GLib 2.80.5, pcre2 10.44, libffi 3.4.6, harfbuzz 8.5.0, cairo 1.18.0
  (xlib + glib, no xcb), pango 1.52.2 (bundled fribidi), gdk-pixbuf 2.42.12
  (PNG/JPEG builtin), atk 2.38.0, libepoxy 1.5.10 (GLX enabled), libXi.
- `libgtk-3.a` and friends are installed in `build/<arch>/prefix`; the
  `gtk+-3.0.pc` there can be used with `PKG_CONFIG_LIBDIR` pointing at both
  `lib/pkgconfig` and `share/pkgconfig` (xorgproto lives in the latter).
- The GTK demo (`src/user/gtk_demo.c`) does `gtk_init_check`, opens a window,
  draws a cairo gradient in a `GtkDrawingArea`, offers a Quit button, and
  self-quits after six seconds. `xsession.c` starts `/GTK.BIN` next to the
  xeyes demo so a boot exercises the stack; the IceWM menu also lists it.

Verified (IceWM, QEMU arm, serial + screenshot):

```
[XSESS] spawned /GTK.BIN pid=13
[X] [GTK] starting (argv0=GTK.BIN)
[X] [GTK] init ok
[X] [GTK] window shown
[X] [GTK] draw ok (404x181)
[X] [GTK] timeout quit
[X] [GTK] main returned
[XSESS] child pid=13 exited status=0
```

The screenshot shows the decorated "HobbyOS GTK 3 Demo" window (label, cairo
gradient with "GTK 3.24 on HobbyOS", Quit button) beside xeyes on the IceWM
taskbar.

## Build-host requirements

The GTK build needs runnable (host) copies of GLib's code generators; the
target ones are aarch64/x86_64-none-elf executables. `build-gtk.sh` points the
prefix's `glib-compile-resources`, `glib-compile-schemas`, `gio-querymodules`,
`glib-genmarshal` and `gdk-pixbuf-pixdata` at Homebrew's copies, and keeps
GLib's own Python `gdbus-codegen` (2.88's generator emits APIs 2.80 lacks).
Host packages used: `glib`, `gdk-pixbuf`, `mesa` (GL/GLX headers), `e2fsprogs`
(for `ROOT_FS=ext4` images).

The meson cross files answer the configure probes GTK's deps cannot run under
a bare-metal target (`ipc_rmid_deferred_release`, `va_val_copy`, format macros),
and the `[properties]` blocks carry `have_c99_vsnprintf`, `growing_stack`,
`have_strlcpy = false`, etc.

## Libc surface added for these ports

GLib/GTK exercised gaps in the HobbyOS sysroot; all are implemented (not
stubbed away) in `src/libc`:

| Area | Additions |
|---|---|
| POSIX files | `creat`, `fstatat`, `openat`, `dirfd`, `faccessat`, `fdopendir`, `utimensat`, `futimens`, `chown`/`lchown` (no-op, no owners), `rewinddir`, `dup`, `dup2` |
| stdio | `freopen`, `fscanf`/`vfscanf`, `getc_unlocked`/`putc_unlocked`, `flockfile` family |
| threads | `pthread_condattr_setclock`, `pthread_get/setaffinity_np` |
| math | float wrappers (`sinf`…), `exp`, `acos`, `hypot`, `log2/10`, `exp2`, `expm1`, `log1p`, `sinh/cosh/tanh`, `cbrt`, `lrint`, `sincos` |
| headers | `net/if.h`, `sys/ipc.h`, `sys/shm.h` (ENOSYS), `err.h`, `memory.h`, `sys/poll.h`; IPv4/IPv6 multicast predicates and socket constants |
| runtime | `__clear_cache`, weak `__fe_getround`/`__fe_raise_inexact`, `__(u)divti3`/`__(u)modti3` |

## Known limits (honest)

- No `atk-bridge-2.0` (no at-spi/DBus screen-reader bridge); GTK is patched to
  build without it.
- No print backends and no loadable input-method modules: both are `dlopen`
  shared objects, which the static port does not ship. GTK's built-in
  immodules are compiled in; printing reports "no backend".
- No SysV SHM: cairo's MIT-SHM path is compiled but the X server does not
  advertise the extension, so it falls back to `XPutImage`.
- No mounts, no IPv6: GIO's volume monitor reports nothing and glib's
  `if_nameindex` knows the single `eth0`/`lo` pair.
- GTK's media/GStreamer, CUPS and Wayland/Broadway backends are disabled.
- Startup is heavy (17.5 MB flat binary); first paint under QEMU takes a few
  seconds.
