/* tools/rtx6000/rtxlaunch.c — HobbyOS native multi-GPU launcher (RTXLAUNCH.BIN)
 * supporting RTX 4090 (AD102), RTX 5090 (GB202 Blackwell), and RTX 6000 Ada
 * across r1 and c2 without hardcoded IPs or GPU assumptions.
 *
 * Parameterized at runtime via root FAT files (falling back to compile-time -D):
 *   /NFSSERVER -> NFS server IPv4 (fallback: RTX_NFS_SERVER)
 *   /RTXMODE   -> probe | rimworld | cp2077 | all (or argv[1])
 *   /RTXCP     -> staging NFS export path (fallback: RTX_EXPORT_CP)
 *   /RTXGAME   -> Cyberpunk 2077 NFS export path (fallback: RTX_EXPORT_GAME)
 *   /RTXRW     -> RimWorld NFS export path (fallback: RTX_EXPORT_RW)
 *   /RTXVKD3D  -> VKD3D_CONFIG override ("none"/"-" clears; fallback: RTX_VKD3D_CONFIG)
 *   /RTXWINEDBG -> WINEDEBUG override (fallback: RTX_WINEDEBUG)
 *
 * Modes (selected via argv[1] or /RTXMODE):
 *   probe      - run Gate M4 probes:
 *                  vkenum, vulkaninfo --summary, vkcubex (windowed + fs scanout),
 *                  gl_probe (Zink GL 4.6), Wine session warm-up (wineboot -i,
 *                  vkcube.exe --idle/--winprobe), vkcube.exe, d3d12tri.exe
 *   rimworld   - launch RimWorld directly against XHOBBY (DISPLAY=:0) using
 *                CP/X11/lib:/CP/VK/lib:/LIB64:/RWDSO:/NFS
 *   cp2077     - launch Cyberpunk2077.exe via Wine + vkd3d-proton + NVK + ntsync
 *   all        - probe -> rimworld -> cp2077 sequence
 *   unload     - invoke SYS_POWEROFF(1) for clean GSP-RM unload only
 *   poweroff   - invoke SYS_POWEROFF(0) for clean GSP-RM unload + ACPI poweroff
 *
 * Optional /RTXAUTOOFF (non-"0") or -DRTX_AUTO_POWEROFF=1 invokes
 * SYS_POWEROFF(0) after mode completion so Blackwell/Ada GSP-RM unloads
 * cleanly before VM exit (avoiding dirty stop / PCIe FLR wedges).
 *
 * Strictly obeys HobbyOS's HO_ENV_LEN (2048 B), COMPAT_MAX_ENV (128 entries),
 * and vfs_bind() 16-slot table limit.
 */
#include "libc.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>

#ifndef RTX_EXPORT_CP
#define RTX_EXPORT_CP "/srv/nfs/staging"
#endif

#ifndef RTX_EXPORT_GAME
#define RTX_EXPORT_GAME ""
#endif

#ifndef RTX_EXPORT_RW
#define RTX_EXPORT_RW ""
#endif

#ifndef RTX_WINEDEBUG
#define RTX_WINEDEBUG "-all"
#endif

#ifndef RTX_VKD3D_CONFIG
#define RTX_VKD3D_CONFIG ""
#endif

#ifndef RTX_WINE_CPUS
#define RTX_WINE_CPUS "8"
#endif

#ifndef RTX_AUTO_POWEROFF
#define RTX_AUTO_POWEROFF 0
#endif

enum {
  RTX_SYS_POWEROFF         = 107,
  RTX_POWEROFF_ACPI        = 0,
  RTX_POWEROFF_UNLOAD_ONLY = 1,
};

static long rtx_sys_poweroff(long op) {
#ifdef __x86_64__
  long ret;
  register long rdi __asm__("rdi") = op;
  register long rsi __asm__("rsi") = 0;
  register long rdx __asm__("rdx") = 0;
  register long r10 __asm__("r10") = 0;
  __asm__ volatile("syscall\n"
                   : "=a"(ret)
                   : "a"((long)RTX_SYS_POWEROFF), "r"(rdi), "r"(rsi), "r"(rdx), "r"(r10)
                   : "rcx", "r11", "memory");
  return ret;
#else
  (void)op;
  return -1;
#endif
}

static char g_nfs_ip[64];
static int  g_hbrdp_pid = -1;
static int  g_hbrdp_owned = 0;
static uint64_t g_hbrdp_start_ms = 0;
static int  g_hbrdp_backoff_ms = 2000;
static const char *const HBRDP_LOCK_PATH = "/tmp/hbrdpd.active";

static void start_hbrdpd_if_enabled(void);

static void log_line(const char *tag, const char *msg) {
  char buf[256];
  snprintf(buf, sizeof(buf), "[RTX] %s %s\n", tag, msg);
  write(1, buf, strlen(buf));
}

static uint64_t rtx_mono_ms(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000l);
  return 0;
}

static void set_pid_oom_adj(int pid, const char *val) {
  if (pid <= 0 || !val)
    return;
  char path[48];
  snprintf(path, sizeof(path), "/proc/%d/oom_score_adj", pid);
  int fd = open(path, O_WRONLY);
  if (fd < 0)
    return;
  ssize_t nw = write(fd, val, strlen(val));
  (void)nw;
  close(fd);
}

