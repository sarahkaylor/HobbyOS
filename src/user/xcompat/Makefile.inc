# src/user/xcompat/Makefile.inc - the compat DSO tree (lane L4).
#
# Wired into the top-level Makefile by the integrator with ONE line, placed
# after HOST_CC/HOST_CFLAGS are defined (Makefile:2965) and after the last
# `host_tests:` aggregation:
#
#     include src/user/xcompat/Makefile.inc
#
# Nothing else in the top-level file changes.
#
# Why these DSOs do not use USER_CC:
#
#   src/user/xcompat/* are **Linux-ABI shared objects**, not HobbyOS native
#   images.  The compat class runs a real glibc program whose ld.so
#   dlopen()s "libX11.so.6" / "libasound.so.2" from the game's search path,
#   so those files must be SysV ELF shared objects with the real sonames,
#   built -fPIC -shared, and they must not carry a DT_NEEDED on libc.so.6
#   (a DSO the loader maps before ld.so has finished must not drag glibc's
#   loader into its own symbol resolution).  So they are built with HOST_CC
#   (clang, x86-64 Linux), -nostdlib, and talk to the kernel through raw
#   syscalls.
#
#   The USER_CC path cannot produce them: USER_CFLAGS is
#   --target=x86_64-none-elf -ffreestanding -nostdinc (Makefile:279) and the
#   user link rules use crt0 + src/user/linker.ld + PT_INTERP /LDHOBBY.SO
#   (Makefile:319, :950), i.e. the *native* ABI class, which is exactly the
#   one a compat DSO must not use.  ARCH=aarch64 skips the DSOs entirely
#   (AD-8: compat is x86_64-only).
#
#   The host test, by contrast, is an ordinary host binary and joins
#   `make host_tests` like every other Tier-1 test.

# Standalone use (`make -f src/user/xcompat/Makefile.inc ...`) needs the host
# toolchain variables; inside the top-level Makefile these are already set
# (Makefile:2965) and ?= leaves them alone.
HOST_CC ?= clang

XCOMPAT_DIR   = src/user/xcompat
XCOMPAT_OBJ   = obj/xcompat
# -ffreestanding: this is not a hosted program, and it stops clang assuming
# it may call into libc for anything it does not inline (xrt.c supplies the
# byte primitives it emits anyway, so the DSO ends up with zero undefined
# symbols -- see the comment at the top of xrt.c).
# The compat ABI is x86_64 SysV ELF no matter what the build host is, so the
# triple is stated rather than inherited: on a macOS/arm64 host the default is
# an arm64 Darwin target, which compiles arm64 objects and then hands them to
# ld64.lld ("unknown argument '-z'").
XCOMPAT_TARGET = --target=x86_64-linux-gnu
XCOMPAT_CFLAGS = -O2 -Wall -Wextra -Wno-unused-parameter -std=c11 -ffreestanding \
                 $(XCOMPAT_TARGET)
# A/B knob for the L34 event-display stamp: `make XCOMPAT_NO_EVENT_DISPLAY=1
# xcompat_dsos` builds the pre-fix behaviour so m3_window_probe's regression
# row can be shown failing on the old bytes and passing on the new ones.
XCOMPAT_NOSTAMP_DEF = $(if $(XCOMPAT_NO_EVENT_DISPLAY),-DXCOMPAT_NO_EVENT_DISPLAY,)
XCOMPAT_DSOFLAGS = -shared -fPIC -fvisibility=hidden -nostdlib \
                   -fno-stack-protector -fno-asynchronous-unwind-tables \
                   -Wl,-z,now -Wl,--hash-style=gnu \
                   $(XCOMPAT_TARGET) -fuse-ld=lld

# -fuse-ld=lld is not decoration: these are x86_64 SysV ELF DSOs built from a
# host that may be macOS, where clang's default linker is Apple's ld -- which
# answers "-z now" with "ld: unknown options: -z --hash-style=gnu -soname" and
# links nothing.  lld is already a hard requirement of this tree (the kernel is
# linked with it), so naming it here costs a Linux host nothing.

