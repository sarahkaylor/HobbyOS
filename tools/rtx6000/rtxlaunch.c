/* tools/rtx6000/rtxlaunch.c — HobbyOS native RTX 6000 Ada launcher (RTXLAUNCH.BIN).
 *
 * Parameterized by NFS server IP (never hardcoded):
 *   1. Reads IPv4 string from /NFSSERVER (written onto disk image by run-vm211.sh)
 *   2. Else falls back to -DRTX_NFS_SERVER="..." if provided at compile time.
 *
 * Modes (selected via argv[1] or /RTXMODE):
 *   probe      - run /CP/VK + GL Zink + NVK + ntsync + vkd3d-proton probes:
 *                VKENUM, VKCUBEX, GL_PROBE, and Wine vkcube.exe / d3d12tri.exe
 *   rimworld   - launch RimWorld directly against XHOBBY (DISPLAY=:0) using
 *                CP/X11/lib:/CP/VK/lib:/LIB64:/RWDSO:/NFS so Zink GLX + NVK
 *                presents via DRM_IOCTL_HOBBYOS_PRESENT without HBHOST.BIN
 *   cp2077     - launch Cyberpunk2077.exe via Wine + vkd3d-proton + NVK + ntsync
 *   all        - probe -> rimworld -> cp2077 sequence
 *
 * Strictly obeys HobbyOS's HO_ENV_LEN (512 B) and COMPAT_MAX_ENV (24 entries).
 */
#include "libc.h"
#include <fcntl.h>
#include <sys/stat.h>

#ifndef RTX_EXPORT_CP
#define RTX_EXPORT_CP "/srv/nfs/rtx6000"
#endif

#ifndef RTX_EXPORT_GAME
#define RTX_EXPORT_GAME ""
#endif

#ifndef RTX_EXPORT_RW
#define RTX_EXPORT_RW ""
#endif

#ifndef RTX_WINEDEBUG
#define RTX_WINEDEBUG "err+all,fixme-all"
#endif

#ifndef RTX_WINE_CPUS
#define RTX_WINE_CPUS "8"
#endif

static char g_nfs_ip[64];

static void log_line(const char *tag, const char *msg) {
  char buf[256];
  snprintf(buf, sizeof(buf), "[RTX] %s %s\n", tag, msg);
  write(1, buf, strlen(buf));
}

static int read_first_line(const char *path, char *out, size_t sz) {
  int fd = open(path, O_RDONLY);
  if (fd < 0)
    return -1;
  ssize_t n = read(fd, out, sz - 1);
  close(fd);
  if (n <= 0)
    return -1;
  out[n] = '\0';
  for (size_t i = 0; i < (size_t)n; i++) {
    if (out[i] == '\r' || out[i] == '\n' || out[i] == ' ' || out[i] == '\t') {
      out[i] = '\0';
      break;
    }
  }
  return out[0] ? 0 : -1;
}

static int resolve_nfs_ip(void) {
  if (read_first_line("/NFSSERVER", g_nfs_ip, sizeof(g_nfs_ip)) == 0)
    return 0;
#ifdef RTX_NFS_SERVER
  if (RTX_NFS_SERVER[0] != '\0') {
    snprintf(g_nfs_ip, sizeof(g_nfs_ip), "%s", RTX_NFS_SERVER);
    return 0;
  }
#endif
  log_line("ERROR", "missing /NFSSERVER and compile-time RTX_NFS_SERVER");
  return -1;
}

static int mount_nfs(const char *export_path, const char *target) {
  if (!export_path || !export_path[0])
    return 0;
  char src[192];
  char msg[256];
  snprintf(src, sizeof(src), "%s:%s", g_nfs_ip, export_path);
  mkdir(target);
  int rc = mount(src, target);
  snprintf(msg, sizeof(msg), "%s -> %s rc=%d", src, target, rc);
  log_line("MOUNT", msg);
  return rc;
}

static int file_exists(const char *p) {
  struct stat st;
  return stat(p, &st) == 0;
}

static size_t env_total_bytes(char *const envp[]) {
  size_t total = 0;
  for (int i = 0; envp && envp[i]; i++)
    total += strlen(envp[i]) + 1;
  return total;
}