static void restart_hbrdpd_after_exit(int st) {
  uint64_t now = rtx_mono_ms();
  uint64_t uptime_ms = (now >= g_hbrdp_start_ms) ? (now - g_hbrdp_start_ms) : 0;
  if (uptime_ms >= 60000ull)
    g_hbrdp_backoff_ms = 2000;
  char msg[128];
  snprintf(msg, sizeof(msg),
           "hbrdpd pid=%d exited status=0x%x after %lu ms; restarting in %d ms",
           g_hbrdp_pid, st, (unsigned long)uptime_ms, g_hbrdp_backoff_ms);
  log_line("HBRDP", msg);
  g_hbrdp_pid = -1;
  unlink(HBRDP_LOCK_PATH);
  usleep((unsigned int)g_hbrdp_backoff_ms * 1000u);
  if (g_hbrdp_backoff_ms < 5000)
    g_hbrdp_backoff_ms = 5000;
  else if (g_hbrdp_backoff_ms < 10000)
    g_hbrdp_backoff_ms = 10000;
  start_hbrdpd_if_enabled();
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

static const char *pick_first(const char *a, const char *b) {
  if (a && file_exists(a)) return a;
  if (b && file_exists(b)) return b;
  return NULL;
}

static size_t env_total_bytes(char *const envp[]) {
  size_t total = 0;
  for (int i = 0; envp && envp[i]; i++)
    total += strlen(envp[i]) + 1;
  return total;
}

static int check_env(char *const envp[], const char *log_label) {
  size_t eb = env_total_bytes(envp);
  int ec = 0;
  while (envp && envp[ec]) ec++;
  /* Kernel limits: HO_ENV_LEN (2048 B) and COMPAT_MAX_ENV (128 entries). */
  if (eb > 2040 || ec > 128) {
    char msg[128];
    snprintf(msg, sizeof(msg), "env overflow (%zu B, %d vars) for %s",
             eb, ec, log_label);
    log_line("ERROR", msg);
    return -1;
  }
  return 0;
}

static int is_debian_rootfs(void) {
  return file_exists("/lib/x86_64-linux-gnu/libc.so.6") ||
         file_exists("/usr/lib/x86_64-linux-gnu/libc.so.6");
}

static int find_rimworld_bin(char *bin_out, size_t bin_sz,
                             char *dir_out, size_t dir_sz) {
  static const char *const dirs[] = {
    "/NFS",
    "/EXT/rimworld",
    "/EXT/rw",
    "/GAMES/RIMWORLD",
    "/opt/rimworld",
    NULL
  };
  static const char *const names[] = {
    "RimWorldLinux",
    "RimWorldLinux.x86_64",
    NULL
  };
  for (int i = 0; dirs[i]; i++) {
    for (int j = 0; names[j]; j++) {
      char cand[192];
      snprintf(cand, sizeof(cand), "%s/%s", dirs[i], names[j]);
      if (file_exists(cand)) {
        if (bin_out && bin_sz > 0)
          snprintf(bin_out, bin_sz, "%s", cand);
        if (dir_out && dir_sz > 0)
          snprintf(dir_out, dir_sz, "%s", dirs[i]);
        return 1;
      }
    }
  }
  return 0;
}

static void ld_append_dir(char *buf, size_t cap, const char *dir) {
  if (!buf || !dir || !dir[0])
    return;
  const char *eq = strchr(buf, '=');
  const char *vals = eq ? eq + 1 : buf;
  size_t dl = strlen(dir);
  const char *p = vals;
  while (*p) {
    const char *c = strchr(p, ':');
    size_t cl = c ? (size_t)(c - p) : strlen(p);
    if (cl == dl && memcmp(p, dir, dl) == 0)
      return;
    if (!c)
      break;
    p = c + 1;
  }
  size_t cur = strlen(buf);
  int need_colon = (vals[0] != '\0');
  if (cur + (size_t)need_colon + dl + 1 >= cap)
    return;
  if (need_colon)
    buf[cur++] = ':';
  memcpy(buf + cur, dir, dl + 1);
}

static int run_wait(const char *path, char *const argv[], char *const envp[],
                    const char *log_label) {
  if (check_env(envp, log_label) != 0)
    return -1;
  log_line("BEGIN", log_label);
  const int fdmap[3][2] = {{0, 0}, {1, 1}, {2, 2}};
  int pid = spawn_ex(path, argv, envp, fdmap, 3);
  if (pid < 0) {
    char msg[128];
    snprintf(msg, sizeof(msg), "spawn_ex %s failed errno=%d", log_label, errno);
    log_line("SPAWN", msg);
    return -1;
  }
  int st = 0;
  if (g_hbrdp_owned && g_hbrdp_pid > 0) {
    for (;;) {
      int wst = 0;
      int r = waitpid(-1, &wst, 0);
      if (r < 0) {
        if (errno == EINTR)
          continue;
        break;
      }
      if (r == pid) {
        st = wst;
        break;
      }
      if (r == g_hbrdp_pid) {
        restart_hbrdpd_after_exit(wst);
      }
    }
  } else {
    waitpid(pid, &st, 0);
  }
  char msg[128];
  snprintf(msg, sizeof(msg), "%s pid=%d exit=0x%x", log_label, pid, st);
  log_line("END", msg);
  return st;
}

static void check_dev_nodes(void) {
  log_line("DEV", file_exists("/dev/dri/renderD128") ? "/dev/dri/renderD128 present"
                                                     : "/dev/dri/renderD128 MISSING");
  log_line("DEV", file_exists("/dev/dri/card0") ? "/dev/dri/card0 present"
                                                : "/dev/dri/card0 absent");
  log_line("DEV", file_exists("/dev/ntsync") ? "/dev/ntsync present"
                                             : "/dev/ntsync (linux-compat)");
  log_line("DEV", file_exists("/lib64/ld-linux-x86-64.so.2")
                      ? "/lib64/ld-linux-x86-64.so.2 present"
                      : "/lib64/ld-linux-x86-64.so.2 MISSING");
}

static int run_wine_probes(void) {
  const char *wine_dir = file_exists("/CP/CP/WINE/bin/wine") ? "/CP/CP/WINE" : "/CP/WINE";
  const char *p5_dir = file_exists("/CP/CP/P5/d3d12tri.exe") ? "/CP/CP/P5" : "/CP/P5";
  const char *z_p5 = file_exists("/CP/CP/P5/d3d12tri.exe") ? "Z:\\CP\\CP\\P5" : "Z:\\CP\\P5";

  char wine_bin[96], ws_bin[96];
  snprintf(wine_bin, sizeof(wine_bin), "%s/bin/wine", wine_dir);
  snprintf(ws_bin, sizeof(ws_bin), "%s/bin/wineserver", wine_dir);
  if (!file_exists(wine_bin)) {
    log_line("WINE", "wine binary missing, skipping PE probes");
    return 0;
  }

  char e_loader[96], e_server[96], e_dllpath[96], e_ld[160], e_path[96];
  snprintf(e_loader, sizeof(e_loader), "WINELOADER=%s", wine_bin);
  snprintf(e_server, sizeof(e_server), "WINESERVER=%s", ws_bin);
  snprintf(e_dllpath, sizeof(e_dllpath), "WINEDLLPATH=%s/lib/wine", wine_dir);
  snprintf(e_ld, sizeof(e_ld),
           "LD_LIBRARY_PATH=/CP/X11/lib:/CP/VK/lib:/LIB64:%s/lib:%s/lib/wine/x86_64-unix",
           wine_dir, wine_dir);
  snprintf(e_path, sizeof(e_path), "PATH=%s/bin:/bin", wine_dir);

  /* Compact Wine env (same DLL overrides as winep5.c, <= 510 B total) */
  char *w_env[] = {
    "DISPLAY=:0",
    e_loader,
    e_server,
    "WINEPREFIX=/tmp/pfx",
    e_dllpath,
    e_ld,
    "WINEDLLOVERRIDES=d3d12,d3d12core,d3d11,dxgi=n,b;mscoree,mshtml=;winemenubuilder.exe=d",
    "WINEDEBUG=" RTX_WINEDEBUG,
    "HOME=/tmp",
    e_path,
    "VK_ICD_FILENAMES=/CP/VK/share/vulkan/icd.d/nouveau_icd.x86_64.json",
    NULL
  };

  /* 1. Initialize Wine prefix without waiting on explorer dialog */
  char *a_boot[] = {"wineboot", "-i", NULL};
  run_wait(wine_bin, a_boot, w_env, "wineboot");

  char vkcube_z[128], d3d12_z[128], vkcube_ux[128], d3d12_ux[128];
  snprintf(vkcube_z, sizeof(vkcube_z), "%s\\vkcube.exe", z_p5);
  snprintf(d3d12_z, sizeof(d3d12_z), "%s\\d3d12tri.exe", z_p5);
  snprintf(vkcube_ux, sizeof(vkcube_ux), "%s/vkcube.exe", p5_dir);
  snprintf(d3d12_ux, sizeof(d3d12_ux), "%s/d3d12tri.exe", p5_dir);

  /* 2. Session keepalive + winprobe warm-up so explorer/winex11 load cleanly */
  int keep_pid = -1;
  if (file_exists(vkcube_ux) && check_env(w_env, "keepalive") == 0) {
    char *a_idle[] = {"wine", vkcube_z, "--idle", "600", NULL};
    const int fdmap[3][2] = {{0, 0}, {1, 1}, {2, 2}};
    keep_pid = spawn_ex(wine_bin, a_idle, w_env, fdmap, 3);
    int warm = 0;
    for (int t = 1; t <= 8 && !warm; t++) {
      char *a_wp[] = {"wine", vkcube_z, "--winprobe", NULL};
      if (run_wait(wine_bin, a_wp, w_env, "winprobe") == 0) warm = 1;
      else usleep(2000000);
    }
    log_line("WINE", warm ? "winex11 display driver loaded" : "winprobe warning (continuing)");
  }

  int bad = 0;
  if (file_exists(vkcube_ux)) {
    char *av[] = {"wine", vkcube_z, "15", "640", "480", NULL};
    if (run_wait(wine_bin, av, w_env, "vkcube.exe") != 0) bad = 1;
  }
  if (file_exists(d3d12_ux)) {
    char *av[] = {"wine", d3d12_z, "15", "640", "480", NULL};
    if (run_wait(wine_bin, av, w_env, "d3d12tri.exe") != 0) bad = 1;
  }

  if (keep_pid > 0) {
    kill(keep_pid, 9);
    int st = 0;
    waitpid(keep_pid, &st, 0);
  }
  if (file_exists(ws_bin)) {
    char *a_k[] = {"wineserver", "-k", NULL};
    run_wait(ws_bin, a_k, w_env, "wineserver-k");
  }
  return bad;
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
  const char *vkenum = pick_first("/CP/VK/bin/vkenum", "/VKENUM.ELF");
  if (vkenum) {
    char *av[] = {(char *)vkenum, NULL};
    if (run_wait(vkenum, av, vk_env, "VKENUM") != 0) bad = 1;
  } else {
    log_line("WARN", "vkenum probe missing");
  }

  const char *vkinfo = pick_first("/CP/VK/bin/vulkaninfo", "/VULKANINFO.ELF");
  if (vkinfo) {
    char *av[] = {(char *)vkinfo, "--summary", NULL};
    if (run_wait(vkinfo, av, vk_env, "VULKANINFO") != 0) bad = 1;
  } else {
    log_line("WARN", "vulkaninfo probe missing");
  }

  const char *vkcubex = pick_first("/CP/VK/bin/vkcubex", "/VKCUBEX.ELF");
  if (vkcubex) {
    /* Windowed then fullscreen (exercises DRM_IOCTL_HOBBYOS_PRESENT zero-X-copy scanout) */
    char *av_win[] = {(char *)vkcubex, "12", "640", "480", "fifo", NULL};
    if (run_wait(vkcubex, av_win, vk_env, "VKCUBEX_WIN") != 0) bad = 1;
    char *av_fs[] = {(char *)vkcubex, "12", "fs", "0", "immediate", NULL};
    if (run_wait(vkcubex, av_fs, vk_env, "VKCUBEX_FS") != 0) bad = 1;
  } else {
    log_line("WARN", "vkcubex probe missing");
  }

  const char *glprobe = pick_first("/CP/VK/bin/gl_probe", "/GLPROBE.ELF");
  if (glprobe) {
    char *gl_env[] = {
      "DISPLAY=:0",
      "LD_LIBRARY_PATH=/CP/X11/lib:/CP/VK/lib:/LIB64",
      "VK_ICD_FILENAMES=/CP/VK/share/vulkan/icd.d/nouveau_icd.x86_64.json",
      "MESA_LOADER_DRIVER_OVERRIDE=zink",
      "LIBGL_DRIVERS_PATH=/CP/VK/lib/dri",
      NULL
    };
    char *av[] = {(char *)glprobe, NULL};
    if (run_wait(glprobe, av, gl_env, "GLPROBE") != 0) bad = 1;
  } else {
    log_line("WARN", "gl_probe missing");
  }

  if (run_wine_probes() != 0)
    bad = 1;
  return bad;
}

static void dump_tail_log(const char *path, const char *tag) {
  int fd = open(path, O_RDONLY);
  if (fd < 0)
    return;
  char buf[4096];
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  if (n > 0) {
    buf[n] = '\0';
    log_line(tag, "--- log head ---");
    write(1, buf, (size_t)n);
    write(1, "\n", 1);
  }
  close(fd);
}

static void bind_mono_file_if_missing(const char *mono_dir, const char *soname) {
  char dst[128], src[192];
  snprintf(dst, sizeof(dst), "/usr/lib/%s", soname);
  snprintf(src, sizeof(src), "%s/%s", mono_dir, soname);
  if (!file_exists(dst) && file_exists(src))
    vfs_bind(dst, src);
}

static void read_xsession_screen_size(char *w_out, size_t w_sz,
                                      char *h_out, size_t h_sz) {
  snprintf(w_out, w_sz, "1280");
  snprintf(h_out, h_sz, "720");
  int fd = open("/X11/XSESSION.ENV", O_RDONLY);
  if (fd < 0)
    return;
  char buf[1024];
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0)
    return;
  buf[n] = '\0';
  const char *p = buf;
  while (*p) {
    while (*p == ' ' || *p == '\t')
      p++;
    if (strncmp(p, "export ", 7) == 0) {
      p += 7;
      while (*p == ' ' || *p == '\t')
        p++;
    }
    if (strncmp(p, "HB_SCREEN_SIZE=", 15) == 0) {
      const char *v = p + 15;
      if (*v == '"' || *v == '\'')
        v++;
      unsigned int w = 0, h = 0;
      const char *q = v;
      while (*q >= '0' && *q <= '9') {
        w = w * 10u + (unsigned int)(*q - '0');
        if (w > 16384u) break;
        q++;
      }
      if (q > v && (*q == 'x' || *q == 'X')) {
        q++;
        const char *hs = q;
        while (*q >= '0' && *q <= '9') {
          h = h * 10u + (unsigned int)(*q - '0');
          if (h > 16384u) break;
          q++;
        }
        if (q > hs && w >= 320u && w <= 7680u && h >= 240u && h <= 4320u &&
            (*q == '\0' || *q == '\n' || *q == '\r' || *q == ' ' ||
             *q == '\t' || *q == '"' || *q == '\'' || *q == '#')) {
          snprintf(w_out, w_sz, "%u", w);
          snprintf(h_out, h_sz, "%u", h);
          return;
        }
      }
    }
    while (*p && *p != '\n')
      p++;
    if (*p == '\n')
      p++;
  }
}