XCOMPAT_LIBX11    = $(XCOMPAT_OBJ)/libX11.so.6
XCOMPAT_LIBASOUND = $(XCOMPAT_OBJ)/libasound.so.2
# libudev.so.1: SDL's joystick stage must be able to initialise with zero
# devices, or SDL_Init rolls the just-started video subsystem back (measured;
# docs/rimworld-launch-log.md §11).  Same rules as the rest: real soname, no
# DT_NEEDED, no libc.
XCOMPAT_LIBUDEV   = $(XCOMPAT_OBJ)/libudev.so.1
# libXi.so.6: Unity resolves its XInput2 entry points out of this handle and
# calls XIGrabTouchBegin without a NULL check right after the window is shown
# (measured: PC=0 with the Display* in rdi, docs/rimworld-launch-log.md §19).
# A missing soname is not a survivable "extension absent" here, so the DSO
# exists and every XI name answers "no device, no grab".
XCOMPAT_LIBXI     = $(XCOMPAT_OBJ)/libXi.so.6
# The six X *extension* client libraries steamclient.so / steamui.so /
# steamwebhelper carry DT_NEEDED edges on.  A missing soname is a load failure
# for the whole client (xt_null.c explains why "the server lacks it" is not a
# defence), and the union of names the Steam binaries import from them is
# required-xt.txt.  One source, six sonames: every entry point is a stub that
# answers "no such extension", which is what a client already handles.
XCOMPAT_XT_SONAMES = libXrandr.so.2 libXrender.so.1 libXfixes.so.3 \
                     libXtst.so.6 libXcomposite.so.1 libXdamage.so.1
XCOMPAT_XT_DSOS    = $(addprefix $(XCOMPAT_OBJ)/,$(XCOMPAT_XT_SONAMES))
# libXext.so.6 is the one extension library with real code in libX11 already:
# it exports ONLY the six names libX11 does not implement (xext_null.c says
# why shadowing the other seven would disable MIT-SHM for the whole session).
XCOMPAT_LIBXEXT   = $(XCOMPAT_OBJ)/libXext.so.6
# PulseAudio is FMOD's *first* choice (libpulse-simple.so.0, which pulls
# libpulse.so.0 through DT_NEEDED on a real system).  Both sonames are built
# from the same source; see pulse_null.c for why the export set is a union.
XCOMPAT_LIBPULSE_SIMPLE = $(XCOMPAT_OBJ)/libpulse-simple.so.0
XCOMPAT_LIBPULSE        = $(XCOMPAT_OBJ)/libpulse.so.0

# The compat class is x86_64-only (docs/linux-abi.md §2, plan AD-8).
XCOMPAT_DSOS_ENABLED = $(if $(filter intel,$(ARCH)),1,0)

# ---- the DSOs ---------------------------------------------------------

$(XCOMPAT_LIBX11): $(XCOMPAT_DIR)/libx11.c $(XCOMPAT_DIR)/xcore.c \
                   $(XCOMPAT_DIR)/xrt.c $(XCOMPAT_DIR)/xabi.h \
                   $(XCOMPAT_DIR)/xcore.h
	@mkdir -p $(XCOMPAT_OBJ)
	$(HOST_CC) $(XCOMPAT_CFLAGS) $(XCOMPAT_NOSTAMP_DEF) $(XCOMPAT_DSOFLAGS) \
	  -Wl,-soname,libX11.so.6 -o $@ \
	  $(XCOMPAT_DIR)/libx11.c $(XCOMPAT_DIR)/xcore.c $(XCOMPAT_DIR)/xrt.c

