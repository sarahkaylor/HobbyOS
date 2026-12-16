#ifndef HOBBYOS_PATH_H
#define HOBBYOS_PATH_H

/*
 * Canonical default PATH for HobbyOS user environments.
 *
 * The Linux-ABI / Debian userland comes first so standard names resolve
 * exactly as they do on Debian (this also makes `#!/usr/bin/env bash` work):
 *   /usr/local/sbin /usr/local/bin /usr/sbin /usr/bin /sbin /bin
 *
 * The native HobbyOS directories follow:
 *   /APPS   native apps installed by the package manager (.BIN)
 *   /TOOLS  in-OS build toolchain (clang, lld, make, mtools, tar, .BIN)
 *   /       flat native command-line programs (SH.BIN, LS.BIN, ...)
 *
 * The native shell exports this value, the X session seeds every desktop
 * child with it, and execvpe() falls back to it when PATH is unset.
 * tools/pkg/stage_apt_stack.py and tools/chrome/mk_debian13_rootfs.sh write
 * the same value into sh/bash startup files; tools/host/default_path_test.py
 * keeps the copies in sync.
 */
#define HOBBYOS_DEFAULT_PATH \
  "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:/APPS:/TOOLS:/"

#endif /* HOBBYOS_PATH_H */