static void heal_rimworld_prefs_zero_res(const char *home_dir,
                                         const char *sw, const char *sh) {
  static char in_buf[16384];
  static char out_buf[16384];
  static const char k_zero_w[] = "<screenWidth>0</screenWidth>";
  static const char k_zero_h[] = "<screenHeight>0</screenHeight>";
  const size_t kw_len = sizeof(k_zero_w) - 1;
  const size_t kh_len = sizeof(k_zero_h) - 1;

  char path[256];
  snprintf(path, sizeof(path),
           "%s/.config/unity3d/Ludeon Studios/RimWorld by Ludeon Studios/Config/Prefs.xml",
           home_dir);
  int fd = open(path, O_RDONLY);
  if (fd < 0)
    return;
  size_t total = 0;
  while (total + 1 < sizeof(in_buf)) {
    ssize_t n = read(fd, in_buf + total, sizeof(in_buf) - 1 - total);
    if (n <= 0)
      break;
    total += (size_t)n;
  }
  close(fd);
  if (total == 0 || total + 1 >= sizeof(in_buf))
    return;
  in_buf[total] = '\0';

  if (!strstr(in_buf, k_zero_w) && !strstr(in_buf, k_zero_h))
    return;

  char rep_w[64], rep_h[64];
  snprintf(rep_w, sizeof(rep_w), "<screenWidth>%s</screenWidth>", sw);
  snprintf(rep_h, sizeof(rep_h), "<screenHeight>%s</screenHeight>", sh);
  size_t rw_len = strlen(rep_w);
  size_t rh_len = strlen(rep_h);

  size_t out_len = 0;
  const char *p = in_buf;
  while (*p) {
    if (strncmp(p, k_zero_w, kw_len) == 0) {
      if (out_len + rw_len >= sizeof(out_buf))
        return;
      memcpy(out_buf + out_len, rep_w, rw_len);
      out_len += rw_len;
      p += kw_len;
    } else if (strncmp(p, k_zero_h, kh_len) == 0) {
      if (out_len + rh_len >= sizeof(out_buf))
        return;
      memcpy(out_buf + out_len, rep_h, rh_len);
      out_len += rh_len;
      p += kh_len;
    } else {
      if (out_len + 1 >= sizeof(out_buf))
        return;
      out_buf[out_len++] = *p++;
    }
  }

  int wfd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (wfd < 0)
    return;
  size_t written = 0;
  while (written < out_len) {
    ssize_t nw = write(wfd, out_buf + written, out_len - written);
    if (nw <= 0)
      break;
    written += (size_t)nw;
  }
  close(wfd);
  if (written == out_len)
    log_line("RIMWORLD", "healed 0x0 screen resolution in Prefs.xml");
}