$(XCOMPAT_LIBASOUND): $(XCOMPAT_DIR)/alsa_null.c
	@mkdir -p $(XCOMPAT_OBJ)
	$(HOST_CC) $(XCOMPAT_CFLAGS) $(XCOMPAT_DSOFLAGS) \
	  -Wl,-soname,libasound.so.2 -o $@ $(XCOMPAT_DIR)/alsa_null.c \
	  $(XCOMPAT_DIR)/xrt.c

# One source, two sonames.  libpulse-simple.so.0 is what FMOD/SDL dlopen;
# libpulse.so.0 is what a real libpulse-simple would have pulled in.  Neither
# carries a DT_NEEDED edge to the other (the compat loader maps these DSOs
# before ld.so finishes), so both export the same union -- see the comment at
# the top of pulse_null.c.
$(XCOMPAT_LIBPULSE_SIMPLE): $(XCOMPAT_DIR)/pulse_null.c \
                            $(XCOMPAT_DIR)/pulse_abi.h $(XCOMPAT_DIR)/xrt.c
	@mkdir -p $(XCOMPAT_OBJ)
	$(HOST_CC) $(XCOMPAT_CFLAGS) $(XCOMPAT_DSOFLAGS) \
	  -Wl,-soname,libpulse-simple.so.0 -o $@ \
	  $(XCOMPAT_DIR)/pulse_null.c $(XCOMPAT_DIR)/xrt.c

$(XCOMPAT_LIBPULSE): $(XCOMPAT_DIR)/pulse_null.c $(XCOMPAT_DIR)/pulse_abi.h \
                     $(XCOMPAT_DIR)/xrt.c
	@mkdir -p $(XCOMPAT_OBJ)
	$(HOST_CC) $(XCOMPAT_CFLAGS) $(XCOMPAT_DSOFLAGS) \
	  -Wl,-soname,libpulse.so.0 -o $@ \
	  $(XCOMPAT_DIR)/pulse_null.c $(XCOMPAT_DIR)/xrt.c

$(XCOMPAT_LIBUDEV): $(XCOMPAT_DIR)/udev_null.c $(XCOMPAT_DIR)/udev_abi.h
	@mkdir -p $(XCOMPAT_OBJ)
	$(HOST_CC) $(XCOMPAT_CFLAGS) $(XCOMPAT_DSOFLAGS) \
	  -Wl,-soname,libudev.so.1 -o $@ $(XCOMPAT_DIR)/udev_null.c

$(XCOMPAT_LIBXI): $(XCOMPAT_DIR)/xi_null.c $(XCOMPAT_DIR)/xrt.c
	@mkdir -p $(XCOMPAT_OBJ)
	$(HOST_CC) $(XCOMPAT_CFLAGS) $(XCOMPAT_DSOFLAGS) \
	  -Wl,-soname,libXi.so.6 -o $@ $(XCOMPAT_DIR)/xi_null.c $(XCOMPAT_DIR)/xrt.c

# One recipe, six outputs: the soname is the only difference, so the rule is
# stated once and each target passes its own name through $@.
$(XCOMPAT_XT_DSOS): $(XCOMPAT_DIR)/xt_null.c
	@mkdir -p $(XCOMPAT_OBJ)
	$(HOST_CC) $(XCOMPAT_CFLAGS) $(XCOMPAT_DSOFLAGS) \
	  -Wl,-soname,$(notdir $@) -o $@ $(XCOMPAT_DIR)/xt_null.c

$(XCOMPAT_LIBXEXT): $(XCOMPAT_DIR)/xext_null.c
	@mkdir -p $(XCOMPAT_OBJ)
	$(HOST_CC) $(XCOMPAT_CFLAGS) $(XCOMPAT_DSOFLAGS) \
	  -Wl,-soname,libXext.so.6 -o $@ $(XCOMPAT_DIR)/xext_null.c

ifeq ($(XCOMPAT_DSOS_ENABLED),1)
xcompat_dsos: $(XCOMPAT_LIBX11) $(XCOMPAT_LIBASOUND) $(XCOMPAT_LIBPULSE_SIMPLE) \
              $(XCOMPAT_LIBPULSE) $(XCOMPAT_LIBUDEV) $(XCOMPAT_LIBXI) \
              $(XCOMPAT_XT_DSOS) $(XCOMPAT_LIBXEXT)
