#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

#include "../user_include/libc.h"
#include "../user_include/graphics/graphics.h"

#undef open
#undef read
#undef write
#undef close
#undef exit
#undef kill
#undef fork
#undef pipe

/* errno on the host is glibc's macro-backed per-thread state (see libc.h);
 * the ho_* mocks inherit it from the Linux C library, so no definition is
 * needed here. The in-OS build gets `int errno` from src/user/libc.c. */

int ho_open(const char *filename, int flags, ...) {
  /* Be FAITHFUL to the caller's flags: musl open(dir, O_RDONLY|O_DIRECTORY)
     must behave exactly like Linux open(dir, O_RDONLY|O_DIRECTORY), which a
     shim that forces O_RDWR|O_CREAT breaks (EISDIR).  GB-083 surfaced this
     fidelity bug by routing leg B through the shims.  Pass through the
     caller's mode and flags as-is (O_ACCMODE | O_DIRECTORY | O_TRUNC |
     O_APPEND); the shell redirection tests already pass O_CREAT|O_TRUNC
     explicitly, so no implicit O_CREAT is needed to preserve them. A va_arg
     mode is only honoured when the caller sets O_CREAT. */
  int host = flags & (O_ACCMODE | O_DIRECTORY | O_TRUNC | O_APPEND | O_CREAT);
  /* Mode: honor the caller-supplied mode when O_CREAT.  This was previously
     unsafe because the tree had *52* call sites passing O_CREAT with no third
     argument — reading va_arg then was UB and created mode-0000 files.  GB-084
     fixed every one of those sites to pass an explicit mode (open_mode_scan.sh
     now FAILs on any 2-arg O_CREAT open), so the supplied mode is now always
     present and always honored here.  This makes leg B agree with real Linux,
     which honors the mode bit-for-bit (the differential's mode_is_0600 row). */
  mode_t mode = 0644;
  if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = (mode_t)va_arg(ap, int); va_end(ap); }
  return open(filename, host, mode);
}

int ho_dup(int fd) {
  return dup(fd);
}

int ho_dup2(int oldfd, int newfd) {
  return dup2(oldfd, newfd);
}

int ho_close(int fd) {
  return close(fd);
}

ssize_t ho_read(int fd, void *buf, size_t size) {
  return read(fd, buf, size);
}

ssize_t ho_write(int fd, const void *buf, size_t size) {
  return write(fd, buf, size);
}

void ho_exit(int status) {
  exit(status);
}

int ho_kill(int pid, int sig) {
  return kill(pid, sig);
}

int ho_fork(void) {
  return fork();
}

int ho_pipe(int fds[2]) {
  return pipe(fds);
}

// Mock Framebuffer
static uint32_t *mock_fb = NULL;
#define MOCK_FB_SIZE (SCREEN_WIDTH * SCREEN_HEIGHT * 4)

void print(const char *str) {
  write(1, str, strlen(str));
}

void print_console(const char *str) {
  write(1, str, strlen(str));
}

void print_hex(long val) {
  printf("0x%016lx", val);
}

// Test hook: when set, spawn2() only records the request and returns
// mock_spawn2_result, so tests can assert spawn calls without executing.
int mock_spawn2_intercept = 0;
int mock_spawn2_result = 4242;
char mock_spawn2_last_file[64] = {0};
int mock_spawn2_last_stdin = -1;
int mock_spawn2_last_stdout = -1;
int mock_spawn2_last_stderr = -1;

/* get_args(): the kernel hands each process its spawn-time argument string
 * (used by the file manager's "open in editor" / run-in-window launches).
 * The host mock returns a settable buffer so tests can simulate one. */
char mock_get_args_buf[128] = "";
int mock_get_args_result = 0;      /* 0 = success, -1 = error */