static int run_rimworld(void) {
  char rw_bin[192], rw_dir[128];
  if (!find_rimworld_bin(rw_bin, sizeof(rw_bin), rw_dir, sizeof(rw_dir))) {
    log_line("RIMWORLD", "RimWorldLinux not found under /NFS or local /EXT/rimworld");
    return -1;
  }
  const int has_ext = file_exists("/EXT");
  const char *home_dir = has_ext ? "/EXT/rwhome" : "/RW_HOME";
  const char *log_path = has_ext ? "/EXT/Player.log" : "/RW_HOME/Player.log";
  char cfg_dir[96], unity_dir[128];
  snprintf(cfg_dir, sizeof(cfg_dir), "%s/.config", home_dir);
  snprintf(unity_dir, sizeof(unity_dir), "%s/.config/unity3d", home_dir);
  mkdir(home_dir);
  mkdir(cfg_dir);
  mkdir(unity_dir);

  const int debian = is_debian_rootfs();
  const int have_rwdso = file_exists("/EXT/rwdso/UnityPlayer.so");
  char rw_mono_dir[192], rw_plugins_dir[192];
  snprintf(rw_mono_dir, sizeof(rw_mono_dir),
           "%s/RimWorldLinux_Data/MonoBleedingEdge/x86_64", rw_dir);
  snprintf(rw_plugins_dir, sizeof(rw_plugins_dir),
           "%s/RimWorldLinux_Data/Plugins", rw_dir);
  const char *mono_dir = file_exists("/EXT/rwdso/libmono-native.so")
                           ? "/EXT/rwdso"
                           : rw_mono_dir;

  /* Mono's dllmap resolves System.Native / MonoPosixHelper via the absolute
   * path $mono_libdir/libmono-native.so (/usr/lib/../lib/...), for which glibc
   * dlopen() ignores LD_LIBRARY_PATH. On Debian 13, bind only those specific
   * Mono DSOs so /usr/lib/x86_64-linux-gnu stays untouched; on minimal glibc
   * 2.31 disks, bind /usr/lib -> mono_dir as before. */
  if (debian) {
    bind_mono_file_if_missing(mono_dir, "libmono-native.so");
    bind_mono_file_if_missing(mono_dir, "libMonoPosixHelper.so");
    /* Unity's FMOD dlopen()s unversioned libasound.so; Debian 13 only ships
     * libasound.so.2 (no -dev symlink). Bind the exact file path without
     * touching other libraries under /usr/lib/x86_64-linux-gnu. */
    if (!file_exists("/usr/lib/x86_64-linux-gnu/libasound.so") &&
        file_exists("/usr/lib/x86_64-linux-gnu/libasound.so.2")) {
      vfs_bind("/usr/lib/x86_64-linux-gnu/libasound.so",
               "/usr/lib/x86_64-linux-gnu/libasound.so.2");
    }
  } else if (!file_exists("/usr/lib/libmono-native.so") && file_exists(mono_dir)) {
    vfs_bind("/usr/lib", mono_dir);
  }
  if (strcmp(rw_dir, "/NFS") == 0 && file_exists("/EXT/rwmanaged"))
    vfs_bind("/NFS/RimWorldLinux_Data/Managed", "/EXT/rwmanaged");
  chdir(rw_dir);

  char sw[16], sh[16];
  read_xsession_screen_size(sw, sizeof(sw), sh, sizeof(sh));
  heal_rimworld_prefs_zero_res(home_dir, sw, sh);

  char e_ld[512];
  snprintf(e_ld, sizeof(e_ld), "LD_LIBRARY_PATH=");
  /* Real CP/X11 & CP/VK libs MUST precede /LIB64 so Zink Kopper gets real
   * libxcb+X11-xcb instead of xcompat's pipe shim, speaking directly to
   * XHOBBY on :0. On Debian 13 (glibc 2.41), never include glibc 2.31 /LIB64. */
  if (file_exists("/CP/X11/lib/libX11.so.6"))
    ld_append_dir(e_ld, sizeof(e_ld), "/CP/X11/lib");
  if (file_exists("/CP/VK/lib/libGL.so.1"))
    ld_append_dir(e_ld, sizeof(e_ld), "/CP/VK/lib");
  if (have_rwdso)
    ld_append_dir(e_ld, sizeof(e_ld), "/EXT/rwdso");
  if (!debian) {
    if (file_exists("/LIB64/libc.so.6"))
      ld_append_dir(e_ld, sizeof(e_ld), "/LIB64");
    if (file_exists("/CP/LIB64/libc.so.6"))
      ld_append_dir(e_ld, sizeof(e_ld), "/CP/LIB64");
  }
  ld_append_dir(e_ld, sizeof(e_ld), rw_mono_dir);
  ld_append_dir(e_ld, sizeof(e_ld), rw_plugins_dir);
  ld_append_dir(e_ld, sizeof(e_ld), rw_dir);
  if (debian) {
    ld_append_dir(e_ld, sizeof(e_ld), "/lib/x86_64-linux-gnu");
    ld_append_dir(e_ld, sizeof(e_ld), "/usr/lib/x86_64-linux-gnu");
  }

  const char *vk_icd = pick_first("/CP/VK/share/vulkan/icd.d/nouveau_icd.x86_64.json",
                                  "/usr/local/share/vulkan/icd.d/nouveau_icd.x86_64.json");
  if (!vk_icd)
    vk_icd = file_exists("/usr/share/vulkan/icd.d/nouveau_icd.x86_64.json")
               ? "/usr/share/vulkan/icd.d/nouveau_icd.x86_64.json"
               : "/CP/VK/share/vulkan/icd.d/nouveau_icd.x86_64.json";
  const char *dri_dir = (file_exists("/CP/VK/lib/libGL.so.1") && file_exists("/CP/VK/lib/dri"))
                          ? "/CP/VK/lib/dri"
                          : (file_exists("/usr/lib/x86_64-linux-gnu/dri")
                               ? "/usr/lib/x86_64-linux-gnu/dri"
                               : "/CP/VK/lib/dri");

  char e_icd[128], e_dri[128], e_up[192], e_dso[224], e_home[96];
  snprintf(e_icd, sizeof(e_icd), "VK_ICD_FILENAMES=%s", vk_icd);
  snprintf(e_dri, sizeof(e_dri), "LIBGL_DRIVERS_PATH=%s", dri_dir);
  if (have_rwdso)
    snprintf(e_up, sizeof(e_up), "RW_UNITYPLAYER=/EXT/rwdso/UnityPlayer.so");
  else
    snprintf(e_up, sizeof(e_up), "RW_UNITYPLAYER=%s/UnityPlayer.so", rw_dir);
  snprintf(e_dso, sizeof(e_dso), "RW_DSO_DIR=%s", have_rwdso ? "/EXT/rwdso" : rw_mono_dir);
  snprintf(e_home, sizeof(e_home), "HOME=%s", home_dir);

  const char *e_audio = NULL;
  if (file_exists("/run/user/1000/pulse/native"))
    e_audio = "PULSE_SERVER=unix:/run/user/1000/pulse/native";
  else if (!file_exists("/dev/snd/pcmC0D0p"))
    e_audio = "SDL_AUDIODRIVER=dummy";

  char *rw_env[] = {
    "DISPLAY=:0",
    e_ld,
    e_icd,
    "MESA_LOADER_DRIVER_OVERRIDE=zink",
    e_dri,
    "vblank_mode=0",
    "MESA_VK_WSI_PRESENT_MODE=immediate",
    "SDL_VIDEODRIVER=x11",
    "DBUS_SESSION_BUS_ADDRESS=:",
    "LC_ALL=C",
    /* Prevent AD-9 rwmain from preloading /LIB64/libX11.so.6 (xcompat shim)
     * over real /CP/X11/lib/libX11.so.6 or Debian system libX11. */
    "RW_PRELOAD_GLOBAL=0",
    e_up,
    e_dso,
    e_home,
    (char *)e_audio,
    NULL
  };
  char *av[] = {
    rw_bin,
    "-screen-width", sw,
    "-screen-height", sh,
    "-screen-fullscreen", "1",
    "-force-glcore",
    "-logFile", (char *)log_path,
    NULL
  };
  int rc = run_wait(rw_bin, av, rw_env, "RimWorld");
  dump_tail_log(log_path, "RW_PLAYER_LOG");
  return rc;
}