else
xcompat_dsos:
	@echo "xcompat: DSOs are x86_64-only (ARCH=$(ARCH)); skipped"
endif
.PHONY: xcompat_dsos

# ---- a traced copy of libX11, for gate debugging ---------------------- *
# -DXC_TRACE compiles the per-call trace in (xtr in libx11.c writes to fd 2,
# which is the serial console for a desktop-launched compat process).  Same
# source, same flags: the only difference is the trace macro, so a traced run
# is evidence about the shipped code path, not a special build.  Kept in a
# separate directory so `make xcompat_dsos` and the host test keep using the
# quiet DSO.
XCOMPAT_LIBX11_TRACE = $(XCOMPAT_OBJ)/trace/libX11.so.6

$(XCOMPAT_LIBX11_TRACE): $(XCOMPAT_DIR)/libx11.c $(XCOMPAT_DIR)/xcore.c \
                         $(XCOMPAT_DIR)/xrt.c $(XCOMPAT_DIR)/xabi.h \
                         $(XCOMPAT_DIR)/xcore.h
	@mkdir -p $(XCOMPAT_OBJ)/trace
	$(HOST_CC) $(XCOMPAT_CFLAGS) $(XCOMPAT_NOSTAMP_DEF) $(XCOMPAT_DSOFLAGS) -DXC_TRACE \
	  -Wl,-soname,libX11.so.6 -o $@ \
	  $(XCOMPAT_DIR)/libx11.c $(XCOMPAT_DIR)/xcore.c $(XCOMPAT_DIR)/xrt.c

xcompat_dsos_trace: $(XCOMPAT_LIBX11_TRACE)
.PHONY: xcompat_dsos_trace

# ---- the F4 export gate ----------------------------------------------- *
# Every symbol Unity's SDL dlsyms from libX11.so.6 must be exported by the
# DSO.  required-libx11.txt is generated from the game binary (tools/
# gen_exports.py) and checked in, so this runs without the game present.
#
# A missing symbol is a hard failure: SDL's X11 driver resolves the whole
# block at once and silently falls back to another video driver if any name
# is absent, which would look like "no window" much later and much more
# confusingly.
XCOMPAT_EXPORTS_CHECK = $(XCOMPAT_OBJ)/.exports-ok

$(XCOMPAT_EXPORTS_CHECK): $(XCOMPAT_LIBX11) $(XCOMPAT_DIR)/required-libx11.txt
	@mkdir -p $(XCOMPAT_OBJ)
	@test -f $(XCOMPAT_LIBX11) || { 	  echo "xcompat: $(XCOMPAT_LIBX11) is missing (build xcompat_dsos)"; 	  exit 1; }
	@nm -D --defined-only $(XCOMPAT_LIBX11) | \
	  awk '$$2 ~ /^[TWi]$$/ {print $$3}' | sed 's/@.*//' | LC_ALL=C sort -u \
	  > $(XCOMPAT_OBJ)/libX11.exports
	@miss=$$(LC_ALL=C comm -23 $(XCOMPAT_DIR)/required-libx11.txt \
	          $(XCOMPAT_OBJ)/libX11.exports); \
	if [ -n "$$miss" ]; then \
	  echo "xcompat: libX11.so.6 is missing required symbols:"; \
	  echo "$$miss" | sed 's/^/  /'; exit 1; fi
	@echo "xcompat: libX11.so.6 exports all $$(wc -l < $(XCOMPAT_DIR)/required-libx11.txt) required symbols"
	@touch $@

xcompat_exports_check: $(XCOMPAT_EXPORTS_CHECK)
.PHONY: xcompat_exports_check