int get_args(char *buf, int size) {
  if (mock_get_args_result != 0) return mock_get_args_result;
  if (buf && size > 0) {
    int i = 0;
    while (mock_get_args_buf[i] && i < size - 1) {
      buf[i] = mock_get_args_buf[i];
      i++;
    }
    buf[i] = '\0';
  }
  return 0;
}

/* Every child spawn2() really starts is killed and reaped when the host test
 * exits.  The desktop host tests (editor_test_host) launch EDITOR.BIN through
 * the real desktop code and then exit() from a flush callback; nothing reaped
 * the ./EDITOR.BIN_host child, which sat in a pipe read under init forever --
 * one per `make host_tests` (strix: ~70 across the lane trees, up to 2 days
 * old).  atexit covers exit()/return; on Linux PR_SET_PDEATHSIG also covers a
 * parent killed by HOST_RUN's timeout or a signal.  Guard:
 * tools/host/spawn_reap_test.py. */
#define HOST_SPAWN_MAX 64
static pid_t host_spawned[HOST_SPAWN_MAX];
static int host_spawned_n = 0;

static void host_reap_spawned(void) {
  for (int i = 0; i < host_spawned_n; i++) {
    pid_t c = host_spawned[i];
    host_spawned[i] = 0;
    if (c <= 0) continue;
    /* Only a child that is still ours and still running is killed: one the
     * test already waited for is gone (ECHILD), so its pid is never signalled
     * after it could have been reused. */
    if (waitpid(c, NULL, WNOHANG) != 0) continue;
    kill(c, SIGKILL);
    waitpid(c, NULL, 0);
  }
  host_spawned_n = 0;
}

int spawn2(const char *filename, int stdin_fd, int stdout_fd, int stderr_fd, const char *args) {
  if (mock_spawn2_intercept) {
    snprintf(mock_spawn2_last_file, sizeof(mock_spawn2_last_file), "%s", filename);
    mock_spawn2_last_stdin = stdin_fd;
    mock_spawn2_last_stdout = stdout_fd;
    mock_spawn2_last_stderr = stderr_fd;
    return mock_spawn2_result;
  }
  pid_t parent = getpid();
  pid_t pid = fork();
  if (pid < 0) return -1;
  if (pid == 0) {
#ifdef __linux__
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (getppid() != parent) _exit(1); /* the parent is already gone */
#else
    (void)parent;
#endif
    if (stdin_fd >= 0 && stdin_fd != 0) {
      dup2(stdin_fd, 0);
      close(stdin_fd);
    }
    if (stdout_fd >= 0 && stdout_fd != 1) {
      dup2(stdout_fd, 1);
      close(stdout_fd);
    }
    if (stderr_fd >= 0 && stderr_fd != 2) {
      dup2(stderr_fd, 2);
      close(stderr_fd);
    }

    // Append _host to filename to execute the host version
    char host_filename[256];
    snprintf(host_filename, sizeof(host_filename), "./%s_host", filename);

    char *argv[] = {host_filename, NULL};
    execv(host_filename, argv);
    perror("execv failed");
    _exit(1);
  }
  if (host_spawned_n == 0) atexit(host_reap_spawned);
  if (host_spawned_n < HOST_SPAWN_MAX) host_spawned[host_spawned_n++] = pid;
  return pid;
}

int spawn(const char *filename, const char *args) {
  (void)args;
  return spawn2(filename, -1, -1, -1, NULL);
}

void *map_fb(void) {
  if (!mock_fb) {
    mock_fb = malloc(MOCK_FB_SIZE);
    memset(mock_fb, 0, MOCK_FB_SIZE);
  }
  return mock_fb;
}

static void (*flush_callback)(void) = NULL;

void set_flush_callback(void (*cb)(void)) {
  flush_callback = cb;
}

/* GX (docs/graphics-accel.md): host mocks for the damage-rect present.
 * flush_fb() and flush_fb_rect()/flush_fb_rects() route through the same
 * flush callback (existing tests count frames that way); the rect mocks
 * also RECORD the presented rectangles so host tests can assert exactly
 * what the desktop asked the driver for.  mock_flush_reset() clears the
 * recorders; the counters below are the whole accessor surface (matching
 * the other mock recorder globals in this file). */