static int run_wait(const char *path, char *const argv[], char *const envp[],
                    const char *log_label) {
  size_t eb = env_total_bytes(envp);
  int ec = 0;
  while (envp && envp[ec]) ec++;
  if (eb > 510 || ec > 24) {
    char msg[128];
    snprintf(msg, sizeof(msg), "env overflow (%zu B, %d vars) for %s",
             eb, ec, log_label);
    log_line("ERROR", msg);
    return -1;
  }
  const int fdmap[3][2] = {{0, 0}, {1, 1}, {2, 2}};
  int pid = spawn_ex(path, argv, envp, fdmap, 3);
  if (pid < 0) {
    char msg[128];
    snprintf(msg, sizeof(msg), "spawn_ex %s failed errno=%d", log_label, errno);
    log_line("SPAWN", msg);
    return -1;
  }
  int st = 0;
  waitpid(pid, &st, 0);
  char msg[128];
  snprintf(msg, sizeof(msg), "%s pid=%d exit=0x%x", log_label, pid, st);
  log_line("WAIT", msg);
  return st;
}

static void check_dev_nodes(void) {
  log_line("DEV", file_exists("/dev/dri/renderD128") ? "/dev/dri/renderD128 present"
                                                     : "/dev/dri/renderD128 MISSING");
  log_line("DEV", file_exists("/dev/dri/card0") ? "/dev/dri/card0 present"
                                                : "/dev/dri/card0 absent");
  log_line("DEV", file_exists("/dev/ntsync") ? "/dev/ntsync present"
                                             : "/dev/ntsync absent");
}

static int run_probes(void) {
  int bad = 0;
  char *vk_env[] = {
    "DISPLAY=:0",
    "LD_LIBRARY_PATH=/CP/X11/lib:/CP/VK/lib:/LIB64",
    "VK_ICD_FILENAMES=/CP/VK/share/vulkan/icd.d/nouveau_icd.x86_64.json",
    "HOME=/EXT",
    NULL
  };
  if (file_exists("/VKENUM.ELF")) {
    char *av[] = {"/VKENUM.ELF", NULL};
    if (run_wait("/VKENUM.ELF", av, vk_env, "VKENUM") != 0) bad = 1;
  }
  if (file_exists("/VKCUBEX.ELF")) {
    char *av[] = {"/VKCUBEX.ELF", "--frames", "120", NULL};
    if (run_wait("/VKCUBEX.ELF", av, vk_env, "VKCUBEX") != 0) bad = 1;
  }
  if (file_exists("/GLPROBE.ELF")) {
    char *gl_env[] = {
      "DISPLAY=:0",
      "LD_LIBRARY_PATH=/CP/X11/lib:/CP/VK/lib:/LIB64",
      "VK_ICD_FILENAMES=/CP/VK/share/vulkan/icd.d/nouveau_icd.x86_64.json",
      "MESA_LOADER_DRIVER_OVERRIDE=zink",
      "LIBGL_DRIVERS_PATH=/CP/VK/lib/dri",
      NULL
    };
    char *av[] = {"/GLPROBE.ELF", NULL};
    if (run_wait("/GLPROBE.ELF", av, gl_env, "GLPROBE") != 0) bad = 1;
  }
  if (file_exists("/CP/WINE/bin/wine") && file_exists("/CP/P5/d3d12tri.exe")) {
    char *w_env[] = {
      "DISPLAY=:0",
      "PATH=/CP/WINE/bin:/bin",
      "LD_LIBRARY_PATH=/CP/X11/lib:/CP/VK/lib:/LIB64:/CP/WINE/lib",
      "VK_ICD_FILENAMES=/CP/VK/share/vulkan/icd.d/nouveau_icd.x86_64.json",
      "WINEPREFIX=/EXT/pfx",
      "WINEDLLPATH=/CP/WINE/lib/wine",
      "WINEDEBUG=" RTX_WINEDEBUG,
      "HOME=/EXT",
      NULL
    };
    char *av[] = {"/CP/WINE/bin/wine", "/CP/P5/d3d12tri.exe", NULL};
    if (run_wait("/CP/WINE/bin/wine", av, w_env, "d3d12tri.exe") != 0) bad = 1;
  }
  return bad;
}