# ---- the PulseAudio export gate --------------------------------------- *
# Same rule as libX11: the set is measured from the game binary
# (required-pulse.txt, 21 names) and checked in, so this runs with no game
# present.  Both sonames must carry the full union: FMOD dlopens
# libpulse-simple.so.0 and resolves the async names through it, which on a
# real system happens via that DSO's DT_NEEDED on libpulse.so.0 -- an edge
# these shims deliberately do not have.
#
# The same rule also asserts the no-DT_NEEDED contract on both pulse DSOs: the
# loader maps them before ld.so has finished, so a dependency edge would drag
# glibc's own resolution into a DSO that must stand alone.
XCOMPAT_PULSE_CHECK = $(XCOMPAT_OBJ)/.pulse-exports-ok

$(XCOMPAT_PULSE_CHECK): $(XCOMPAT_LIBPULSE_SIMPLE) $(XCOMPAT_LIBPULSE) \
                        $(XCOMPAT_DIR)/required-pulse.txt
	@mkdir -p $(XCOMPAT_OBJ)
	@for so in $(XCOMPAT_LIBPULSE_SIMPLE) $(XCOMPAT_LIBPULSE); do \
	  nm -D --defined-only $$so | \
	    awk '$$2 ~ /^[TWi]$$/ {print $$3}' | sed 's/@.*//' | LC_ALL=C sort -u \
	    > $$so.exports; \
	  miss=$$(LC_ALL=C comm -23 $(XCOMPAT_DIR)/required-pulse.txt $$so.exports); \
	  if [ -n "$$miss" ]; then \
	    echo "xcompat: $$so is missing required pulse symbols:"; \
	    echo "$$miss" | sed 's/^/  /'; exit 1; fi; \
	  if readelf -d $$so | grep -q '(NEEDED)'; then \
	    echo "xcompat: $$so has a DT_NEEDED edge; compat DSOs must be free of them"; \
	    exit 1; fi; \
	  echo "xcompat: $$(basename $$so) exports all $$(wc -l < $(XCOMPAT_DIR)/required-pulse.txt) required pulse symbols, 0 DT_NEEDED"; \
	done
	@touch $@

xcompat_pulse_check: $(XCOMPAT_PULSE_CHECK)
.PHONY: xcompat_pulse_check

# ---- the libudev export gate ------------------------------------------ *
# Same rule again, and one extra assertion that matters more here than
# anywhere else: the SONAME must be exactly libudev.so.1.  SDL dlopens that
# name and falls back to libudev.so.0; a DSO whose SONAME drifted would load
# by path but not by name, which looks like "the shim did nothing".
XCOMPAT_UDEV_CHECK = $(XCOMPAT_OBJ)/.udev-exports-ok

$(XCOMPAT_UDEV_CHECK): $(XCOMPAT_LIBUDEV) $(XCOMPAT_DIR)/required-udev.txt
	@mkdir -p $(XCOMPAT_OBJ)
	@nm -D --defined-only $(XCOMPAT_LIBUDEV) | \
	  awk '$$2 ~ /^[TWi]$$/ {print $$3}' | sed 's/@.*//' | LC_ALL=C sort -u \
	  > $(XCOMPAT_OBJ)/libudev.exports
	@miss=$$(LC_ALL=C comm -23 $(XCOMPAT_DIR)/required-udev.txt \
	          $(XCOMPAT_OBJ)/libudev.exports); \
	if [ -n "$$miss" ]; then \
	  echo "xcompat: libudev.so.1 is missing required symbols:"; \
	  echo "$$miss" | sed 's/^/  /'; exit 1; fi
	@if readelf -d $(XCOMPAT_LIBUDEV) | grep -q '(NEEDED)'; then \
	  echo "xcompat: libudev.so.1 has a DT_NEEDED edge; compat DSOs must be free of them"; \
	  exit 1; fi
	@son=$$(readelf -d $(XCOMPAT_LIBUDEV) | sed -n 's/.*SONAME.*\[\(.*\)\].*/\1/p'); \
	if [ "$$son" != "libudev.so.1" ]; then \
	  echo "xcompat: libudev SONAME is '$$son', must be libudev.so.1"; exit 1; fi
	@echo "xcompat: libudev.so.1 exports all $$(wc -l < $(XCOMPAT_DIR)/required-udev.txt) required udev symbols, 0 DT_NEEDED, SONAME ok"
	@touch $@