static int run_cp2077(int interactive) {
  char exe[] = "/GAME/bin/x64/Cyberpunk2077.exe";
  if (!file_exists(exe)) {
    log_line("CP2077", "Cyberpunk2077.exe not found under /GAME");
    return -1;
  }
  mkdir("/EXT/.cache");
  mkdir("/EXT/pfx/drive_c/vc");
  chdir("/GAME/bin/x64");
  const char *wine_dir = file_exists("/CP/CP/WINE/bin/wine") ? "/CP/CP/WINE" : "/CP/WINE";
  char wine_bin[96], wine_path[96], wine_ld[128], e_loader[96];
  snprintf(wine_bin, sizeof(wine_bin), "%s/bin/wine", wine_dir);
  snprintf(e_loader, sizeof(e_loader), "WINELOADER=%s", wine_bin);
  snprintf(wine_path, sizeof(wine_path), "PATH=%s/bin", wine_dir);
  snprintf(wine_ld, sizeof(wine_ld),
           "LD_LIBRARY_PATH=/CP/X11/lib:/CP/VK/lib:/LIB64:%s/lib:%s/lib/wine/x86_64-unix",
           wine_dir, wine_dir);
  /* Compact environment strictly under HO_ENV_LEN (512 B) / 24 entries; Wine
   * derives WINESERVER & WINEDLLPATH from WINELOADER's bin dir, and Mesa
   * writes its shader cache to $HOME/.cache (/EXT/.cache). */
  char wdbg_val[48], e_wdbg[64];
  if (read_first_line("/RTXWINEDBG", wdbg_val, sizeof(wdbg_val)) != 0)
    snprintf(wdbg_val, sizeof(wdbg_val), "%s", RTX_WINEDEBUG);
  snprintf(e_wdbg, sizeof(e_wdbg), "WINEDEBUG=%s", wdbg_val);

  char vkd3d_val[64], e_vkd3d[80];
  if (read_first_line("/RTXVKD3D", vkd3d_val, sizeof(vkd3d_val)) == 0) {
    if (strcmp(vkd3d_val, "none") == 0 || strcmp(vkd3d_val, "-") == 0)
      vkd3d_val[0] = '\0';
  } else {
    snprintf(vkd3d_val, sizeof(vkd3d_val), "%s", RTX_VKD3D_CONFIG);
  }
  if (vkd3d_val[0] != '\0')
    snprintf(e_vkd3d, sizeof(e_vkd3d), "VKD3D_CONFIG=%s", vkd3d_val);
  else
    e_vkd3d[0] = '\0';

  char *cp_env[] = {
    "DISPLAY=:0",
    e_loader,
    "WINEPREFIX=/EXT/pfx",
    wine_ld,
    "VK_ICD_FILENAMES=/CP/VK/share/vulkan/icd.d/nouveau_icd.x86_64.json",
    interactive ? "MESA_VK_WSI_PRESENT_MODE=mailbox"
                : "MESA_VK_WSI_PRESENT_MODE=immediate",
    "WINEDLLOVERRIDES=d3d12,d3d12core,dxgi,d3d11=n;mscoree,mshtml=;winemenubuilder=d",
    e_wdbg,
    "VKD3D_SHADER_CACHE_PATH=C:\\vc",
    "DXVK_LOG_PATH=none",
    "SteamAppId=1091500",
    "HOME=/EXT",
    "USER=root",
    wine_path,
    (e_vkd3d[0] != '\0') ? e_vkd3d : NULL,
    NULL
  };
  char *av[] = {
    wine_bin,
    exe,
    "--launcher-skip",
    "-intro-skip",
    NULL
  };
  return run_wait(wine_bin, av, cp_env, "Cyberpunk2077");
}