static int run_rimworld(void) {
  const char *rw = file_exists("/NFS/RimWorldLinux") ? "/NFS/RimWorldLinux"
                 : file_exists("/NFS/RimWorldLinux.x86_64") ? "/NFS/RimWorldLinux.x86_64"
                 : NULL;
  if (!rw) {
    log_line("RIMWORLD", "/NFS/RimWorldLinux not found");
    return -1;
  }
  if (file_exists("/EXT/rwmanaged"))
    vfs_bind("/NFS/RimWorldLinux_Data/Managed", "/EXT/rwmanaged");
  /* Real CP/X11 libs MUST precede /LIB64 so Zink Kopper gets libxcb+X11-xcb
   * instead of xcompat's pipe shim, speaking directly to XHOBBY on :0. */
  char *rw_env[] = {
    "DISPLAY=:0",
    "LD_LIBRARY_PATH=/CP/X11/lib:/CP/VK/lib:/LIB64:/RWDSO:/NFS",
    "VK_ICD_FILENAMES=/CP/VK/share/vulkan/icd.d/nouveau_icd.x86_64.json",
    "MESA_LOADER_DRIVER_OVERRIDE=zink",
    "LIBGL_DRIVERS_PATH=/CP/VK/lib/dri",
    "HOME=/EXT",
    NULL
  };
  char *av[] = {
    (char *)rw,
    "-screen-fullscreen", "1",
    "-force-glcore",
    NULL
  };
  return run_wait(rw, av, rw_env, "RimWorld");
}

static int run_cp2077(void) {
  char exe[] = "/GAME/bin/x64/Cyberpunk2077.exe";
  if (!file_exists(exe)) {
    log_line("CP2077", "Cyberpunk2077.exe not found under /GAME");
    return -1;
  }
  /* Compact environment strictly under HO_ENV_LEN (512 B) */
  char *cp_env[] = {
    "DISPLAY=:0",
    "PATH=/CP/WINE/bin:/bin",
    "LD_LIBRARY_PATH=/CP/X11/lib:/CP/VK/lib:/LIB64:/CP/WINE/lib",
    "VK_ICD_FILENAMES=/CP/VK/share/vulkan/icd.d/nouveau_icd.x86_64.json",
    "WINEPREFIX=/EXT/pfx",
    "WINEDLLOVERRIDES=d3d12,d3d12core,dxgi=n",
    "WINEDEBUG=" RTX_WINEDEBUG,
    "HOME=/EXT",
    "WINE_CPU_TOPOLOGY=" RTX_WINE_CPUS,
    NULL
  };
  char *av[] = {
    "/CP/WINE/bin/wine",
    exe,
    "--launcher-skip",
    "-intro-skip",
    NULL
  };
  return run_wait("/CP/WINE/bin/wine", av, cp_env, "Cyberpunk2077");
}

int main(int argc, char **argv) {
  char mode[64] = "probe";
  if (argc > 1 && argv[1][0])
    snprintf(mode, sizeof(mode), "%s", argv[1]);
  else
    read_first_line("/RTXMODE", mode, sizeof(mode));

  log_line("START", mode);
  if (resolve_nfs_ip() != 0)
    return 1;
  log_line("NFS", g_nfs_ip);

  check_dev_nodes();
  if (mount_nfs(RTX_EXPORT_CP, "/CP") != 0)
    return 2;
  if (RTX_EXPORT_GAME[0])
    mount_nfs(RTX_EXPORT_GAME, "/GAME");
  if (RTX_EXPORT_RW[0])
    mount_nfs(RTX_EXPORT_RW, "/NFS");

  /* Bind /CP/VK and /CP/X11 if caller expects canonical paths, and /EXT/fw */
  if (file_exists("/CP/CP/VK/lib/libvulkan_nouveau.so")) {
    vfs_bind("/CP/VK", "/CP/CP/VK");
    vfs_bind("/CP/X11", "/CP/CP/X11");
    vfs_bind("/CP/WINE", "/CP/CP/WINE");
    vfs_bind("/CP/P5", "/CP/CP/P5");
  }

  int rc = 0;
  if (strcmp(mode, "probe") == 0) {
    rc = run_probes();
  } else if (strcmp(mode, "rimworld") == 0) {
    rc = run_rimworld();
  } else if (strcmp(mode, "cp2077") == 0) {
    rc = run_cp2077();
  } else if (strcmp(mode, "all") == 0) {
    rc = run_probes();
    if (rc == 0 && (file_exists("/NFS/RimWorldLinux") ||
                    file_exists("/NFS/RimWorldLinux.x86_64")))
      rc = run_rimworld();
    if (rc == 0 && file_exists("/GAME/bin/x64/Cyberpunk2077.exe"))
      rc = run_cp2077();
  } else {
    log_line("ERROR", "unknown mode");
    rc = 2;
  }

  log_line("DONE", rc == 0 ? "rc=0" : "rc!=0");
  return rc == 0 ? 0 : 1;
}