xcompat_udev_check: $(XCOMPAT_UDEV_CHECK)
.PHONY: xcompat_udev_check

# ---- the libXi export gate -------------------------------------------- *
# Unity resolves exactly these eight names out of the libXi.so.6 handle
# (tools/rw/x11-symbols.txt, measured from the game binary) and calls
# XIGrabTouchBegin without a NULL check.  A missing export is the same jump to
# address 0 that this DSO exists to remove, so the set is checked in the build.
XCOMPAT_XI_CHECK = $(XCOMPAT_OBJ)/.xi-exports-ok

$(XCOMPAT_XI_CHECK): $(XCOMPAT_LIBXI) $(XCOMPAT_DIR)/required-xi.txt
	@nm -D --defined-only $(XCOMPAT_LIBXI) | \
	  awk '$$2 ~ /^[TWi]$$/ {print $$3}' | sed 's/@.*//' | LC_ALL=C sort -u \
	  > $(XCOMPAT_OBJ)/libXi.exports
	@miss=$$(LC_ALL=C comm -23 $(XCOMPAT_DIR)/required-xi.txt \
	          $(XCOMPAT_OBJ)/libXi.exports); \
	if [ -n "$$miss" ]; then \
	  echo "xcompat: libXi.so.6 is missing required symbols:"; \
	  echo "$$miss" | sed 's/^/  /'; exit 1; fi
	@if readelf -d $(XCOMPAT_LIBXI) | grep -q '(NEEDED)'; then \
	  echo "xcompat: libXi.so.6 has a DT_NEEDED edge; compat DSOs must be free of them"; \
	  exit 1; fi
	@echo "xcompat: libXi.so.6 exports all $$(wc -l < $(XCOMPAT_DIR)/required-xi.txt) required XI2 symbols, 0 DT_NEEDED"
	@touch $@

xcompat_xi_check: $(XCOMPAT_XI_CHECK)
.PHONY: xcompat_xi_check

# ---- the X extension export gate -------------------------------------- *
# Each of the six sonames must export the union of what the Steam binaries
# import from that family, carry ITS OWN soname, and have no DT_NEEDED edge.
# Checked per soname: lidst of extensions is a runtime property, the soname is
# how ld.so finds the file at all.
XCOMPAT_XT_CHECK = $(XCOMPAT_OBJ)/.xt-exports-ok

$(XCOMPAT_XT_CHECK): $(XCOMPAT_XT_DSOS) $(XCOMPAT_DIR)/required-xt.txt
	@nm -D --defined-only $(XCOMPAT_XT_DSOS) | \
	  awk '$$2 ~ /^[TWi]$$/ {print $$3}' | sed 's/@.*//' | LC_ALL=C sort -u \
	  > $(XCOMPAT_OBJ)/xt.exports
	@miss=$$(LC_ALL=C comm -23 $(XCOMPAT_DIR)/required-xt.txt \
	          $(XCOMPAT_OBJ)/xt.exports); \
	if [ -n "$$miss" ]; then \
	  echo "xcompat: the X extension DSOs are missing required symbols:"; \
	  echo "$$miss" | sed 's/^/  /'; exit 1; fi
	@for so in $(XCOMPAT_XT_SONAMES); do \
	  f=$(XCOMPAT_OBJ)/$$so; \
	  if readelf -d $$f | grep -q '(NEEDED)'; then \
	    echo "xcompat: $$so has a DT_NEEDED edge; compat DSOs must be free of them"; \
	    exit 1; fi; \
	  son=$$(readelf -d $$f | sed -n 's/.*SONAME.*\[\(.*\)\].*/\1/p'); \
	  if [ "$$son" != "$$so" ]; then \
	    echo "xcompat: $$f SONAME is '$$son', must be $$so"; exit 1; fi; \
	done
	@echo "xcompat: $(words $(XCOMPAT_XT_SONAMES)) X extension DSOs export all $$(wc -l < $(XCOMPAT_DIR)/required-xt.txt) required symbols, 0 DT_NEEDED, SONAMEs ok"
	@touch $@