static int run_chrome(void) {
  const char *bash = file_exists("/usr/bin/bash") ? "/usr/bin/bash" : "/bin/bash";
  const char *launcher = "/usr/local/bin/hobbyos-launch-chrome";
  if (!file_exists(bash) || !file_exists(launcher)) {
    log_line("CHROME", "missing /usr/bin/bash or /usr/local/bin/hobbyos-launch-chrome");
    return -1;
  }
  char *ch_env[] = {
    "DISPLAY=:0",
    "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
    "LD_LIBRARY_PATH=/lib/x86_64-linux-gnu:/usr/lib/x86_64-linux-gnu",
    "HOME=/home/hobby",
    "USER=hobby",
    "XDG_RUNTIME_DIR=/run/user/1000",
    NULL
  };
  char *av[] = {
    (char *)bash,
    (char *)launcher,
    NULL
  };
  return run_wait(bash, av, ch_env, "Chrome");
}

static void resolve_export_path(const char *cfg_file, const char *fallback,
                                char *out, size_t sz) {
  if (read_first_line(cfg_file, out, sz) == 0)
    return;
  if (fallback && fallback[0])
    snprintf(out, sz, "%s", fallback);
  else if (sz > 0)
    out[0] = '\0';
}

static int should_auto_poweroff(void) {
  char val[16];
  if (read_first_line("/RTXAUTOOFF", val, sizeof(val)) == 0)
    return val[0] != '0';
  if (file_exists("/RTXAUTOOFF"))
    return 1;
  return RTX_AUTO_POWEROFF != 0;
}