#define MOCK_FLUSH_RECT_MAX 32
int mock_flush_full_count = 0;                /* flush_fb() calls          */
int mock_flush_rect_calls = 0;                /* flush_fb_rect(s) calls    */
int mock_flush_rect_count = 0;                /* rects in the last call    */
int mock_flush_last_full = 0;                 /* last call was flush_fb()  */
struct fb_rect mock_flush_rects[MOCK_FLUSH_RECT_MAX];

void mock_flush_reset(void) {
  mock_flush_full_count = 0;
  mock_flush_rect_calls = 0;
  mock_flush_rect_count = 0;
  mock_flush_last_full = 0;
}

void flush_fb(void) {
  mock_flush_full_count++;
  mock_flush_last_full = 1;
  mock_flush_rect_count = 0;
  if (flush_callback) {
    flush_callback();
  }
}

int flush_fb_rects(const struct fb_rect *rects, int count) {
  mock_flush_rect_calls++;
  mock_flush_last_full = 0;
  if (count < 0) count = 0;
  if (count > MOCK_FLUSH_RECT_MAX) count = MOCK_FLUSH_RECT_MAX;
  for (int i = 0; i < count; i++) {
    mock_flush_rects[i] = rects[i];
  }
  mock_flush_rect_count = count;
  if (flush_callback) {
    flush_callback();
  }
  return 0;
}

int flush_fb_rect(int x, int y, int w, int h) {
  struct fb_rect r;
  r.x = x;
  r.y = y;
  r.w = w;
  r.h = h;
  return flush_fb_rects(&r, 1);
}

int get_cpuid(void) {
  return 0; // Host runs on "core 0" for tests
}

// Event queue for get_events
#define MAX_MOCK_EVENTS 256
static struct virtio_input_event mock_events[MAX_MOCK_EVENTS];
static int mock_events_head = 0;
static int mock_events_tail = 0;

void inject_mock_event(uint16_t type, uint16_t code, uint32_t value) {
  int next = (mock_events_head + 1) % MAX_MOCK_EVENTS;
  if (next != mock_events_tail) {
    mock_events[mock_events_head].type = type;
    mock_events[mock_events_head].code = code;
    mock_events[mock_events_head].value = value;
    mock_events_head = next;
  }
}

int get_events(void *buf, int max_events) {
  struct virtio_input_event *events = (struct virtio_input_event *)buf;
  int count = 0;
  while (mock_events_tail != mock_events_head && count < max_events) {
    events[count++] = mock_events[mock_events_tail];
    mock_events_tail = (mock_events_tail + 1) % MAX_MOCK_EVENTS;
  }
  return count;
}

int available(int fd) {
  int bytes_available = 0;
  if (ioctl(fd, FIONREAD, &bytes_available) == -1) {
    return -1;
  }
  return bytes_available;
}

/* --- Configurable directory listing ------------------------------------
 * The default listing below is a fixed 7-file set.  Cross-application host
 * tests that need a longer directory (scrolling) or directory entries
 * (Enter-on-dir) install an override here.  mock_read_dir_count < 0 means
 * "empty directory" (every index fails).
 * Attr/size resolution for overridden listings: the entry's attr is
 * mock_read_dir_attr OR mock_read_dir_attrs[index] (so a test can make a
 * single entry a directory by setting one slot to 0x10); the size is
 * mock_read_dir_size when non-zero, else mock_read_dir_sizes[index]. */
#define MOCK_READ_DIR_MAX 200
int mock_read_dir_count = 0;                     /* 0 = default 7 files */
char mock_read_dir_names[MOCK_READ_DIR_MAX][32];
uint8_t mock_read_dir_attr = 0;                  /* attr shared by all entries */
uint32_t mock_read_dir_size = 0;                 /* size shared by all entries */
uint8_t mock_read_dir_attrs[MOCK_READ_DIR_MAX];  /* per-entry attr bits      */
uint32_t mock_read_dir_sizes[MOCK_READ_DIR_MAX]; /* per-entry sizes          */