xcompat_xt_check: $(XCOMPAT_XT_CHECK)
.PHONY: xcompat_xt_check

# ---- the libXext export gate ------------------------------------------- *
# Exactly six names, and NO shadowing: the gate fails if libXext.so.6 defines
# anything outside required-xext.txt, because a duplicate XShmAttach there
# would win the global-scope lookup ahead of libX11's real implementation.
XCOMPAT_XEXT_CHECK = $(XCOMPAT_OBJ)/.xext-exports-ok

$(XCOMPAT_XEXT_CHECK): $(XCOMPAT_LIBXEXT) $(XCOMPAT_DIR)/required-xext.txt
	@nm -D --defined-only $(XCOMPAT_LIBXEXT) | \
	  awk '$$2 ~ /^[TWi]$$/ {print $$3}' | sed 's/@.*//' | LC_ALL=C sort -u \
	  > $(XCOMPAT_OBJ)/libXext.exports
	@miss=$$(LC_ALL=C comm -23 $(XCOMPAT_DIR)/required-xext.txt \
	          $(XCOMPAT_OBJ)/libXext.exports); \
	if [ -n "$$miss" ]; then \
	  echo "xcompat: libXext.so.6 is missing required symbols:"; \
	  echo "$$miss" | sed 's/^/  /'; exit 1; fi
	@extra=$$(LC_ALL=C comm -13 $(XCOMPAT_DIR)/required-xext.txt \
	           $(XCOMPAT_OBJ)/libXext.exports); \
	if [ -n "$$extra" ]; then \
	  echo "xcompat: libXext.so.6 defines symbols it must NOT shadow:"; \
	  echo "$$extra" | sed 's/^/  /'; exit 1; fi
	@if readelf -d $(XCOMPAT_LIBXEXT) | grep -q '(NEEDED)'; then \
	  echo "xcompat: libXext.so.6 has a DT_NEEDED edge"; exit 1; fi
	@echo "xcompat: libXext.so.6 exports exactly $$(wc -l < $(XCOMPAT_DIR)/required-xext.txt) symbols, shadows nothing, 0 DT_NEEDED"
	@touch $@

xcompat_xext_check: $(XCOMPAT_XEXT_CHECK)
.PHONY: xcompat_xext_check

# ---- host test (Tier 1) ----------------------------------------------- *
# The ABI differential needs the host's own X11 headers.  They are optional:
# without <X11/Xlib.h> the reference TU is compiled out and the test prints
# SKIP for that group (the pure-core tests still run).
#
# The probe is `-include <header>`, not a `#include` piped into the shell: a
# '#' inside a make variable starts a comment, and the old '\#' spelling
# reached the compiler as a non-directive (so the test was always "yes").
XCOMPAT_HAVE_X11 := $(shell echo | $(HOST_CC) -E -include X11/Xlib.h - \
                      >/dev/null 2>&1 && echo 1 || echo 0)
# ...and the PulseAudio ABI differential needs <pulse/...> (libpulse-dev).
# Optional for the same reason: the shim carries its own pulse_abi.h, and the
# reference rows are only an extra proof that the two agree.
XCOMPAT_HAVE_PULSE := $(shell echo | $(HOST_CC) -E -include pulse/sample.h - \
                        >/dev/null 2>&1 && echo 1 || echo 0)
