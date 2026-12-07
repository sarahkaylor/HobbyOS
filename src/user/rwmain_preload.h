/*
 * rwmain_preload.h — Decision helper for src/user/rwmain.c:preload_gl_deps().
 *
 * Legacy softpipe/virgl Mesa libGL.so.1 has no DT_NEEDED for libX11.so.6 and
 * needs /LIB64/libX11.so.6 (xcompat ESC-pipe shim) preloaded with RTLD_GLOBAL.
 * On RTX (Zink/NVK over XHOBBY) or Debian 13 (system X11), preloading
 * /LIB64/libX11.so.6 hijacks real X11 and breaks Kopper/GLX.
 */
#ifndef RWMAIN_PRELOAD_H
#define RWMAIN_PRELOAD_H

#include <string.h>

static inline int rwmain_should_skip_xcompat_preload(const char *preload_env,
                                                     const char *mesa_drv,
                                                     const char *ld_path,
                                                     int has_sys_x11) {
  if (preload_env && preload_env[0] == '0')
    return 1;
  if (preload_env && preload_env[0] != '\0')
    return 0; /* caller explicitly requested a custom preload list */
  if (mesa_drv && strcmp(mesa_drv, "zink") == 0)
    return 1;
  if (ld_path && strstr(ld_path, "/CP/X11/lib") != NULL)
    return 1;
  if (has_sys_x11)
    return 1;
  return 0;
}

#endif /* RWMAIN_PRELOAD_H */