void mock_read_dir_reset(void) {
  mock_read_dir_count = 0;
  mock_read_dir_attr = 0;
  mock_read_dir_size = 0;
  for (int i = 0; i < MOCK_READ_DIR_MAX; i++) {
    mock_read_dir_names[i][0] = '\0';
    mock_read_dir_attrs[i] = 0;
    mock_read_dir_sizes[i] = 0;
  }
}

/* Read host current directory for mock read_dir.
 * Returns a few mock files so the file dialog has content to show. */
int read_dir(const char *path, int index, struct sys_dirent *ent) {
  (void)path;
  static const char *mock_files[] = {
    "EDITOR.BIN",
    "DESKTOP.BIN",
    "SH.BIN",
    "LS.BIN",
    "CAT.BIN",
    "TEST.TXT",
    "NOTES.TXT"
  };
  static const int num_mock = 7;
  if (mock_read_dir_count != 0) {
    if (mock_read_dir_count < 0) return -1;
    if (index < 0 || index >= mock_read_dir_count) return -1;
    memset(ent, 0, sizeof(*ent));
    snprintf(ent->name, sizeof(ent->name), "%s", mock_read_dir_names[index]);
    ent->attr = mock_read_dir_attr | mock_read_dir_attrs[index];
    ent->size = mock_read_dir_size ? mock_read_dir_size
                                   : mock_read_dir_sizes[index];
    return 0;
  }
  if (index < 0 || index >= num_mock) return -1;
  memset(ent, 0, sizeof(*ent));
  strcpy(ent->name, mock_files[index]);
  ent->size = 0;
  return 0;
}

int dump_screenshot(const char *filename) {
  if (!mock_fb) return -1;
  FILE *f = fopen(filename, "wb");
  if (!f) return -1;
  fprintf(f, "P6\n%d %d\n255\n", SCREEN_WIDTH, SCREEN_HEIGHT);
  for (int i = 0; i < SCREEN_WIDTH * SCREEN_HEIGHT; i++) {
    uint32_t color = mock_fb[i];
    uint8_t r = (color >> 16) & 0xFF;
    uint8_t g = (color >> 8) & 0xFF;
    uint8_t b = color & 0xFF;
    fwrite(&r, 1, 1, f);
    fwrite(&g, 1, 1, f);
    fwrite(&b, 1, 1, f);
  }
  fclose(f);
  return 0;
}

int validate_screenshot(const char *expected_filename) {
  if (!mock_fb) return -1;
  FILE *f = fopen(expected_filename, "rb");
  if (!f) {
    printf("[TEST] Expected screenshot '%s' not found. You may need to create it first.\n", expected_filename);
    return -1;
  }
  char header[16];
  if (fgets(header, sizeof(header), f) == NULL || strncmp(header, "P6", 2) != 0) {
    fclose(f); return -1;
  }
  // Skip comments
  int c = getc(f);
  while (c == '#') {
    while (getc(f) != '\n');
    c = getc(f);
  }
  ungetc(c, f);
  int w, h, maxval;
  if (fscanf(f, "%d %d\n%d\n", &w, &h, &maxval) != 3) {
    fclose(f); return -1;
  }
  if (w != SCREEN_WIDTH || h != SCREEN_HEIGHT) {
    fclose(f); return -1;
  }

  int mismatch = 0;
  for (int i = 0; i < SCREEN_WIDTH * SCREEN_HEIGHT; i++) {
    uint8_t rgb[3];
    if (fread(rgb, 1, 3, f) != 3) {
      printf("[TEST] Unexpected EOF in expected image.\n");
      mismatch = 1;
      break;
    }
    uint32_t color = mock_fb[i];
    uint8_t r = (color >> 16) & 0xFF;
    uint8_t g = (color >> 8) & 0xFF;
    uint8_t b = color & 0xFF;
    if (r != rgb[0] || g != rgb[1] || b != rgb[2]) {
      printf("[TEST] Pixel mismatch at (%d, %d). Expected (%d,%d,%d), Got (%d,%d,%d)\n",
             i % SCREEN_WIDTH, i / SCREEN_WIDTH, rgb[0], rgb[1], rgb[2], r, g, b);
      mismatch = 1;
      break;
    }
  }
  fclose(f);
  return mismatch ? -1 : 0;
}

