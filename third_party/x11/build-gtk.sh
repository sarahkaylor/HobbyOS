# shellcheck shell=bash
# build-gtk.sh -- stage `gtk` (lane gtk), sourced by build.sh.
#
# Builds GTK 3.24 and its dependency closure as STATIC libraries for the
# HobbyOS sysroot, on top of the clientlibs/extlibs X11 prefix:
#
#   pcre2 -> libffi -> glib (glib/gobject/gio/gmodule/gthread)
#   harfbuzz -> cairo -> pango -> gdk-pixbuf -> atk -> libepoxy -> gtk3
#
# Everything is built against the same prefix, so each package's .pc lands
# in <prefix>/lib/pkgconfig and the next one finds it through the
# prefix-confined pkg-config wrapper.  GTK's X11 backend uses the real
# libX11/libXrender from clientlibs; its input method modules are compiled
# in ("builtin_immodules=backend") so no module files are needed at run
# time.  GL is disabled at the epoxy and GTK level: the DDX has no GLX and
# GTK's GL paths are optional for normal widgets.
#
# Deliberately OFF: NLS/gettext (no libintl in the sysroot), introspection
# (no gobject-introspection), CUPS/colord/cloudproviders/tracker, Wayland
# and Broadway backends, libmount/selinux/xattr in GLib, TIFF/GIF in the
# pixbuf loaders, GTK demos/tests/man pages.

# zlib's clientlibs build installs the archive but no .pc; GLib's meson
# asks for dependency('zlib'), so publish the canonical file once.
_gtk_zlib_pc() {
  mkdir -p "$HB_PREFIX/lib/pkgconfig"
  cat > "$HB_PREFIX/lib/pkgconfig/zlib.pc" <<EOF
prefix=$HB_PREFIX
exec_prefix=\${prefix}
libdir=\${prefix}/lib
includedir=\${prefix}/include

Name: zlib
Description: zlib compression library
Version: 1.3.1
Libs: -L\${libdir} -lz
Cflags: -I\${includedir}
EOF
}

_gtk_pcre2() {
  hb_autotools pcre2 pcre2-10.44.tar.gz -- \
    --enable-pcre2-8 --disable-pcre2-16 --disable-pcre2-32 \
    --disable-pcre2grep-callout --disable-pcre2grep-jit \
    --disable-jit
}

_gtk_libffi() {
  hb_autotools libffi libffi-3.4.6.tar.gz -- \
    --disable-docs --disable-multi-os-directory
}

_gtk_glib() {
  hb_meson glib glib-2.80.5.tar.xz -- \
    -Dtests=false -Dinstalled_tests=false \
    -Dnls=disabled -Dman-pages=disabled -Ddocumentation=false \
    -Dselinux=disabled -Dlibmount=disabled -Dlibelf=disabled \
    -Dxattr=false -Dsysprof=disabled -Dglib_debug=disabled \
    -Dbsymbolic_functions=false
  # Build-time tools are target (aarch64/x86_64-none-elf) binaries, but the
  # host must RUN glib-compile-resources when GTK compiles its gresources.
  # Point the prefix's copies at the Homebrew tools: the gresource/gvariant
  # on-disk formats are stable across 2.80/2.88.
  local t
  for t in glib-compile-resources glib-compile-schemas gio-querymodules \
           glib-genmarshal gdk-pixbuf-pixdata; do
    if [ -x "/opt/homebrew/bin/$t" ] && [ -d "$HB_PREFIX/bin" ]; then
      printf '#!/bin/sh\nexec %s "$@"\n' "/opt/homebrew/bin/$t" > "$HB_PREFIX/bin/$t"
      chmod +x "$HB_PREFIX/bin/$t"
    fi
  done
  # gdbus-codegen is a Python script shipped with GLib: use 2.80's copy (a
  # 2.88 generator emits g_variant_builder_init_static, which 2.80 lacks).
  cat > "$HB_PREFIX/bin/gdbus-codegen" <<'PY'
#!/usr/bin/env python3
import os, sys
path = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', 'share', 'glib-2.0'))
sys.path.insert(0, path)
from codegen import codegen_main
sys.exit(codegen_main.codegen_main())
PY
  chmod +x "$HB_PREFIX/bin/gdbus-codegen"
}

_gtk_harfbuzz() {
  hb_meson harfbuzz harfbuzz-8.5.0.tar.xz -- \
    -Dglib=enabled -Dgobject=enabled -Dfreetype=enabled \
    -Dcairo=disabled -Dicu=disabled -Dchafa=disabled \
    -Dgraphite=disabled -Dgraphite2=disabled -Dgdi=disabled \
    -Ddirectwrite=disabled -Dcoretext=disabled -Dwasm=disabled \
    -Dtests=disabled -Ddocs=disabled -Dintrospection=disabled \
    -Dutilities=disabled -Dbenchmark=disabled
}

_gtk_cairo() {
  hb_meson cairo cairo-1.18.0.tar.gz -- \
    -Dxlib=enabled -Dxcb=disabled -Dxlib-xcb=disabled \
    -Dfontconfig=enabled -Dfreetype=enabled -Dpng=enabled -Dzlib=enabled \
    -Dglib=enabled -Dtee=disabled -Dspectre=disabled \
    -Dtests=disabled -Dgtk2-utils=disabled -Dgtk_doc=false \
    -Dsymbol-lookup=disabled
}

_gtk_pango() {
  hb_meson pango pango-1.52.2.tar.xz -- \
    -Dintrospection=disabled -Dgtk_doc=false -Dinstall-tests=false \
    -Dfontconfig=enabled -Dfreetype=enabled -Dcairo=enabled -Dxft=enabled \
    -Dlibthai=disabled -Dsysprof=disabled
}

_gtk_gdk_pixbuf() {
  hb_meson gdk-pixbuf gdk-pixbuf-2.42.12.tar.xz -- \
    -Dpng=enabled -Djpeg=enabled -Dtiff=disabled -Dgif=disabled \
    -Dothers=disabled -Dbuiltin_loaders=png,jpeg \
    -Dintrospection=disabled -Dgtk_doc=false -Ddocs=false -Dman=false \
    -Dtests=false -Dinstalled_tests=false -Dgio_sniffing=false
}

_gtk_atk() {
  hb_meson atk atk-2.38.0.tar.xz -- \
    -Ddocs=false -Dintrospection=false
}

_gtk_epoxy() {
  hb_meson libepoxy libepoxy-1.5.10.tar.gz -- \
    -Dglx=yes -Degl=no -Dx11=true -Dtests=false
}

_gtk_gtk3() {
  hb_meson gtk3 "gtk+-3.24.43.tar.xz" -- \
    -Dx11_backend=true -Dwayland_backend=false -Dbroadway_backend=false \
    -Dwin32_backend=false -Dquartz_backend=false \
    -Dxinerama=no -Dcloudproviders=false -Dprofiler=false -Dtracker3=false \
    -Dcolord=no -Dprint_backends= \
    -Dgtk_doc=false -Dman=false -Dintrospection=false \
    -Ddemos=false -Dexamples=false -Dtests=false -Dinstalled_tests=false \
    -Dbuiltin_immodules=all
}

stage_gtk() {
  hb_need_libcxx
  _gtk_zlib_pc
  _gtk_pcre2
  _gtk_libffi
  _gtk_glib
  _gtk_harfbuzz
  _gtk_cairo
  _gtk_pango
  _gtk_gdk_pixbuf
  _gtk_atk
  _gtk_epoxy
  _gtk_gtk3
}