# ...and the libudev opaque-type check needs <libudev.h> (libudev-dev).  It is
# *only* a differential on the opaque tags and dev_t: libudev has no public
# structures to diff, so without the header the group prints SKIP and the
# shim's own static asserts still run.
XCOMPAT_HAVE_UDEV := $(shell echo | $(HOST_CC) -E -include libudev.h - \
                       >/dev/null 2>&1 && echo 1 || echo 0)

XCOMPAT_TEST = xcompat_test_host
XCOMPAT_TEST_SRCS = src/host/xcompat_test.c src/host/xcompat_abi_mine.c \
                    src/user/xcompat/xcore.c
XCOMPAT_TEST_DEFS = -DXCOMPAT_HAVE_X11_REF=$(XCOMPAT_HAVE_X11) \
                    -DXCOMPAT_HAVE_PULSE_REF=$(XCOMPAT_HAVE_PULSE) \
                    -DXCOMPAT_HAVE_UDEV_REF=$(XCOMPAT_HAVE_UDEV) \
                    -DXCOMPAT_HAVE_REQUIRED=1 \
                    -Isrc/host -I$(XCOMPAT_DIR)
ifeq ($(XCOMPAT_HAVE_X11),1)
XCOMPAT_TEST_SRCS += src/host/xcompat_abi_ref.c
endif
ifeq ($(XCOMPAT_HAVE_PULSE),1)
XCOMPAT_TEST_SRCS += src/host/pulse_abi_ref.c
endif
ifeq ($(XCOMPAT_DSOS_ENABLED),1)
XCOMPAT_TEST_DEFS += -DXCOMPAT_DSO_PATH='"$(XCOMPAT_LIBX11)"' \
                     -DXCOMPAT_ALSA_PATH='"$(XCOMPAT_LIBASOUND)"' \
                     -DXCOMPAT_PULSE_SIMPLE_PATH='"$(XCOMPAT_LIBPULSE_SIMPLE)"' \
                     -DXCOMPAT_PULSE_PATH='"$(XCOMPAT_LIBPULSE)"' \
                     -DXCOMPAT_UDEV_PATH='"$(XCOMPAT_LIBUDEV)"'
XCOMPAT_TEST_DEPS  = $(XCOMPAT_LIBX11) $(XCOMPAT_LIBASOUND) \
                     $(XCOMPAT_LIBPULSE_SIMPLE) $(XCOMPAT_LIBPULSE) \
                     $(XCOMPAT_LIBUDEV)
else
XCOMPAT_TEST_DEPS  =
endif

$(XCOMPAT_TEST): $(XCOMPAT_TEST_SRCS) src/host/xcompat_abi_probe.h \
                 src/host/xcompat_abi_row.h $(XCOMPAT_DIR)/xcore.h \
                 $(XCOMPAT_DIR)/xabi.h $(XCOMPAT_DIR)/required-libx11.h \
                 $(XCOMPAT_DIR)/required-alsa.h $(XCOMPAT_DIR)/required-pulse.h \
                 $(XCOMPAT_DIR)/required-udev.h $(XCOMPAT_DIR)/udev_abi.h \
                 $(XCOMPAT_DIR)/pulse_abi.h $(XCOMPAT_TEST_DEPS)
	$(HOST_CC) -Wall -Wextra -g $(XCOMPAT_TEST_DEFS) -o $@ $(XCOMPAT_TEST_SRCS) -ldl

xcompat_test_run: $(XCOMPAT_TEST)
	./$(XCOMPAT_TEST)
# On the FARM tier, not on `host_tests` itself: this test dlopens x86_64 ELF
# DSOs into its own process, which a Mach-O process cannot do, so it is on
# HOST_TESTS_HOSTBOUND and `make host_tests` on macOS dispatches to the
# host-portable suite (Makefile: the host_tests/host_tests_linux ifeq).
# Hung off `host_tests` it silently joined the macOS gate and failed the job
# with "slice is not valid mach-o file" (measured 2026-11-25).
host_tests_linux: xcompat_test_run
.PHONY: xcompat_test_run