void yield(void) {
  usleep(0);
}

int ho_connect(uint32_t ip, uint16_t port, int protocol) {
  (void)ip; (void)port; (void)protocol;
  return -1;
}

void ho_sleep(int ms) {
  usleep(ms * 1000);
}

void gui_add_menu(int idx, const char* name, const char* items) {
  char buf[128];
  int len = 0;
  buf[len++] = '\033';
  buf[len++] = ']';
  buf[len++] = 'M';
  buf[len++] = '0' + idx;
  buf[len++] = ';';

  int i = 0;
  while(name[i] && len < 126) buf[len++] = name[i++];
  buf[len++] = ';';

  i = 0;
  while(items[i] && len < 126) buf[len++] = items[i++];
  buf[len++] = '\a';

  write(1, buf, len);
}

/* ============================================================== */
/* Additional mocks for desktop app host tests                     */
/* ============================================================== */

void print_dec(long val) {
  printf("%ld", val);
}

/* --- Filesystem mocks -------------------------------------------------
 * Apps under HOST_TEST get inert filesystem calls so tests never touch
 * the real host filesystem. Tests can flip the *_result globals to
 * exercise failure paths. */
int mock_mkdir_result = 0;
int mock_unlink_result = 0;
int mock_rename_result = 0;

/* Call recorders: cross-app host tests assert what the app asked for. */
int  mock_mkdir_calls = 0;
char mock_mkdir_last[64] = "";
int  mock_unlink_calls = 0;
char mock_unlink_last[64] = "";
int  mock_rename_calls = 0;
char mock_rename_last_old[64] = "";
char mock_rename_last_new[64] = "";

int mkdir(const char *path, ...) {
  mock_mkdir_calls++;
  snprintf(mock_mkdir_last, sizeof(mock_mkdir_last), "%s", path);
  return mock_mkdir_result;
}

int unlink(const char *filename) {
  mock_unlink_calls++;
  snprintf(mock_unlink_last, sizeof(mock_unlink_last), "%s", filename);
  return mock_unlink_result;
}

int rename(const char *oldname, const char *newname) {
  mock_rename_calls++;
  snprintf(mock_rename_last_old, sizeof(mock_rename_last_old), "%s", oldname);
  snprintf(mock_rename_last_new, sizeof(mock_rename_last_new), "%s", newname);
  return mock_rename_result;
}

/* --- mount()/umount() mocks (NFS) ---
 * Inert by default; tests flip the result globals for failure paths and
 * read the recorder globals to assert what the app asked for. */
int mock_mount_result = 0;
int mock_umount_result = 0;
int mock_mount_calls = 0;
char mock_mount_last_src[64] = "";
char mock_mount_last_tgt[64] = "";
int mock_umount_calls = 0;
char mock_umount_last[64] = "";

int mount(const char *source, const char *target) {
  mock_mount_calls++;
  snprintf(mock_mount_last_src, sizeof(mock_mount_last_src), "%s", source);
  snprintf(mock_mount_last_tgt, sizeof(mock_mount_last_tgt), "%s", target);
  return mock_mount_result;
}

int umount(const char *target) {
  mock_umount_calls++;
  snprintf(mock_umount_last, sizeof(mock_umount_last), "%s", target);
  return mock_umount_result;
}

/* --- cwd mocks: a simple in-memory current directory --- */
static char mock_cwd[128] = "/home";

