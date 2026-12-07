/*
 * tools/rw/test_rtxlaunch_rimworld.c — End-to-end host integration test for
 * tools/rtx6000/rtxlaunch.c + src/kernel/vfs_bind.c across Debian 13 (glibc
 * 2.41), hybrid RTX/Debian 13, local /EXT/rimworld, and legacy glibc 2.31
 * RimWorld/Chrome launch scenarios.
 *
 * Compiles the REAL tools/rtx6000/rtxlaunch.c (with -Dmain=rtxlaunch_main)
 * and links the REAL src/kernel/vfs_bind.c, routing guest filesystem paths
 * into a temporary /tmp rootfs directory with canonicalization + real
 * vfs_bind_translate() semantics matching src/kernel/vfs.c:vfs_abs_path().
 */
#define _DARWIN_C_SOURCE 1
#define _GNU_SOURCE 1

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "../../src/include/vfs_bind.h"
#include "../../src/user/rwmain_preload.h"

extern int rtxlaunch_main(int argc, char **argv);

/* Kernel limits mirrored from src/include/process.h & program_loader.c */
#define TEST_HO_ENV_LEN 2048
#define TEST_COMPAT_MAX_ENV 128

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond, msg)                                                       \
  do {                                                                         \
    g_checks++;                                                                \
    if (!(cond)) {                                                             \
      g_failures++;                                                            \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, (msg));          \
    }                                                                          \
  } while (0)

/* ---- Sandboxed guest rootfs + mock NFS + spawn recorder ----------------- */

static char g_root[256];
static char g_nfs_root[256];
static char g_cwd[256] = "/";
static char g_logs[16384];
static size_t g_log_len = 0;

struct mount_rec {
  char src[256];
  char target[128];
  int rc;
};
static struct mount_rec g_mounts[32];
static int g_mount_cnt = 0;

struct spawn_rec {
  char path[256];
  char cwd[256];
  char argv[32][256];
  int argc;
  char envp[TEST_COMPAT_MAX_ENV][512];
  int envc;
  size_t env_bytes;
};
static struct spawn_rec g_spawns[16];
static int g_spawn_cnt = 0;
static int g_next_pid = 100;

static void rm_rf(const char *path) {
  if (!path || !path[0]) return;
  char cmd[512];
  snprintf(cmd, sizeof(cmd), "rm -rf '%s'", path);
  (void)system(cmd);
}

static void reset_harness(void) {
  vfs_bind_reset();
  strcpy(g_cwd, "/");
  g_log_len = 0;
  g_logs[0] = '\0';
  g_mount_cnt = 0;
  g_spawn_cnt = 0;
  g_next_pid = 100;
}

/* Canonicalize absolute/relative guest path (folding '.' and '..'), then apply
 * real src/kernel/vfs_bind.c translation, matching src/kernel/vfs.c. */
static int guest_canonical_and_bind(const char *in, char *out, size_t cap) {
  if (!in || !in[0]) return -1;
  char raw[512];
  if (in[0] == '/') {
    snprintf(raw, sizeof(raw), "%s", in);
  } else {
    snprintf(raw, sizeof(raw), "%s/%s",
             strcmp(g_cwd, "/") == 0 ? "" : g_cwd, in);
  }

  /* Fold '.' and '..' components */
  char comps[64][128];
  int ncomp = 0;
  const char *p = raw;
  while (*p) {
    while (*p == '/') p++;
    if (!*p) break;
    const char *e = p;
    while (*e && *e != '/') e++;
    size_t cl = (size_t)(e - p);
    if (cl == 1 && p[0] == '.') {
      /* skip */
    } else if (cl == 2 && p[0] == '.' && p[1] == '.') {
      if (ncomp > 0) ncomp--;
    } else if (ncomp < 64 && cl < sizeof(comps[0])) {
      memcpy(comps[ncomp], p, cl);
      comps[ncomp][cl] = '\0';
      ncomp++;
    }
    p = e;
  }

  char clean[512];
  if (ncomp == 0) {
    strcpy(clean, "/");
  } else {
    size_t pos = 0;
    for (int i = 0; i < ncomp; i++) {
      int n = snprintf(clean + pos, sizeof(clean) - pos, "/%s", comps[i]);
      if (n < 0 || pos + (size_t)n >= sizeof(clean)) return -1;
      pos += (size_t)n;
    }
  }

  char bound[512];
  int t = vfs_bind_translate(clean, bound, (int)sizeof(bound));
  if (t < 0) return -1;
  const char *final_p = (t == 1) ? bound : clean;
  if (strlen(final_p) + 1 > cap) return -1;
  strcpy(out, final_p);
  return 0;
}