static void maybe_auto_poweroff(void) {
  if (!should_auto_poweroff())
    return;
  unlink(HBRDP_LOCK_PATH);
  log_line("AUTOOFF", "calling SYS_POWEROFF(0) (nv_gsp_unload + ACPI shutdown)");
  long r = rtx_sys_poweroff(RTX_POWEROFF_ACPI);
  char msg[64];
  snprintf(msg, sizeof(msg), "SYS_POWEROFF(0) returned rc=%ld", r);
  log_line("AUTOOFF", msg);
}

static void start_hbrdpd_if_enabled(void) {
  char flag[16];
  if (read_first_line("/RTXHBRDP", flag, sizeof(flag)) == 0 && flag[0] == '0') {
    log_line("HBRDP", "disabled via /RTXHBRDP=0");
    return;
  }
  if (file_exists(HBRDP_LOCK_PATH)) {
    char pid_s[32];
    int old_pid = 0;
    if (read_first_line(HBRDP_LOCK_PATH, pid_s, sizeof(pid_s)) == 0) {
      for (int i = 0; pid_s[i] >= '0' && pid_s[i] <= '9'; i++)
        old_pid = old_pid * 10 + (pid_s[i] - '0');
    }
    if (old_pid > 0 && old_pid != getpid() && kill(old_pid, 0) == 0) {
      log_line("HBRDP", "already active; reusing existing hbrdpd");
      return;
    }
    log_line("HBRDP", "removing stale /tmp/hbrdpd.active");
    unlink(HBRDP_LOCK_PATH);
  }
  const char *bin = pick_first("/EXT/hbrdp/hbrdpd", "/CP/EXT/hbrdp/hbrdpd");
  if (!bin)
    return;
  const char *www = file_exists("/EXT/hbrdp/www/index.html")
                      ? "/EXT/hbrdp/www"
                      : "/CP/EXT/hbrdp/www";
  char *hbrdp_env[] = {
    "DISPLAY=:0",
    "LD_LIBRARY_PATH=/LIB64:/CP/LIB64",
    "HOME=/EXT",
    NULL
  };
  if (check_env(hbrdp_env, "hbrdpd") != 0)
    return;
  char *hbrdp_av[] = {
    (char *)bin,
    "--http-port", "8080",
    "--https-port", "8443",
    "--auth-db", "/EXT/hbrdp/auth.db",
    "--www-dir", (char *)www,
    NULL
  };
  const int fdmap[3][2] = {{0, 0}, {1, 1}, {2, 2}};
  g_hbrdp_pid = spawn_ex(bin, hbrdp_av, hbrdp_env, fdmap, 3);
  if (g_hbrdp_pid > 0) {
    g_hbrdp_owned = 1;
    g_hbrdp_start_ms = rtx_mono_ms();
    set_pid_oom_adj(g_hbrdp_pid, "-900\n");
    int fd = open(HBRDP_LOCK_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
      char pid_s[32];
      int n = snprintf(pid_s, sizeof(pid_s), "%d\n", g_hbrdp_pid);
      if (n > 0) {
        ssize_t nw = write(fd, pid_s, (size_t)n);
        (void)nw;
      }
      close(fd);
    }
  }
  char msg[128];
  snprintf(msg, sizeof(msg), "started %s pid=%d (www=%s)", bin, g_hbrdp_pid, www);
  log_line("HBRDP", msg);
}

static void stop_hbrdpd(void) {
  g_hbrdp_owned = 0;
  if (g_hbrdp_pid <= 0)
    return;
  kill(g_hbrdp_pid, 15);
  usleep(100000);
  int st = 0;
  waitpid(g_hbrdp_pid, &st, 0);
  g_hbrdp_pid = -1;
  unlink(HBRDP_LOCK_PATH);
}