int chdir(const char *path) {
  snprintf(mock_cwd, sizeof(mock_cwd), "%s", path);
  return 0;
}

char *getcwd(char *buf, size_t size) {
  if (!buf) return mock_cwd;
  int need = snprintf(buf, size, "%s", mock_cwd);
  if (need < 0) return NULL;
  if ((size_t)need >= size) {
    errno = ERANGE;   /* mirror the kernel: SYS_GETCWD returns -ERANGE */
    return NULL;
  }
  return buf;
}

/* --- sysinfo mock ------------------------------------------------------
 * Canned values so GUI apps (clock, sysmon, files) compile and render on
 * the host. Tests should prefer passing data as function parameters when
 * they need specific values. */
#define MOCK_EPOCH 1789646400ULL   /* 2026-09-17 12:00:00 UTC (Thursday) */

/* --- sysinfo overrides -------------------------------------------------
 * Every command can be overridden so cross-app tests can inject specific
 * memory / CPU / time / process-list / filesystem values.  Disabled (0)
 * by default: the canned values below are used. */
int mock_sysinfo_mem_enabled = 0;
unsigned long long mock_sysinfo_mem_total = 0, mock_sysinfo_mem_free = 0;
int mock_sysinfo_cpu_enabled = 0;
unsigned long long mock_sysinfo_cpu_uptime = 0, mock_sysinfo_cpu_idle = 0;
int mock_sysinfo_num_cpus = 4;
int mock_sysinfo_uptime_enabled = 0;
int mock_sysinfo_uptime_ms = 0;
int mock_sysinfo_time_enabled = 0;
struct sys_time mock_sysinfo_time;
int mock_sysinfo_fs_enabled = 0;
unsigned long long mock_sysinfo_fs_total = 0, mock_sysinfo_fs_free = 0;
int mock_sysinfo_procs_enabled = 0;
struct sys_procinfo mock_sysinfo_procs[8];
int mock_sysinfo_proc_count = 0;
int mock_sysinfo_mounts_enabled = 0;
struct sys_mountinfo mock_sysinfo_mounts[8];
int mock_sysinfo_mount_count = 0;

int mock_sysstat_enabled = 0;
int mock_sysstat_result = 0;
struct sys_stat mock_sysstat_data;
static uint64_t mock_sysstat_seq = 0;

void mock_sysstat_override_reset(void) {
  mock_sysstat_enabled = 0;
  mock_sysstat_result = 0;
  memset(&mock_sysstat_data, 0, sizeof(mock_sysstat_data));
  mock_sysstat_seq = 0;
}

void mock_sysinfo_override_reset(void) {
  mock_sysinfo_mem_enabled = 0;
  mock_sysinfo_cpu_enabled = 0;
  mock_sysinfo_uptime_enabled = 0;
  mock_sysinfo_time_enabled = 0;
  mock_sysinfo_fs_enabled = 0;
  mock_sysinfo_procs_enabled = 0;
  mock_sysinfo_num_cpus = 4;
  mock_sysinfo_proc_count = 0;
  mock_sysinfo_mounts_enabled = 0;
  mock_sysinfo_mount_count = 0;
  mock_sysstat_override_reset();
}