static int guest_to_host(const char *guest_path, char *host_out, size_t cap) {
  char resolved[512];
  if (guest_canonical_and_bind(guest_path, resolved, sizeof(resolved)) != 0)
    return -1;
  int n = snprintf(host_out, cap, "%s%s", g_root, resolved);
  return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

static void mkdir_p_host(const char *path) {
  char tmp[512];
  snprintf(tmp, sizeof(tmp), "%s", path);
  for (char *p = tmp + 1; *p; p++) {
    if (*p == '/') {
      *p = '\0';
      (void)mkdir(tmp, 0755);
      *p = '/';
    }
  }
  (void)mkdir(tmp, 0755);
}

static void touch_file(const char *base, const char *rel, const char *content) {
  char full[512];
  snprintf(full, sizeof(full), "%s%s", base, rel);
  char parent[512];
  snprintf(parent, sizeof(parent), "%s", full);
  char *sl = strrchr(parent, '/');
  if (sl) {
    *sl = '\0';
    mkdir_p_host(parent);
  }
  int fd = open(full, O_WRONLY | O_CREAT | O_TRUNC, 0755);
  if (fd >= 0) {
    if (content && content[0]) {
      ssize_t nw = write(fd, content, strlen(content));
      (void)nw;
    }
    close(fd);
  }
}

static void setup_temp_dirs(void) {
  strcpy(g_root, "/tmp/hb-rw-root-XXXXXX");
  if (!mkdtemp(g_root)) {
    perror("mkdtemp g_root");
    exit(2);
  }
  strcpy(g_nfs_root, "/tmp/hb-rw-nfs-XXXXXX");
  if (!mkdtemp(g_nfs_root)) {
    perror("mkdtemp g_nfs_root");
    exit(2);
  }
  reset_harness();
}

static void cleanup_temp_dirs(void) {
  rm_rf(g_root);
  rm_rf(g_nfs_root);
}

/* ---- Hooks invoked by tools/rtx6000/rtxlaunch.c ------------------------- */

int rtx_host_open(const char *path, int flags, ...) {
  mode_t mode = 0644;
  if (flags & O_CREAT) {
    va_list ap;
    va_start(ap, flags);
    mode = (mode_t)va_arg(ap, int);
    va_end(ap);
  }
  char hp[512];
  if (guest_to_host(path, hp, sizeof(hp)) != 0) {
    errno = ENOENT;
    return -1;
  }
  return open(hp, flags, mode);
}

int rtx_host_stat(const char *path, struct stat *st) {
  char hp[512];
  if (guest_to_host(path, hp, sizeof(hp)) != 0) {
    errno = ENOENT;
    return -1;
  }
  return stat(hp, st);
}

int rtx_host_mkdir(const char *path, ...) {
  char hp[512];
  if (guest_to_host(path, hp, sizeof(hp)) != 0) {
    errno = ENOENT;
    return -1;
  }
  return mkdir(hp, 0755);
}

int rtx_host_chdir(const char *path) {
  char resolved[512];
  if (guest_canonical_and_bind(path, resolved, sizeof(resolved)) != 0) {
    errno = ENOENT;
    return -1;
  }
  char hp[512];
  snprintf(hp, sizeof(hp), "%s%s", g_root, resolved);
  struct stat st;
  if (stat(hp, &st) != 0 || !S_ISDIR(st.st_mode)) {
    errno = ENOENT;
    return -1;
  }
  snprintf(g_cwd, sizeof(g_cwd), "%s", resolved);
  return 0;
}

int rtx_host_unlink(const char *path) {
  char hp[512];
  if (guest_to_host(path, hp, sizeof(hp)) != 0) {
    errno = ENOENT;
    return -1;
  }
  return unlink(hp);
}

int rtx_host_mount(const char *src, const char *target) {
  int rc = -1;
  const char *colon = strchr(src, ':');
  if (colon && colon[1] == '/') {
    char export_hp[512];
    snprintf(export_hp, sizeof(export_hp), "%s%s", g_nfs_root, colon + 1);
    struct stat st;
    if (stat(export_hp, &st) == 0 && S_ISDIR(st.st_mode)) {
      char dst_hp[512];
      if (guest_to_host(target, dst_hp, sizeof(dst_hp)) == 0) {
        char cmd[1200];
        snprintf(cmd, sizeof(cmd), "cp -R '%s/.' '%s/'", export_hp, dst_hp);
        if (system(cmd) == 0) rc = 0;
      }
    }
  }
  if (g_mount_cnt < 32) {
    snprintf(g_mounts[g_mount_cnt].src, sizeof(g_mounts[0].src), "%s", src);
    snprintf(g_mounts[g_mount_cnt].target, sizeof(g_mounts[0].target), "%s",
             target);
    g_mounts[g_mount_cnt].rc = rc;
    g_mount_cnt++;
  }
  return rc;
}

int rtx_host_vfs_bind(const char *from, const char *to) {
  return vfs_bind_add(from, to);
}

int rtx_host_spawn_ex(const char *path, char *const argv[], char *const envp[],
                      const int fdmap[][2], int n) {
  (void)fdmap;
  (void)n;
  char hp[512];
  if (guest_to_host(path, hp, sizeof(hp)) != 0) {
    errno = ENOENT;
    return -1;
  }
  struct stat st;
  if (stat(hp, &st) != 0) {
    errno = ENOENT;
    return -1;
  }
  if (g_spawn_cnt >= 16) {
    errno = EAGAIN;
    return -1;
  }
  struct spawn_rec *r = &g_spawns[g_spawn_cnt++];
  memset(r, 0, sizeof(*r));
  snprintf(r->path, sizeof(r->path), "%s", path);
  snprintf(r->cwd, sizeof(r->cwd), "%s", g_cwd);
  for (int i = 0; argv && argv[i] && i < 32; i++) {
    snprintf(r->argv[i], sizeof(r->argv[i]), "%s", argv[i]);
    r->argc++;
  }
  size_t eb = 0;
  for (int i = 0; envp && envp[i] && i < TEST_COMPAT_MAX_ENV; i++) {
    snprintf(r->envp[i], sizeof(r->envp[i]), "%s", envp[i]);
    eb += strlen(envp[i]) + 1;
    r->envc++;
  }
  r->env_bytes = eb;
  if (eb >= TEST_HO_ENV_LEN || r->envc > TEST_COMPAT_MAX_ENV) {
    errno = E2BIG;
    return -1;
  }
  return g_next_pid++;
}

int rtx_host_waitpid(int pid, int *status, int options) {
  (void)options;
  if (status) *status = 0;
  return pid;
}

int rtx_host_kill(int pid, int sig) {
  (void)pid;
  (void)sig;
  return -1;
}

ssize_t rtx_host_write(int fd, const void *buf, size_t len) {
  if (fd == 1 && g_log_len + len < sizeof(g_logs) - 1) {
    memcpy(g_logs + g_log_len, buf, len);
    g_log_len += len;
    g_logs[g_log_len] = '\0';
    return (ssize_t)len;
  }
  return write(fd, buf, len);
}

int rtx_host_usleep(unsigned int usec) {
  (void)usec;
  return 0;
}

/* ---- Helpers for assertions --------------------------------------------- */

static const char *find_env(const struct spawn_rec *r, const char *key) {
  size_t kl = strlen(key);
  for (int i = 0; i < r->envc; i++) {
    if (strncmp(r->envp[i], key, kl) == 0 && r->envp[i][kl] == '=')
      return r->envp[i] + kl + 1;
  }
  return NULL;
}

static int path_has_dir(const char *colon_list, const char *dir) {
  if (!colon_list) return 0;
  size_t dl = strlen(dir);
  const char *p = colon_list;
  while (*p) {
    const char *e = strchr(p, ':');
    size_t cl = e ? (size_t)(e - p) : strlen(p);
    if (cl == dl && strncmp(p, dir, dl) == 0) return 1;
    if (!e) break;
    p = e + 1;
  }
  return 0;
}

static int path_dir_index(const char *colon_list, const char *dir) {
  if (!colon_list) return -1;
  size_t dl = strlen(dir);
  const char *p = colon_list;
  int idx = 0;
  while (*p) {
    const char *e = strchr(p, ':');
    size_t cl = e ? (size_t)(e - p) : strlen(p);
    if (cl == dl && strncmp(p, dir, dl) == 0) return idx;
    if (!e) break;
    p = e + 1;
    idx++;
  }
  return -1;
}

static int guest_path_exists(const char *guest_path) {
  char hp[512];
  if (guest_to_host(guest_path, hp, sizeof(hp)) != 0) return 0;
  struct stat st;
  return stat(hp, &st) == 0;
}

static int guest_path_resolves_to(const char *guest_path, const char *want) {
  char resolved[512];
  if (guest_canonical_and_bind(guest_path, resolved, sizeof(resolved)) != 0)
    return 0;
  return strcmp(resolved, want) == 0;
}

static int mounted_target(const char *target) {
  for (int i = 0; i < g_mount_cnt; i++) {
    if (strcmp(g_mounts[i].target, target) == 0) return 1;
  }
  return 0;
}

/* ---- Test Scenarios ----------------------------------------------------- */

static void populate_mock_cp_on_ext(void) {
  touch_file(g_root, "/EXT/cp/VK/share/vulkan/icd.d/nouveau_icd.x86_64.json", "{}");
  touch_file(g_root, "/EXT/cp/VK/lib/libvulkan_nouveau.so", "nvk");
  touch_file(g_root, "/EXT/cp/VK/lib/libGL.so.1", "zink");
  touch_file(g_root, "/EXT/cp/VK/lib/dri/zink_dri.so", "zink_dri");
  touch_file(g_root, "/EXT/cp/X11/lib/libX11.so.6", "realx11");
}

static void populate_mock_rw_tree(const char *base, const char *prefix) {
  char p[256];
  snprintf(p, sizeof(p), "%s/RimWorldLinux", prefix);
  touch_file(base, p, "elf");
  snprintf(p, sizeof(p), "%s/UnityPlayer.so", prefix);
  touch_file(base, p, "unity");
  snprintf(p, sizeof(p), "%s/RimWorldLinux_Data/MonoBleedingEdge/x86_64/libmonobdwgc-2.0.so", prefix);
  touch_file(base, p, "mono");
  snprintf(p, sizeof(p), "%s/RimWorldLinux_Data/MonoBleedingEdge/x86_64/libmono-native.so", prefix);
  touch_file(base, p, "mononative");
  snprintf(p, sizeof(p), "%s/RimWorldLinux_Data/MonoBleedingEdge/x86_64/libMonoPosixHelper.so", prefix);
  touch_file(base, p, "monoposix");
  snprintf(p, sizeof(p), "%s/RimWorldLinux_Data/Managed/mscorlib.dll", prefix);
  touch_file(base, p, "mscorlib");
  snprintf(p, sizeof(p), "%s/RimWorldLinux_Data/Plugins/lib_burst_generated.so", prefix);
  touch_file(base, p, "burst");
}

static void test_scenario1_debian13_rtx_nfs_rimworld(void) {
  printf("== Scenario 1: Debian 13 + RTX /EXT/cp + NFS RimWorld (3x launch) ==\n");
  setup_temp_dirs();
  touch_file(g_root, "/lib/x86_64-linux-gnu/libc.so.6", "glibc241");
  touch_file(g_root, "/usr/lib/x86_64-linux-gnu/libc.so.6", "glibc241");
  touch_file(g_root, "/lib64/ld-linux-x86-64.so.2", "ld241");
  touch_file(g_root, "/EXT/lib64/libc.so.6", "glibc231-poison");
  touch_file(g_root, "/EXT/rwdso/UnityPlayer.so", "up");
  touch_file(g_root, "/EXT/rwdso/libmono-native.so", "mn");
  touch_file(g_root, "/EXT/rwdso/libMonoPosixHelper.so", "mph");
  touch_file(g_root, "/EXT/rwmanaged/mscorlib.dll", "mscorlib");
  populate_mock_cp_on_ext();
  populate_mock_rw_tree(g_nfs_root, "/srv/nfs/rimworld");
  touch_file(g_root, "/NFSSERVER", "192.168.0.25\n");
  touch_file(g_root, "/RTXRW", "/srv/nfs/rimworld\n");
  touch_file(g_root, "/RTXGAME", "/srv/nfs/cp-game\n");

  char *av[] = {"RTXLAUNCH.BIN", "rimworld-app", NULL};
  for (int run = 0; run < 3; run++) {
    int rc = rtxlaunch_main(2, av);
    CHECK(rc == 0, "S1: rtxlaunch rimworld-app returns 0 on repeated launches");
  }

  CHECK(g_spawn_cnt == 3, "S1: RimWorld spawned on all 3 desktop launches");
  CHECK(!mounted_target("/GAME"),
        "S1: rimworld-app must NOT mount unrelated /GAME NFS export");
  CHECK(guest_path_resolves_to("/usr/lib/../lib/libmono-native.so",
                               "/EXT/rwdso/libmono-native.so"),
        "S1: Mono $mono_libdir/libmono-native.so resolves on Debian 13");
  CHECK(guest_path_resolves_to("/usr/lib/../lib/libMonoPosixHelper.so",
                               "/EXT/rwdso/libMonoPosixHelper.so"),
        "S1: Mono $mono_libdir/libMonoPosixHelper.so resolves on Debian 13");
  CHECK(guest_path_resolves_to("/usr/lib/x86_64-linux-gnu/libc.so.6",
                               "/usr/lib/x86_64-linux-gnu/libc.so.6"),
        "S1: Debian /usr/lib/x86_64-linux-gnu is NOT over-mounted");
  CHECK(!guest_path_exists("/LIB64/libc.so.6"),
        "S1: /LIB64 must NOT be bound to glibc 2.31 /EXT/lib64 on Debian 13");

  if (g_spawn_cnt > 0) {
    const struct spawn_rec *r = &g_spawns[g_spawn_cnt - 1];
    CHECK(strcmp(r->path, "/NFS/RimWorldLinux") == 0,
          "S1: spawns /NFS/RimWorldLinux");
    CHECK(strcmp(r->cwd, "/NFS") == 0, "S1: chdir to /NFS");
    const char *ld = find_env(r, "LD_LIBRARY_PATH");
    CHECK(ld != NULL, "S1: LD_LIBRARY_PATH set");
    CHECK(path_dir_index(ld, "/CP/X11/lib") == 0,
          "S1: /CP/X11/lib first in LD_LIBRARY_PATH");
    CHECK(path_has_dir(ld, "/CP/VK/lib"),
          "S1: /CP/VK/lib in LD_LIBRARY_PATH");
    CHECK(path_has_dir(ld, "/EXT/rwdso"),
          "S1: /EXT/rwdso included when /EXT/rwdso/UnityPlayer.so exists");
    CHECK(!path_has_dir(ld, "/LIB64") && !path_has_dir(ld, "/CP/LIB64"),
          "S1: glibc 2.31 /LIB64 excluded on Debian 13");
    const char *pg = find_env(r, "RW_PRELOAD_GLOBAL");
    CHECK(pg != NULL && strcmp(pg, "0") == 0,
          "S1: RW_PRELOAD_GLOBAL=0 prevents xcompat /LIB64/libX11.so.6 hijack");
  }
  cleanup_temp_dirs();
}

static void test_scenario2_debian13_local_ext_rimworld(void) {
  printf("== Scenario 2: Debian 13 + local /EXT/rimworld (no NFS) ==\n");
  setup_temp_dirs();
  touch_file(g_root, "/lib/x86_64-linux-gnu/libc.so.6", "glibc241");
  touch_file(g_root, "/usr/lib/x86_64-linux-gnu/libc.so.6", "glibc241");
  populate_mock_cp_on_ext();
  populate_mock_rw_tree(g_root, "/EXT/rimworld");

  char *av[] = {"RTXLAUNCH.BIN", "rimworld-app", NULL};
  int rc = rtxlaunch_main(2, av);
  CHECK(rc == 0, "S2: local /EXT/rimworld launches without /NFSSERVER");
  CHECK(g_spawn_cnt == 1, "S2: spawned RimWorld once");
  CHECK(g_mount_cnt == 0, "S2: zero NFS mounts attempted for local /EXT/rimworld");
  CHECK(guest_path_resolves_to(
            "/usr/lib/../lib/libmono-native.so",
            "/EXT/rimworld/RimWorldLinux_Data/MonoBleedingEdge/x86_64/libmono-native.so"),
        "S2: Mono libmono-native.so resolves directly to /EXT/rimworld tree");
  if (g_spawn_cnt == 1) {
    const struct spawn_rec *r = &g_spawns[0];
    CHECK(strcmp(r->path, "/EXT/rimworld/RimWorldLinux") == 0,
          "S2: spawns /EXT/rimworld/RimWorldLinux");
    CHECK(strcmp(r->cwd, "/EXT/rimworld") == 0, "S2: chdir to /EXT/rimworld");
    const char *up = find_env(r, "RW_UNITYPLAYER");
    CHECK(up && strcmp(up, "/EXT/rimworld/UnityPlayer.so") == 0,
          "S2: RW_UNITYPLAYER points to /EXT/rimworld/UnityPlayer.so");
    const char *dso = find_env(r, "RW_DSO_DIR");
    CHECK(dso && strcmp(dso, "/EXT/rimworld/RimWorldLinux_Data/MonoBleedingEdge/x86_64") == 0,
          "S2: RW_DSO_DIR points to /EXT/rimworld Mono dir");
  }
  cleanup_temp_dirs();
}

static void test_scenario3_pure_debian13_system_vulkan(void) {
  printf("== Scenario 3: Pure Debian 13 + system Vulkan/GL (no /CP, no NFS) ==\n");
  setup_temp_dirs();
  touch_file(g_root, "/lib/x86_64-linux-gnu/libc.so.6", "glibc241");
  touch_file(g_root, "/usr/lib/x86_64-linux-gnu/libc.so.6", "glibc241");
  touch_file(g_root, "/usr/lib/x86_64-linux-gnu/libGL.so.1", "sysgl");
  touch_file(g_root, "/usr/lib/x86_64-linux-gnu/libX11.so.6", "sysx11");
  touch_file(g_root, "/usr/lib/x86_64-linux-gnu/dri/zink_dri.so", "syszink");
  touch_file(g_root, "/usr/local/share/vulkan/icd.d/nouveau_icd.x86_64.json", "{}");
  populate_mock_rw_tree(g_root, "/EXT/rimworld");

  char *av[] = {"RTXLAUNCH.BIN", "rimworld-app", NULL};
  int rc = rtxlaunch_main(2, av);
  CHECK(rc == 0, "S3: launches cleanly with Debian system Vulkan/GL and no /CP");
  CHECK(g_spawn_cnt == 1, "S3: spawned RimWorld once");
  if (g_spawn_cnt == 1) {
    const struct spawn_rec *r = &g_spawns[0];
    const char *icd = find_env(r, "VK_ICD_FILENAMES");
    CHECK(icd && strcmp(icd, "/usr/local/share/vulkan/icd.d/nouveau_icd.x86_64.json") == 0,
          "S3: VK_ICD_FILENAMES falls back to /usr/local/share/vulkan/icd.d/nouveau_icd.x86_64.json");
    const char *dri = find_env(r, "LIBGL_DRIVERS_PATH");
    CHECK(dri && strcmp(dri, "/usr/lib/x86_64-linux-gnu/dri") == 0,
          "S3: LIBGL_DRIVERS_PATH falls back to /usr/lib/x86_64-linux-gnu/dri");
  }
  cleanup_temp_dirs();
}

static void test_scenario4_legacy_glibc231_rtx_disk(void) {
  printf("== Scenario 4: Non-Debian glibc 2.31 RTX disk + NFS RimWorld ==\n");
  setup_temp_dirs();
  touch_file(g_root, "/lib64/ld-linux-x86-64.so.2", "ld231");
  touch_file(g_root, "/LIB64/libc.so.6", "glibc231");
  touch_file(g_root, "/LIB64/libX11.so.6", "xcompat-pipe-shim");
  touch_file(g_root, "/LIB64/libz.so.1", "zlib231");
  populate_mock_cp_on_ext();
  populate_mock_rw_tree(g_nfs_root, "/srv/nfs/rimworld");
  touch_file(g_root, "/NFSSERVER", "192.168.0.25\n");
  touch_file(g_root, "/RTXRW", "/srv/nfs/rimworld\n");

  char *av[] = {"RTXLAUNCH.BIN", "rimworld-app", NULL};
  int rc = rtxlaunch_main(2, av);
  CHECK(rc == 0, "S4: glibc 2.31 RTX rimworld-app returns 0");
  CHECK(g_spawn_cnt == 1, "S4: spawned RimWorld once");
  CHECK(guest_path_exists("/usr/lib/../lib/libmono-native.so"),
        "S4: Mono libmono-native.so resolves on non-Debian rootfs");
  if (g_spawn_cnt == 1) {
    const struct spawn_rec *r = &g_spawns[0];
    const char *ld = find_env(r, "LD_LIBRARY_PATH");
    CHECK(ld != NULL, "S4: LD_LIBRARY_PATH set");
    int x11_i = path_dir_index(ld, "/CP/X11/lib");
    int vk_i = path_dir_index(ld, "/CP/VK/lib");
    int lib64_i = path_dir_index(ld, "/LIB64");
    CHECK(x11_i >= 0 && vk_i >= 0 && lib64_i >= 0,
          "S4: /CP/X11/lib, /CP/VK/lib, and /LIB64 all present on glibc 2.31 disk");
    CHECK(x11_i < lib64_i && vk_i < lib64_i,
          "S4: real /CP/X11/lib and /CP/VK/lib precede /LIB64 xcompat");
    const char *pg = find_env(r, "RW_PRELOAD_GLOBAL");
    CHECK(pg != NULL && strcmp(pg, "0") == 0,
          "S4: RW_PRELOAD_GLOBAL=0 blocks xcompat /LIB64/libX11.so.6 preload");
  }
  cleanup_temp_dirs();
}

static void test_scenario5_chrome_app_clean_ldpath(void) {
  printf("== Scenario 5: Debian 13 rtxlaunch chrome-app LD_LIBRARY_PATH ==\n");
  setup_temp_dirs();
  touch_file(g_root, "/lib/x86_64-linux-gnu/libc.so.6", "glibc241");
  touch_file(g_root, "/usr/lib/x86_64-linux-gnu/libc.so.6", "glibc241");
  touch_file(g_root, "/usr/bin/bash", "bash");
  touch_file(g_root, "/usr/local/bin/hobbyos-launch-chrome", "#!/bin/bash\n");
  touch_file(g_root, "/LIB64/libc.so.6", "glibc231-poison");

  char *av[] = {"RTXLAUNCH.BIN", "chrome-app", NULL};
  int rc = rtxlaunch_main(2, av);
  CHECK(rc == 0, "S5: rtxlaunch chrome-app returns 0");
  CHECK(g_spawn_cnt == 1, "S5: Chrome launcher spawned once");
  if (g_spawn_cnt == 1) {
    const struct spawn_rec *r = &g_spawns[0];
    const char *ld = find_env(r, "LD_LIBRARY_PATH");
    CHECK(ld != NULL,
          "S5: chrome-app sets explicit LD_LIBRARY_PATH (prevents /LIB64 fallback)");
    CHECK(ld && path_dir_index(ld, "/lib/x86_64-linux-gnu") == 0,
          "S5: chrome-app LD_LIBRARY_PATH puts /lib/x86_64-linux-gnu first");
    CHECK(ld && path_has_dir(ld, "/usr/lib/x86_64-linux-gnu"),
          "S5: chrome-app LD_LIBRARY_PATH includes /usr/lib/x86_64-linux-gnu");
    CHECK(!path_has_dir(ld, "/LIB64"),
          "S5: chrome-app LD_LIBRARY_PATH excludes glibc 2.31 /LIB64");
  }
  cleanup_temp_dirs();
}

static void test_scenario6_rwmain_preload_guard(void) {
  printf("== Scenario 6: rwmain_preload.h xcompat preload guard ==\n");
  CHECK(rwmain_should_skip_xcompat_preload("0", NULL, "/LIB64:/RWDSO", 0) == 1,
        "S6: RW_PRELOAD_GLOBAL=0 disables /LIB64 xcompat preload");
  CHECK(rwmain_should_skip_xcompat_preload(NULL, "zink", "/LIB64:/NFS", 0) == 1,
        "S6: MESA_LOADER_DRIVER_OVERRIDE=zink disables /LIB64 xcompat preload");
  CHECK(rwmain_should_skip_xcompat_preload(
            NULL, NULL, "/CP/X11/lib:/CP/VK/lib:/LIB64", 0) == 1,
        "S6: /CP/X11/lib in LD_LIBRARY_PATH disables /LIB64 xcompat preload");
  CHECK(rwmain_should_skip_xcompat_preload(NULL, NULL, "/NFS", 1) == 1,
        "S6: Debian system libX11 disables /LIB64 xcompat preload");
  CHECK(rwmain_should_skip_xcompat_preload(NULL, NULL, "/LIB64:/RWDSO:/NFS", 0) == 0,
        "S6: legacy softpipe RWLAUNCH.BIN still preloads /LIB64 xcompat");
  CHECK(rwmain_should_skip_xcompat_preload("/custom/libX11.so.6", "zink",
                                           "/CP/X11/lib", 1) == 0,
        "S6: explicit custom RW_PRELOAD_GLOBAL list is honored");
}

static int argv_has_pair(const struct spawn_rec *r, const char *flag,
                         const char *val) {
  for (int i = 0; i + 1 < r->argc; i++) {
    if (strcmp(r->argv[i], flag) == 0 && strcmp(r->argv[i + 1], val) == 0)
      return 1;
  }
  return 0;
}

static int read_guest_file(const char *guest_path, char *out, size_t cap) {
  char hp[512];
  if (guest_to_host(guest_path, hp, sizeof(hp)) != 0) return -1;
  int fd = open(hp, O_RDONLY);
  if (fd < 0) return -1;
  ssize_t n = read(fd, out, cap - 1);
  close(fd);
  if (n < 0) return -1;
  out[n] = '\0';
  return (int)n;
}

static void test_scenario7_r2_prefs_resolution_and_fmod_audio(void) {
  printf("== Scenario 7: Live r2 Prefs.xml 0x0 heal, screen-size CLI, FMOD audio ==\n");
  setup_temp_dirs();
  touch_file(g_root, "/lib/x86_64-linux-gnu/libc.so.6", "glibc241");
  touch_file(g_root, "/usr/lib/x86_64-linux-gnu/libc.so.6", "glibc241");
  touch_file(g_root, "/usr/lib/x86_64-linux-gnu/libasound.so.2", "alsa2");
  touch_file(g_root, "/run/user/1000/pulse/native", "sock");
  touch_file(g_root, "/X11/XSESSION.ENV",
             "HB_SECOND_SCREEN=0\nHB_SCREEN_SIZE=1920x1080\n");
  populate_mock_cp_on_ext();
  populate_mock_rw_tree(g_root, "/EXT/rimworld");

  /* Replicate VM 415's exact corrupt 0x0 Prefs.xml (#19) */
  const char *prefs_path =
      "/EXT/rwhome/.config/unity3d/Ludeon Studios/RimWorld by Ludeon Studios/Config/Prefs.xml";
  touch_file(g_root, prefs_path,
             "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
             "<PrefsData>\n"
             "  <volumeGame>0.8</volumeGame>\n"
             "  <screenWidth>0</screenWidth>\n"
             "  <screenHeight>0</screenHeight>\n"
             "  <fullscreen>False</fullscreen>\n"
             "  <langFolderName>English</langFolderName>\n"
             "</PrefsData>\n");

  char *av[] = {"RTXLAUNCH.BIN", "rimworld-app", NULL};
  int rc = rtxlaunch_main(2, av);
  CHECK(rc == 0, "S7: rimworld-app returns 0 with PulseAudio + libasound.so.2");
  CHECK(guest_path_resolves_to("/usr/lib/x86_64-linux-gnu/libasound.so",
                               "/usr/lib/x86_64-linux-gnu/libasound.so.2"),
        "S7: unversioned libasound.so binds to libasound.so.2 for FMOD");
  if (g_spawn_cnt == 1) {
    const struct spawn_rec *r = &g_spawns[0];
    CHECK(argv_has_pair(r, "-screen-width", "1920") &&
              argv_has_pair(r, "-screen-height", "1080"),
          "S7: passes -screen-width 1920 -screen-height 1080 from XSESSION.ENV");
    const char *ps = find_env(r, "PULSE_SERVER");
    CHECK(ps && strcmp(ps, "unix:/run/user/1000/pulse/native") == 0,
          "S7: sets PULSE_SERVER when /run/user/1000/pulse/native exists");
    CHECK(find_env(r, "SDL_AUDIODRIVER") == NULL,
          "S7: does not force SDL_AUDIODRIVER=dummy when PulseAudio socket exists");
  }
  char healed[1024];
  CHECK(read_guest_file(prefs_path, healed, sizeof(healed)) > 0,
        "S7: Prefs.xml still readable after heal");
  CHECK(strstr(healed, "<screenWidth>1920</screenWidth>") != NULL &&
            strstr(healed, "<screenHeight>1080</screenHeight>") != NULL,
        "S7: corrupt <screenWidth>0</screenWidth>/<screenHeight>0</screenHeight> healed");
  CHECK(strstr(healed, "<volumeGame>0.8</volumeGame>") != NULL &&
            strstr(healed, "<langFolderName>English</langFolderName>") != NULL,
        "S7: Prefs.xml heal preserves all user settings");

  /* Second check: headless VM with NO PulseAudio socket and NO /dev/snd ->
   * falls back to SDL_AUDIODRIVER=dummy and default 1280x720 when XSESSION.ENV absent. */
  cleanup_temp_dirs();
  setup_temp_dirs();
  touch_file(g_root, "/lib/x86_64-linux-gnu/libc.so.6", "glibc241");
  touch_file(g_root, "/usr/lib/x86_64-linux-gnu/libc.so.6", "glibc241");
  populate_mock_cp_on_ext();
  populate_mock_rw_tree(g_root, "/EXT/rimworld");
  rc = rtxlaunch_main(2, av);
  CHECK(rc == 0, "S7b: headless rimworld-app returns 0");
  if (g_spawn_cnt == 1) {
    const struct spawn_rec *r = &g_spawns[0];
    CHECK(argv_has_pair(r, "-screen-width", "1280") &&
              argv_has_pair(r, "-screen-height", "720"),
          "S7b: defaults to -screen-width 1280 -screen-height 720 without XSESSION.ENV");
    const char *ad = find_env(r, "SDL_AUDIODRIVER");
    CHECK(ad && strcmp(ad, "dummy") == 0,
          "S7b: sets SDL_AUDIODRIVER=dummy when neither PulseAudio nor ALSA exists");
  }
  cleanup_temp_dirs();
}

static void test_scenario8_cp2077_present_mode(void) {
  printf("== Scenario 8: cp2077-app mailbox vs cp2077/cp2077-bench immediate ==\n");
  setup_temp_dirs();
  populate_mock_cp_on_ext();
  touch_file(g_root, "/EXT/cp/WINE/bin/wine", "wine");
  touch_file(g_root, "/EXT/game/bin/x64/Cyberpunk2077.exe", "pe");

  char *av_app[] = {"RTXLAUNCH.BIN", "cp2077-app", NULL};
  int rc = rtxlaunch_main(2, av_app);
  CHECK(rc == 0, "S8: cp2077-app returns 0");
  CHECK(g_spawn_cnt == 1, "S8: cp2077-app spawns wine once");
  if (g_spawn_cnt == 1) {
    const char *pm = find_env(&g_spawns[0], "MESA_VK_WSI_PRESENT_MODE");
    CHECK(pm && strcmp(pm, "mailbox") == 0,
          "S8: interactive cp2077-app uses MESA_VK_WSI_PRESENT_MODE=mailbox");
  }

  g_spawn_cnt = 0;
  char *av_bench[] = {"RTXLAUNCH.BIN", "cp2077", NULL};
  rc = rtxlaunch_main(2, av_bench);
  CHECK(rc == 0, "S8: cp2077 returns 0");
  if (g_spawn_cnt == 1) {
    const char *pm = find_env(&g_spawns[0], "MESA_VK_WSI_PRESENT_MODE");
    CHECK(pm && strcmp(pm, "immediate") == 0,
          "S8: uncapped cp2077 mode keeps MESA_VK_WSI_PRESENT_MODE=immediate");
  }

  g_spawn_cnt = 0;
  char *av_explicit[] = {"RTXLAUNCH.BIN", "cp2077-bench", NULL};
  rc = rtxlaunch_main(2, av_explicit);
  CHECK(rc == 0, "S8: cp2077-bench returns 0");
  if (g_spawn_cnt == 1) {
    const char *pm = find_env(&g_spawns[0], "MESA_VK_WSI_PRESENT_MODE");
    CHECK(pm && strcmp(pm, "immediate") == 0,
          "S8: cp2077-bench mode keeps MESA_VK_WSI_PRESENT_MODE=immediate");
  }
  cleanup_temp_dirs();
}

int main(void) {
  test_scenario1_debian13_rtx_nfs_rimworld();
  test_scenario2_debian13_local_ext_rimworld();
  test_scenario3_pure_debian13_system_vulkan();
  test_scenario4_legacy_glibc231_rtx_disk();
  test_scenario5_chrome_app_clean_ldpath();
  test_scenario6_rwmain_preload_guard();
  test_scenario7_r2_prefs_resolution_and_fmod_audio();
  test_scenario8_cp2077_present_mode();

  printf("rtxlaunch_rimworld: %d checks, %d failures\n", g_checks, g_failures);
  if (g_failures) {
    printf("RTXLAUNCH RIMWORLD TEST FAILED\n");
    return 1;
  }
  printf("RTXLAUNCH RIMWORLD TEST PASSED\n");
  return 0;
}