int main(int argc, char **argv) {
  char mode[64] = "probe";
  if (argc > 1 && argv[1][0])
    snprintf(mode, sizeof(mode), "%s", argv[1]);
  else
    read_first_line("/RTXMODE", mode, sizeof(mode));

  log_line("START", mode);
  int is_app = (strcmp(mode, "cp2077-app") == 0 ||
                strcmp(mode, "rimworld-app") == 0 ||
                strcmp(mode, "chrome-app") == 0);

  if (strcmp(mode, "unload") == 0) {
    long r = rtx_sys_poweroff(RTX_POWEROFF_UNLOAD_ONLY);
    char msg[64];
    snprintf(msg, sizeof(msg), "SYS_POWEROFF(1) unload rc=%ld", r);
    log_line("POWEROFF", msg);
    return r == 0 ? 0 : 1;
  }
  if (strcmp(mode, "poweroff") == 0) {
    unlink(HBRDP_LOCK_PATH);
    log_line("POWEROFF", "calling SYS_POWEROFF(0) (nv_gsp_unload + ACPI shutdown)");
    long r = rtx_sys_poweroff(RTX_POWEROFF_ACPI);
    char msg[64];
    snprintf(msg, sizeof(msg), "SYS_POWEROFF(0) returned rc=%ld", r);
    log_line("POWEROFF", msg);
    return 1;
  }

  if (strcmp(mode, "chrome") == 0 || strcmp(mode, "chrome-app") == 0) {
    int rc = run_chrome();
    log_line("DONE", rc == 0 ? "app rc=0" : "app rc!=0");
    return rc == 0 ? 0 : 1;
  }

  check_dev_nodes();

  int bound_cp_local = 0;
  if (!file_exists("/CP/VK/share/vulkan/icd.d/nouveau_icd.x86_64.json") &&
      file_exists("/EXT/cp/VK/share/vulkan/icd.d/nouveau_icd.x86_64.json")) {
    if (vfs_bind("/CP", "/EXT/cp") == 0) {
      bound_cp_local = 1;
      log_line("BIND", "/CP -> /EXT/cp (local)");
    }
  }
  if (!file_exists("/GAME/bin/x64/Cyberpunk2077.exe") &&
      file_exists("/EXT/game/bin/x64/Cyberpunk2077.exe")) {
    if (vfs_bind("/GAME", "/EXT/game") == 0)
      log_line("BIND", "/GAME -> /EXT/game (local)");
  }

  char export_cp[128], export_game[128], export_rw[128];
  resolve_export_path("/RTXCP", RTX_EXPORT_CP, export_cp, sizeof(export_cp));
  resolve_export_path("/RTXGAME", RTX_EXPORT_GAME, export_game, sizeof(export_game));
  resolve_export_path("/RTXRW", RTX_EXPORT_RW, export_rw, sizeof(export_rw));

  int want_game = (strcmp(mode, "cp2077") == 0 ||
                   strcmp(mode, "cp2077-app") == 0 ||
                   strcmp(mode, "cp2077-bench") == 0 ||
                   strcmp(mode, "all") == 0);
  int want_rw = (strcmp(mode, "rimworld") == 0 ||
                 strcmp(mode, "rimworld-app") == 0 ||
                 strcmp(mode, "all") == 0);
  int debian = is_debian_rootfs();
  int has_cp = file_exists("/CP/VK/share/vulkan/icd.d/nouveau_icd.x86_64.json") ||
               file_exists("/CP/CP/VK/share/vulkan/icd.d/nouveau_icd.x86_64.json");
  int has_sys_vk = debian &&
                   (file_exists("/usr/local/share/vulkan/icd.d/nouveau_icd.x86_64.json") ||
                    file_exists("/usr/share/vulkan/icd.d/nouveau_icd.x86_64.json"));
  int rw_only = (strcmp(mode, "rimworld") == 0 || strcmp(mode, "rimworld-app") == 0);
  int need_cp = !has_cp && !(rw_only && has_sys_vk);
  int need_game = want_game && export_game[0] && !file_exists("/GAME/bin/x64/Cyberpunk2077.exe");
  int need_rw = want_rw && export_rw[0] && !find_rimworld_bin(NULL, 0, NULL, 0);

  if (need_cp || need_game || need_rw) {
    if (resolve_nfs_ip() != 0) {
      if (need_cp) {
        if (!is_app)
          maybe_auto_poweroff();
        return 1;
      }
      log_line("NFS", "resolve failed; continuing with local files");
    } else {
      log_line("NFS", g_nfs_ip);
      if (need_cp) {
        if (mount_nfs(export_cp, "/CP") != 0) {
          if (!is_app)
            maybe_auto_poweroff();
          return 2;
        }
      }
      if (need_game)
        mount_nfs(export_game, "/GAME");
      if (need_rw)
        mount_nfs(export_rw, "/NFS");
    }
  }

  /* Bind nested /CP subdirs when staging export exposes /CP/CP/{VK,X11}. */
  if (!file_exists("/CP/VK/lib/libvulkan_nouveau.so") &&
      file_exists("/CP/CP/VK/lib/libvulkan_nouveau.so")) {
    vfs_bind("/CP/VK", "/CP/CP/VK");
  }
  if (!file_exists("/CP/X11/lib/libX11.so.6") &&
      file_exists("/CP/CP/X11/lib/libX11.so.6")) {
    vfs_bind("/CP/X11", "/CP/CP/X11");
  }
  /* Never bind glibc 2.31 /LIB64 onto a Debian 13 (glibc 2.41) rootfs: doing
   * so globally poisons Linux processes whose default LD_LIBRARY_PATH falls
   * back to /LIB64. */
  if (!debian && !file_exists("/LIB64/libc.so.6")) {
    if (file_exists("/EXT/lib64/libc.so.6"))
      vfs_bind("/LIB64", "/EXT/lib64");
    else if (!bound_cp_local && file_exists("/CP/LIB64/libc.so.6"))
      vfs_bind("/LIB64", "/CP/LIB64");
  }

  if (!is_app)
    start_hbrdpd_if_enabled();

  int rc = 0;
  if (strcmp(mode, "probe") == 0) {
    rc = run_probes();
  } else if (strcmp(mode, "hbrdp") == 0) {
    if (g_hbrdp_pid > 0) {
      for (;;) {
        int st = 0;
        int r = waitpid(g_hbrdp_pid, &st, 0);
        if (r < 0) {
          if (errno == EINTR)
            continue;
          rc = 1;
          break;
        }
        if (WIFEXITED(st) && WEXITSTATUS(st) == 0) {
          g_hbrdp_pid = -1;
          g_hbrdp_owned = 0;
          unlink(HBRDP_LOCK_PATH);
          rc = 0;
          break;
        }
        restart_hbrdpd_after_exit(st);
        if (g_hbrdp_pid <= 0) {
          rc = 1;
          break;
        }
      }
    } else {
      log_line("HBRDP", "hbrdp mode requested but hbrdpd binary missing");
      rc = 1;
    }
  } else if (strcmp(mode, "rimworld") == 0 || strcmp(mode, "rimworld-app") == 0) {
    rc = run_rimworld();
  } else if (strcmp(mode, "cp2077") == 0 ||
             strcmp(mode, "cp2077-app") == 0 ||
             strcmp(mode, "cp2077-bench") == 0) {
    rc = run_cp2077(strcmp(mode, "cp2077-app") == 0);
  } else if (strcmp(mode, "chrome") == 0 || strcmp(mode, "chrome-app") == 0) {
    rc = run_chrome();
  } else if (strcmp(mode, "all") == 0) {
    rc = run_probes();
    if (rc == 0 && find_rimworld_bin(NULL, 0, NULL, 0))
      rc = run_rimworld();
    if (rc == 0 && file_exists("/GAME/bin/x64/Cyberpunk2077.exe"))
      rc = run_cp2077(0);
  } else {
    log_line("ERROR", "unknown mode");
    rc = 2;
  }

  if (!is_app) {
    stop_hbrdpd();
    log_line("DONE", rc == 0 ? "rc=0" : "rc!=0");
    maybe_auto_poweroff();
  } else {
    log_line("DONE", rc == 0 ? "app rc=0" : "app rc!=0");
  }
  return rc == 0 ? 0 : 1;
}