int sysinfo(int cmd, void *buf, int size) {
  if (cmd == 1) {
    if (mock_sysinfo_uptime_enabled) return mock_sysinfo_uptime_ms;
    return 12345; /* uptime ms, returned by value like the kernel */
  }
  if (cmd == 2) {
    struct sys_meminfo *m = (struct sys_meminfo *)buf;
    if (size < (int)sizeof(*m)) return -1;
    if (mock_sysinfo_mem_enabled) {
      m->total_bytes = mock_sysinfo_mem_total;
      m->free_bytes = mock_sysinfo_mem_free;
      return 0;
    }
    m->total_bytes = 64ULL * 1024 * 1024;
    m->free_bytes = 40ULL * 1024 * 1024;
    return 0;
  }
  if (cmd == 3) {
    struct sys_procinfo *p = (struct sys_procinfo *)buf;
    int max = size / (int)sizeof(*p);
    if (mock_sysinfo_procs_enabled) {
      int n = mock_sysinfo_proc_count;
      if (n > 8) n = 8;
      if (n > max) n = max;
      if (n < 0) n = 0;
      for (int i = 0; i < n; i++) p[i] = mock_sysinfo_procs[i];
      return n;
    }
    if (max < 3) return 0;
    memset(p, 0, sizeof(p[0]) * 3);
    p[0].pid = 1; p[0].parent_pid = 0; p[0].state = 1;
    strcpy(p[0].name, "DESKTOP.BIN");
    p[1].pid = 2; p[1].parent_pid = 1; p[1].state = 0;
    strcpy(p[1].name, "EDITOR.BIN");
    p[2].pid = 3; p[2].parent_pid = 1; p[2].state = 0;
    strcpy(p[2].name, "SHELL");
    return 3;
  }
  if (cmd == 4) {
    struct sys_netinfo *n = (struct sys_netinfo *)buf;
    if (size < (int)sizeof(*n)) return -1;
    n->ip = 0x0A00020F; /* 10.0.2.15 */
    n->subnet_mask = 0xFFFFFF00;
    n->gateway = 0x0A000202;
    n->mac[0] = 0x52; n->mac[1] = 0x54; n->mac[2] = 0x00;
    n->mac[3] = 0x12; n->mac[4] = 0x34; n->mac[5] = 0x56;
    return 0;
  }
  if (cmd == 5) {
    struct sys_cpuinfo *c = (struct sys_cpuinfo *)buf;
    if (size < (int)sizeof(*c)) return -1;
    if (mock_sysinfo_cpu_enabled) {
      c->uptime_ms = mock_sysinfo_cpu_uptime;
      c->total_idle_ms = mock_sysinfo_cpu_idle;
      c->num_cpus = mock_sysinfo_num_cpus;
      return 0;
    }
    c->uptime_ms = 12345;
    c->total_idle_ms = 4000;
    c->num_cpus = 4;
    return 0;
  }
  if (cmd == 6) {
    struct sys_time *t = (struct sys_time *)buf;
    if (size < (int)sizeof(*t)) return -1;
    if (mock_sysinfo_time_enabled) {
      *t = mock_sysinfo_time;
      return 0;
    }
    t->epoch = MOCK_EPOCH;
    t->year = 2026; t->month = 9; t->day = 17;
    t->hour = 12; t->minute = 0; t->second = 0;
    t->weekday = 4; /* Thursday */
    return 0;
  }
  if (cmd == 7) {
    struct sys_fsinfo *f = (struct sys_fsinfo *)buf;
    if (size < (int)sizeof(*f)) return -1;
    if (mock_sysinfo_fs_enabled) {
      f->total_bytes = mock_sysinfo_fs_total;
      f->free_bytes = mock_sysinfo_fs_free;
      return 0;
    }
    f->total_bytes = 64ULL * 1024 * 1024;
    f->free_bytes = 40ULL * 1024 * 1024;
    return 0;
  }
  if (cmd == 8) {
    /* Mount table snapshot: empty unless a test installs one. */
    struct sys_mountinfo *m = (struct sys_mountinfo *)buf;
    int max = size / (int)sizeof(*m);
    int n = 0;
    if (!mock_sysinfo_mounts_enabled) return 0;
    n = mock_sysinfo_mount_count;
    if (n > 8) n = 8;
    if (n > max) n = max;
    if (n < 0) n = 0;
    for (int i = 0; i < n; i++) m[i] = mock_sysinfo_mounts[i];
    return n;
  }
  return -1;
}

int sysstat(struct sys_stat *out, size_t size) {
  if (!out || size < sizeof(*out)) {
    errno = EINVAL;
    return -1;
  }
  if (mock_sysstat_enabled) {
    if (mock_sysstat_result < 0) {
      errno = -mock_sysstat_result;
      return -1;
    }
    *out = mock_sysstat_data;
    return 0;
  }
  memset(out, 0, sizeof(*out));
  mock_sysstat_seq++;
  out->version = SYSSTAT_VERSION;
  out->num_cpus = 4;
  out->cpu_window_valid = 1;
  out->cpu_pct_x10[0] = 350;
  out->cpu_pct_x10[1] = 200;
  out->cpu_pct_x10[2] = 150;
  out->cpu_pct_x10[3] = 100;
  out->total_cpu_pct_x10 = 800;
  out->uptime_ms = 12345;
  out->sample_seq = mock_sysstat_seq;
  out->mem_total_bytes = 256ULL * 1024 * 1024;
  out->mem_used_bytes = 96ULL * 1024 * 1024;
  out->mem_free_bytes = 160ULL * 1024 * 1024;
  out->mem_proc_bytes = 14ULL * 1024 * 1024;      /* 8 + 4 + 2 MiB procs */
  out->mem_blk_cache_bytes = 6ULL * 1024 * 1024;  /* block cache within cached */
  out->mem_cached_kib = 8192u;                    /* 8 MiB blk + page cache */
  out->proc_count = 3;
  out->total_proc_count = 3;
  out->thread_total_count = 3;

  out->procs[0].pid = 1;
  out->procs[0].parent_pid = -1;
  out->procs[0].state = 3;
  out->procs[0].flags = SYSSTAT_PF_PROTECTED;
  out->procs[0].thread_count = 1;
  out->procs[0].cpu_pct_x10 = 250;
  out->procs[0].cpu_time_us = 3000000ULL;
  out->procs[0].mem_bytes = 8ULL * 1024 * 1024;
  out->procs[0].mem_vsize_bytes = 16ULL * 1024 * 1024;
  snprintf(out->procs[0].name, sizeof(out->procs[0].name), "DESKTOP.BIN");
  snprintf(out->procs[0].exe_path, sizeof(out->procs[0].exe_path),
           "/DESKTOP.BIN");

  out->procs[1].pid = 2;
  out->procs[1].parent_pid = 1;
  out->procs[1].state = 2;
  out->procs[1].flags = 0;
  out->procs[1].thread_count = 1;
  out->procs[1].cpu_pct_x10 = 400;
  out->procs[1].cpu_time_us = 1800000ULL;
  out->procs[1].mem_bytes = 4ULL * 1024 * 1024;
  out->procs[1].mem_vsize_bytes = 12ULL * 1024 * 1024;
  snprintf(out->procs[1].name, sizeof(out->procs[1].name), "EDITOR.BIN");
  snprintf(out->procs[1].exe_path, sizeof(out->procs[1].exe_path),
           "/EDITOR.BIN");

  out->procs[2].pid = 3;
  out->procs[2].parent_pid = 1;
  out->procs[2].state = 5;
  out->procs[2].flags = 0;
  out->procs[2].thread_count = 1;
  out->procs[2].cpu_pct_x10 = 150;
  out->procs[2].cpu_time_us = 450000ULL;
  out->procs[2].mem_bytes = 2ULL * 1024 * 1024;
  out->procs[2].mem_vsize_bytes = 10ULL * 1024 * 1024;
  snprintf(out->procs[2].name, sizeof(out->procs[2].name), "SH.BIN");
  snprintf(out->procs[2].exe_path, sizeof(out->procs[2].exe_path), "/SH.BIN");
  return 0;
}

/* GB-173: the host window-protocol tests link wmcore.c without libc.c, so the weak
   evdev_push() defined there is absent and the link fails at
   src/user/wmcore.c. The host build has no kernel to push into, so a
   no-op stub is the honest definition here. */
int evdev_push(int code, int value) {
  (void)code;
  (void)value;
  return -1;
}
