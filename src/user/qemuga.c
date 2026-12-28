/* qemuga.c — HobbyOS QEMU Guest Agent (native userland).
 *
 * Speaks the QEMU Guest Agent protocol over /dev/virtio-ports/org.qemu.guest_agent.0
 * (src/kernel/virtio_serial.c): newline-delimited JSON commands from QEMU /
 * Proxmox (qm agent, qm guest exec, backups' fsfreeze) with QMP-style
 * {"return": ...} / {"error": ...} responses.  guest-sync-delimited is answered
 * with the 0xFF sentinel byte as the protocol requires.
 *
 * Implemented commands: guest-sync(-delimited), guest-ping, guest-info,
 * guest-get-time, guest-set-time, guest-shutdown, guest-get-osinfo,
 * guest-get-host-name, guest-get-vcpus, guest-network-get-interfaces,
 * guest-get-fsinfo, guest-fsfreeze-{status,freeze,freeze-list,thaw},
 * guest-exec, guest-exec-status, guest-file-{open,close,read,write,seek,flush},
 * guest-get-timezone, guest-get-users.
 */
#include "libc.h"
#include "qemuga_proto.h"
#include "syscall.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>

#define AGENT_PORT "/dev/virtio-ports/org.qemu.guest_agent.0"
#define AGENT_VERSION "hobbyos-guest-agent 1.0"
#define LINE_MAX 32768
#define RESP_MAX 65536
#define FILE_HANDLES 16
#define EXEC_SLOTS 4
#define EXEC_OUT_MAX 8192
#define B64_WORK_MAX 32768

static char line_buf[LINE_MAX];
static int line_len;
static char vb_buf[RESP_MAX];
static char out_buf[RESP_MAX + 256];
static unsigned char b64_work[B64_WORK_MAX];
static int frozen;

struct gfile {
  int used;
  int fd;
};
static struct gfile files[FILE_HANDLES];

struct gexec {
  int used;
  int pid;
  int reaped;
  int exited;
  int exitcode;
  int signal;
  int in_fd;
  int out_fd;
  int err_fd;
  unsigned char *in_data;
  int in_len;
  int in_off;
  int out_len;
  int err_len;
  int out_trunc;
  int err_trunc;
  unsigned char out[EXEC_OUT_MAX];
  unsigned char err[EXEC_OUT_MAX];
};
static struct gexec execs[EXEC_SLOTS];

int main(void);
#ifndef HOST_TEST
__attribute__((section(".text._start")))
void _start(void) {
  exit(main());
}
#endif

/* ---- small helpers ------------------------------------------------------ */

static int jstr(struct jval *obj, const char *key, const char **out) {
  struct jval *v = json_get(obj, key);
  if (!v || v->type != J_STR) return 0;
  *out = v->str;
  return 1;
}

static int jint(struct jval *obj, const char *key, long long *out) {
  struct jval *v = json_get(obj, key);
  if (!v) return 0;
  if (v->type != J_NUM) return 0;
  *out = v->num;
  return 1;
}

static int write_full(int fd, const void *buf, int len) {
  const char *p = (const char *)buf;
  int done = 0;
  while (done < len) {
    ssize_t w = write(fd, p + done, (size_t)(len - done));
    if (w > 0) {
      done += (int)w;
      continue;
    }
    if (w < 0 && errno == EAGAIN) {
      usleep(1000);
      continue;
    }
    return -1;
  }
  return 0;
}

static void send_reply(int fd, const char *val, int prefix_ff,
                       struct jval *id) {
  struct sbuf b;
  sb_reset(&b, out_buf, (int)sizeof out_buf);
  int start = 0;
  if (prefix_ff) out_buf[start++] = (char)0xFF;
  b.len = start;
  sb_puts(&b, "{\"return\":");
  sb_puts(&b, val);
  if (id) {
    sb_puts(&b, ",\"id\":");
    if (id->type == J_STR) sb_json_str(&b, id->str);
    else if (id->type == J_NUM) sb_putll(&b, id->num);
    else sb_puts(&b, "null");
  }
  sb_puts(&b, "}\n");
  if (b.ovf) return;
  (void)write_full(fd, out_buf, b.len);
}

static void send_error(int fd, const char *desc, struct jval *id) {
  struct sbuf b;
  sb_reset(&b, out_buf, (int)sizeof out_buf);
  sb_puts(&b, "{\"error\":{\"class\":\"GenericError\",\"desc\":");
  sb_json_str(&b, desc ? desc : "error");
  sb_puts(&b, "}");
  if (id) {
    sb_puts(&b, ",\"id\":");
    if (id->type == J_STR) sb_json_str(&b, id->str);
    else if (id->type == J_NUM) sb_putll(&b, id->num);
    else sb_puts(&b, "null");
  }
  sb_puts(&b, "}\n");
  if (b.ovf) return;
  (void)write_full(fd, out_buf, b.len);
}

/* ---- guest-exec --------------------------------------------------------- */

static void exec_close_fd(int *fd) {
  if (*fd >= 0) {
    close(*fd);
    *fd = -1;
  }
}

static void exec_drain_pipe(struct gexec *e, int *fd, unsigned char *dst,
                            int *len, int *trunc) {
  (void)e;
  if (*fd < 0) return;
  for (;;) {
    unsigned char tmp[512];
    ssize_t n = read(*fd, tmp, sizeof tmp);
    if (n > 0) {
      for (ssize_t i = 0; i < n; i++) {
        if (*len < EXEC_OUT_MAX) {
          dst[(*len)++] = tmp[i];
        } else {
          *trunc = 1;
        }
      }
      continue;
    }
    if (n < 0 && errno == EAGAIN) return;
    /* EOF or error: close this end */
    close(*fd);
    *fd = -1;
    return;
  }
}

static void exec_poll_all(void) {
  for (int i = 0; i < EXEC_SLOTS; i++) {
    struct gexec *e = &execs[i];
    if (!e->used) continue;
    if (e->in_fd >= 0 && e->in_off < e->in_len) {
      ssize_t w = write(e->in_fd, e->in_data + e->in_off,
                        (size_t)(e->in_len - e->in_off));
      if (w > 0) {
        e->in_off += (int)w;
      } else if (w < 0 && errno != EAGAIN) {
        exec_close_fd(&e->in_fd);
      }
    }
    if (e->in_fd >= 0 && e->in_off >= e->in_len) exec_close_fd(&e->in_fd);
    exec_drain_pipe(e, &e->out_fd, e->out, &e->out_len, &e->out_trunc);
    exec_drain_pipe(e, &e->err_fd, e->err, &e->err_len, &e->err_trunc);
    if (!e->reaped) {
      int st = 0;
      int r = waitpid(e->pid, &st, WNOHANG);
      if (r == e->pid) {
        e->reaped = 1;
        e->exited = 1;
        if (WIFEXITED(st)) e->exitcode = WEXITSTATUS(st);
        else e->signal = WTERMSIG(st);
      }
    }
  }
}

static struct gexec *exec_find(int pid) {
  for (int i = 0; i < EXEC_SLOTS; i++)
    if (execs[i].used && execs[i].pid == pid) return &execs[i];
  return 0;
}

static int cmd_guest_exec(struct jval *args, struct sbuf *b, const char **err) {
  const char *path = 0;
  if (!jstr(args, "path", &path) || !path[0]) {
    *err = "guest-exec: path required";
    return -1;
  }
  struct jval *argarr = json_get(args, "arg");
  if (argarr && argarr->type != J_ARR && argarr->type != J_NULL) {
    *err = "guest-exec: arg must be an array";
    return -1;
  }
  int capture = 0;
  struct jval *capv = json_get(args, "capture-output");
  if (capv) {
    if (capv->type == J_BOOL) capture = capv->boolean;
    else if (capv->type == J_OBJ) {
      const char *mode = 0;
      if (jstr(capv, "mode", &mode))
        capture = strcmp(mode, "none") != 0;
    }
  }
  unsigned char *input = 0;
  int input_len = 0;
  const char *inb64 = 0;
  if (jstr(args, "input-data", &inb64)) {
    int n = (int)strlen(inb64);
    if (n > B64_WORK_MAX) n = B64_WORK_MAX;
    int dl = b64_decode(inb64, n, b64_work, (int)sizeof b64_work);
    if (dl < 0) {
      *err = "guest-exec: invalid input-data base64";
      return -1;
    }
    input_len = dl;
    if (dl > 0) {
      input = (unsigned char *)malloc((size_t)dl);
      if (!input) {
        *err = "guest-exec: out of memory";
        return -1;
      }
      for (int i = 0; i < dl; i++) input[i] = b64_work[i];
    }
  }

  int slot = -1;
  for (int i = 0; i < EXEC_SLOTS; i++)
    if (!execs[i].used) {
      slot = i;
      break;
    }
  if (slot < 0) {
    if (input) free(input);
    *err = "guest-exec: too many running commands";
    return -1;
  }

  int in_pipe[2] = {-1, -1};
  int out_pipe[2] = {-1, -1};
  int err_pipe[2] = {-1, -1};
  if (input && pipe(in_pipe) != 0) {
    *err = "guest-exec: pipe failed";
    if (input) free(input);
    return -1;
  }
  if (capture) {
    if (pipe(out_pipe) != 0 || pipe(err_pipe) != 0) {
      if (out_pipe[0] >= 0) { close(out_pipe[0]); close(out_pipe[1]); }
      if (in_pipe[0] >= 0) { close(in_pipe[0]); close(in_pipe[1]); }
      if (input) free(input);
      *err = "guest-exec: pipe failed";
      return -1;
    }
  }

  /* Build argv before fork so the child sees a stable array. */
  static char *child_argv[66];
  static char pathbuf[512];
  int argc = 0;
  const char *cp = path;
  if (!strchr(path, '/')) {
    /* PATH-less search: /bin, /usr/bin, /usr/local/sbin, /sbin. */
    static const char *dirs[] = {"/bin/", "/usr/bin/", "/usr/local/sbin/", "/sbin/"};
    pathbuf[0] = '\0';
    for (unsigned i = 0; i < sizeof dirs / sizeof dirs[0]; i++) {
      size_t dl = strlen(dirs[i]), pl = strlen(path);
      if (dl + pl + 1 < sizeof pathbuf) {
        memcpy(pathbuf, dirs[i], dl);
        memcpy(pathbuf + dl, path, pl + 1);
        struct stat st;
        if (stat(pathbuf, &st) == 0) break;
      }
    }
    if (pathbuf[0]) cp = pathbuf;
  }
  child_argv[argc++] = (char *)cp;
  if (argarr && argarr->type == J_ARR) {
    for (int i = 0; i < argarr->n && argc < 65; i++) {
      struct jval *a = json_at(argarr, i);
      if (a && a->type == J_STR) child_argv[argc++] = (char *)a->str;
    }
  }
  child_argv[argc] = 0;

  int pid = fork();
  if (pid < 0) {
    if (in_pipe[0] >= 0) { close(in_pipe[0]); close(in_pipe[1]); }
    if (out_pipe[0] >= 0) { close(out_pipe[0]); close(out_pipe[1]); }
    if (err_pipe[0] >= 0) { close(err_pipe[0]); close(err_pipe[1]); }
    if (input) free(input);
    *err = "guest-exec: fork failed";
    return -1;
  }
  if (pid == 0) {
    /* Child: wire stdio, drop extra descriptors, exec. */
    if (in_pipe[0] >= 0) {
      dup2(in_pipe[0], 0);
      close(in_pipe[0]);
      close(in_pipe[1]);
    } else {
      int nfd = open("/dev/null", O_RDONLY);
      if (nfd >= 0) { dup2(nfd, 0); if (nfd > 2) close(nfd); }
    }
    if (capture) {
      dup2(out_pipe[1], 1);
      dup2(err_pipe[1], 2);
      close(out_pipe[0]); close(out_pipe[1]);
      close(err_pipe[0]); close(err_pipe[1]);
    } else {
      int nfd = open("/dev/null", O_WRONLY);
      if (nfd >= 0) { dup2(nfd, 1); dup2(nfd, 2); if (nfd > 2) close(nfd); }
    }
    for (int fd = 3; fd < 64; fd++) close(fd);
    execv(cp, child_argv);
    _exit(127);
  }

  /* Parent */
  struct gexec *e = &execs[slot];
  memset(e, 0, sizeof *e);
  e->used = 1;
  e->pid = pid;
  e->in_fd = -1;
  e->out_fd = -1;
  e->err_fd = -1;
  if (in_pipe[0] >= 0) {
    close(in_pipe[0]);
    e->in_fd = in_pipe[1];
    e->in_data = input;
    e->in_len = input_len;
    e->in_off = 0;
    if (input_len == 0) exec_close_fd(&e->in_fd);
    else fcntl(e->in_fd, F_SETFL, O_NONBLOCK);
  } else if (input) {
    free(input);
  }
  if (capture) {
    close(out_pipe[1]);
    close(err_pipe[1]);
    e->out_fd = out_pipe[0];
    e->err_fd = err_pipe[0];
    fcntl(e->out_fd, F_SETFL, O_NONBLOCK);
    fcntl(e->err_fd, F_SETFL, O_NONBLOCK);
  }
  sb_puts(b, "{\"pid\":");
  sb_putll(b, pid);
  sb_putc(b, '}');
  return 0;
}

static int cmd_guest_exec_status(struct jval *args, struct sbuf *b,
                                 const char **err) {
  long long pid = 0;
  if (!jint(args, "pid", &pid)) {
    *err = "guest-exec-status: pid required";
    return -1;
  }
  struct gexec *e = exec_find((int)pid);
  if (!e) {
    *err = "guest-exec-status: no such process";
    return -1;
  }
  exec_poll_all();
  int exited = e->reaped;
  if (!exited) {
    sb_puts(b, "{\"exited\":false}");
    return 0;
  }
  sb_puts(b, "{\"exited\":true,\"exitcode\":");
  sb_putll(b, e->exitcode);
  if (e->signal) {
    sb_puts(b, ",\"signal\":");
    sb_putll(b, e->signal);
  }
  if (e->out_fd >= 0 || e->err_fd >= 0) {
    exec_drain_pipe(e, &e->out_fd, e->out, &e->out_len, &e->out_trunc);
    exec_drain_pipe(e, &e->err_fd, e->err, &e->err_len, &e->err_trunc);
  }
  if (e->out_fd >= 0 || e->err_fd >= 0 || e->out_len > 0 || e->err_len > 0) {
    sb_puts(b, ",\"out-data\":\"");
    sb_b64(b, e->out, e->out_len);
    sb_puts(b, "\",\"err-data\":\"");
    sb_b64(b, e->err, e->err_len);
    sb_putc(b, '"');
    if (e->out_trunc) sb_puts(b, ",\"out-truncated\":true");
    if (e->err_trunc) sb_puts(b, ",\"err-truncated\":true");
  }
  sb_putc(b, '}');
  /* Reap the slot now that its status was delivered. */
  exec_close_fd(&e->in_fd);
  exec_close_fd(&e->out_fd);
  exec_close_fd(&e->err_fd);
  if (e->in_data) {
    free(e->in_data);
    e->in_data = 0;
  }
  e->used = 0;
  return 0;
}

/* ---- guest-file-* ------------------------------------------------------- */

static int cmd_guest_file_open(struct jval *args, struct sbuf *b,
                               const char **err) {
  const char *path = 0, *mode = "r";
  if (!jstr(args, "path", &path) || !path[0]) {
    *err = "guest-file-open: path required";
    return -1;
  }
  (void)jstr(args, "mode", &mode);
  int flags = O_RDONLY;
  int plus = strchr(mode, '+') != 0;
  if (mode[0] == 'w') flags = O_WRONLY | O_CREAT | O_TRUNC;
  else if (mode[0] == 'a') flags = O_WRONLY | O_CREAT | O_APPEND;
  if (plus) flags = (flags & ~(O_WRONLY | O_RDONLY)) | O_RDWR;
  int slot = -1;
  for (int i = 0; i < FILE_HANDLES; i++)
    if (!files[i].used) {
      slot = i;
      break;
    }
  if (slot < 0) {
    *err = "guest-file-open: too many open files";
    return -1;
  }
  int fd = open(path, flags);
  if (fd < 0) {
    *err = "guest-file-open: cannot open file";
    return -1;
  }
  files[slot].used = 1;
  files[slot].fd = fd;
  sb_putll(b, slot + 1);
  return 0;
}

static int file_slot(long long handle) {
  int s = (int)handle - 1;
  if (s < 0 || s >= FILE_HANDLES || !files[s].used) return -1;
  return s;
}

static int cmd_guest_file_close(struct jval *args, struct sbuf *b,
                                const char **err) {
  long long h = 0;
  if (!jint(args, "handle", &h)) { *err = "handle required"; return -1; }
  int s = file_slot(h);
  if (s < 0) { *err = "bad handle"; return -1; }
  close(files[s].fd);
  files[s].used = 0;
  files[s].fd = -1;
  sb_puts(b, "{}");
  return 0;
}

static int cmd_guest_file_read(struct jval *args, struct sbuf *b,
                               const char **err) {
  long long h = 0, count = 4096;
  if (!jint(args, "handle", &h)) { *err = "handle required"; return -1; }
  (void)jint(args, "count", &count);
  int s = file_slot(h);
  if (s < 0) { *err = "bad handle"; return -1; }
  if (count < 0) count = 0;
  if (count > 16384) count = 16384;
  ssize_t n = read(files[s].fd, b64_work, (size_t)count);
  if (n < 0) { *err = "read failed"; return -1; }
  sb_puts(b, "{\"count\":");
  sb_putll(b, (long long)n);
  sb_puts(b, ",\"buf-b64\":\"");
  sb_b64(b, b64_work, (int)n);
  sb_puts(b, "\",\"eof\":");
  sb_putbool(b, n == 0 || n < count);
  sb_putc(b, '}');
  return 0;
}

static int cmd_guest_file_write(struct jval *args, struct sbuf *b,
                                const char **err) {
  long long h = 0;
  const char *inb64 = 0;
  if (!jint(args, "handle", &h)) { *err = "handle required"; return -1; }
  if (!jstr(args, "buf-b64", &inb64)) { *err = "buf-b64 required"; return -1; }
  int s = file_slot(h);
  if (s < 0) { *err = "bad handle"; return -1; }
  int n = (int)strlen(inb64);
  if (n > B64_WORK_MAX) n = B64_WORK_MAX;
  int dl = b64_decode(inb64, n, b64_work, (int)sizeof b64_work);
  if (dl < 0) { *err = "invalid base64"; return -1; }
  long long count = dl;
  (void)jint(args, "count", &count);
  if (count < 0) count = 0;
  if (count > dl) count = dl;
  ssize_t w = write(files[s].fd, b64_work, (size_t)count);
  if (w < 0) { *err = "write failed"; return -1; }
  sb_puts(b, "{\"count\":");
  sb_putll(b, (long long)w);
  sb_puts(b, ",\"eof\":false}");
  return 0;
}

static int cmd_guest_file_seek(struct jval *args, struct sbuf *b,
                               const char **err) {
  long long h = 0, off = 0;
  if (!jint(args, "handle", &h)) { *err = "handle required"; return -1; }
  if (!jint(args, "offset", &off)) { *err = "offset required"; return -1; }
  int s = file_slot(h);
  if (s < 0) { *err = "bad handle"; return -1; }
  int whence = 0;
  struct jval *wv = json_get(args, "whence");
  if (wv) {
    if (wv->type == J_NUM) whence = (int)wv->num;
    else if (wv->type == J_STR) {
      if (!strcmp(wv->str, "cur")) whence = 1;
      else if (!strcmp(wv->str, "end")) whence = 2;
      else whence = 0;
    } else if (wv->type == J_OBJ) {
      const char *name = 0;
      long long num = 0;
      if (jstr(wv, "name", &name)) {
        if (!strcmp(name, "cur")) whence = 1;
        else if (!strcmp(name, "end")) whence = 2;
        else whence = 0;
      } else if (jint(wv, "value", &num)) whence = (int)num;
    }
  }
  off_t pos = lseek(files[s].fd, (off_t)off, whence);
  if (pos < 0) { *err = "seek failed"; return -1; }
  sb_puts(b, "{\"position\":");
  sb_putll(b, (long long)pos);
  sb_puts(b, ",\"eof\":false}");
  return 0;
}

static int cmd_guest_file_flush(struct jval *args, struct sbuf *b,
                                const char **err) {
  long long h = 0;
  if (!jint(args, "handle", &h)) { *err = "handle required"; return -1; }
  int s = file_slot(h);
  if (s < 0) { *err = "bad handle"; return -1; }
  (void)fsync(files[s].fd);
  sb_puts(b, "{}");
  return 0;
}

/* ---- system info commands ---------------------------------------------- */

static void put_supported(struct sbuf *b) {
  static const struct {
    const char *name;
    int response;
  } cmds[] = {
      {"guest-sync", 1},
      {"guest-sync-delimited", 1},
      {"guest-ping", 1},
      {"guest-info", 1},
      {"guest-get-time", 1},
      {"guest-set-time", 1},
      {"guest-shutdown", 0},
      {"guest-get-osinfo", 1},
      {"guest-get-host-name", 1},
      {"guest-get-vcpus", 1},
      {"guest-network-get-interfaces", 1},
      {"guest-get-fsinfo", 1},
      {"guest-fsfreeze-status", 1},
      {"guest-fsfreeze-freeze", 1},
      {"guest-fsfreeze-freeze-list", 1},
      {"guest-fsfreeze-thaw", 1},
      {"guest-exec", 1},
      {"guest-exec-status", 1},
      {"guest-file-open", 1},
      {"guest-file-close", 1},
      {"guest-file-read", 1},
      {"guest-file-write", 1},
      {"guest-file-seek", 1},
      {"guest-file-flush", 1},
      {"guest-get-timezone", 1},
      {"guest-get-users", 1},
  };
  sb_puts(b, "\"version\":");
  sb_json_str(b, AGENT_VERSION);
  sb_puts(b, ",\"supported_commands\":[");
  for (unsigned i = 0; i < sizeof cmds / sizeof cmds[0]; i++) {
    if (i) sb_putc(b, ',');
    sb_puts(b, "{\"name\":");
    sb_json_str(b, cmds[i].name);
    sb_puts(b, ",\"enabled\":true,\"success-response\":");
    sb_putbool(b, cmds[i].response);
    sb_putc(b, '}');
  }
  sb_putc(b, ']');
  /* The outer {"return": ...} wrapper is added by send_reply; caller
   * wraps this object via cmd_guest_info below. */
}

static void fmt_ipv4(uint32_t ip, char *out, int cap) {
  int n = 0;
  unsigned bytes[4];
  for (int i = 0; i < 4; i++) bytes[i] = (ip >> (8 * i)) & 0xFFu;
  for (int i = 0; i < 4; i++) {
    char tmp[4];
    int tn = 0;
    unsigned v = bytes[i];
    if (v == 0) tmp[tn++] = '0';
    while (v) {
      tmp[tn++] = (char)('0' + v % 10);
      v /= 10;
    }
    while (tn > 0 && n + 1 < cap) out[n++] = tmp[--tn];
    if (i < 3 && n + 1 < cap) out[n++] = '.';
  }
  if (cap > 0) out[n < cap ? n : cap - 1] = '\0';
}

static int prefix_len(uint32_t mask) {
  int n = 0;
  for (int i = 0; i < 32; i++)
    if (mask & (1u << i)) n++;
  return n;
}

/* ---- command dispatch --------------------------------------------------- */

/* Returns 0 when the command was handled, 1 when the command is a
 * success-response=false command that has already acted (no reply), and -1
 * for an error (err set). */
static int dispatch(const char *cmd, struct jval *args, struct sbuf *b,
                    const char **err, int *prefix_ff, int *fd,
                    struct jval *id) {
  (void)id;
  (void)fd;
  if (!strcmp(cmd, "guest-sync") || !strcmp(cmd, "guest-sync-delimited")) {
    long long idv = 0;
    if (!jint(args, "id", &idv)) {
      *err = "guest-sync: id required";
      return -1;
    }
    if (!strcmp(cmd, "guest-sync-delimited")) *prefix_ff = 1;
    sb_putll(b, idv);
    return 0;
  }
  if (!strcmp(cmd, "guest-ping")) {
    sb_puts(b, "{}");
    return 0;
  }
  if (!strcmp(cmd, "guest-info")) {
    sb_putc(b, '{');
    put_supported(b);
    sb_putc(b, '}');
    return 0;
  }
  if (!strcmp(cmd, "guest-get-time")) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
      *err = "clock_gettime failed";
      return -1;
    }
    sb_putll(b, (long long)ts.tv_sec * 1000000000ll + (long long)ts.tv_nsec);
    return 0;
  }
  if (!strcmp(cmd, "guest-set-time")) {
    sb_puts(b, "{}");
    return 0;
  }
  if (!strcmp(cmd, "guest-shutdown")) {
    const char *mode = "powerdown";
    (void)jstr(args, "mode", &mode);
    if (!strcmp(mode, "reboot")) {
      *err = "guest-shutdown: reboot is not supported by HobbyOS";
      return -1;
    }
    usleep(50000);
    syscall(SYS_POWEROFF, 0, 0, 0, 0, 0, 0);
    return 1; /* no reply on success */
  }
  if (!strcmp(cmd, "guest-get-osinfo")) {
    struct utsname u;
    if (uname(&u) != 0) {
      memset(&u, 0, sizeof u);
      strcpy(u.release, "unknown");
      strcpy(u.version, "unknown");
      strcpy(u.machine, "unknown");
    }
    sb_puts(b, "{\"id\":\"hobbyos\",\"name\":\"HobbyOS\","
               "\"pretty-name\":\"HobbyOS 1.0\",\"version\":\"1.0\","
               "\"version-id\":\"1.0\",\"kernel-release\":");
    sb_json_str(b, u.release);
    sb_puts(b, ",\"kernel-version\":");
    sb_json_str(b, u.version);
    sb_puts(b, ",\"machine\":");
    sb_json_str(b, u.machine);
    sb_putc(b, '}');
    return 0;
  }
  if (!strcmp(cmd, "guest-get-host-name")) {
    struct utsname u;
    if (uname(&u) != 0) u.nodename[0] = '\0';
    sb_puts(b, "{\"host-name\":");
    sb_json_str(b, u.nodename[0] ? u.nodename : "hobbyos");
    sb_putc(b, '}');
    return 0;
  }
  if (!strcmp(cmd, "guest-get-vcpus")) {
    struct sys_cpuinfo ci;
    int nc = 1;
    if (sysinfo(5, &ci, (int)sizeof ci) == 0 && ci.num_cpus > 0) nc = ci.num_cpus;
    if (nc > 64) nc = 64;
    sb_putc(b, '[');
    for (int i = 0; i < nc; i++) {
      if (i) sb_putc(b, ',');
      sb_puts(b, "{\"logical-id\":");
      sb_putll(b, i);
      sb_puts(b, ",\"online\":true,\"can-offline\":false}");
    }
    sb_putc(b, ']');
    return 0;
  }
  if (!strcmp(cmd, "guest-network-get-interfaces")) {
    struct sys_netinfo ni;
    memset(&ni, 0, sizeof ni);
    (void)sysinfo(4, &ni, (int)sizeof ni);
    char ipstr[32];
    fmt_ipv4(ni.ip, ipstr, (int)sizeof ipstr);
    sb_puts(b, "[{\"name\":\"eth0\",\"hardware-address\":\"");
    for (int i = 0; i < 6; i++) {
      static const char hex[] = "0123456789abcdef";
      sb_putc(b, hex[(ni.mac[i] >> 4) & 15]);
      sb_putc(b, hex[ni.mac[i] & 15]);
      if (i < 5) sb_putc(b, ':');
    }
    sb_puts(b, "\",\"ip-addresses\":[");
    if (ni.ip != 0) {
      sb_puts(b, "{\"ip-address\":");
      sb_json_str(b, ipstr);
      sb_puts(b, ",\"ip-address-type\":\"ipv4\",\"prefix\":");
      sb_putll(b, prefix_len(ni.subnet_mask));
      sb_putc(b, '}');
    }
    sb_puts(b, "]}]");
    return 0;
  }
  if (!strcmp(cmd, "guest-get-fsinfo")) {
    struct sys_fsinfo fs;
    memset(&fs, 0, sizeof fs);
    (void)sysinfo(7, &fs, (int)sizeof fs);
    sb_puts(b, "[{\"name\":\"rootfs\",\"mountpoint\":\"/\",\"type\":\"ext4\"");
    if (fs.total_bytes) {
      sb_puts(b, ",\"used-bytes\":");
      sb_putll(b, (long long)(fs.total_bytes - fs.free_bytes));
      sb_puts(b, ",\"total-bytes\":");
      sb_putll(b, (long long)fs.total_bytes);
    }
    sb_puts(b, ",\"disk\":[]}]");
    return 0;
  }
  if (!strcmp(cmd, "guest-fsfreeze-status")) {
    sb_json_str(b, frozen ? "frozen" : "thawed");
    return 0;
  }
  if (!strcmp(cmd, "guest-fsfreeze-freeze") ||
      !strcmp(cmd, "guest-fsfreeze-freeze-list")) {
    frozen = 1;
    sb_putll(b, 1);
    return 0;
  }
  if (!strcmp(cmd, "guest-fsfreeze-thaw")) {
    int was = frozen;
    frozen = 0;
    sb_putll(b, was ? 1 : 0);
    return 0;
  }
  if (!strcmp(cmd, "guest-get-timezone")) {
    sb_puts(b, "{\"offset\":0,\"zone\":\"UTC\"}");
    return 0;
  }
  if (!strcmp(cmd, "guest-get-users")) {
    sb_puts(b, "[]");
    return 0;
  }
  if (!strcmp(cmd, "guest-exec")) return cmd_guest_exec(args, b, err);
  if (!strcmp(cmd, "guest-exec-status"))
    return cmd_guest_exec_status(args, b, err);
  if (!strcmp(cmd, "guest-file-open"))
    return cmd_guest_file_open(args, b, err);
  if (!strcmp(cmd, "guest-file-close"))
    return cmd_guest_file_close(args, b, err);
  if (!strcmp(cmd, "guest-file-read"))
    return cmd_guest_file_read(args, b, err);
  if (!strcmp(cmd, "guest-file-write"))
    return cmd_guest_file_write(args, b, err);
  if (!strcmp(cmd, "guest-file-seek"))
    return cmd_guest_file_seek(args, b, err);
  if (!strcmp(cmd, "guest-file-flush"))
    return cmd_guest_file_flush(args, b, err);
  *err = "command not found";
  return -1;
}

static void handle_line(int fd, char *line) {
  struct jval root;
  if (!json_parse(line, &root) || root.type != J_OBJ) {
    send_error(fd, "malformed JSON", 0);
    return;
  }
  struct jval *id = json_get(&root, "id");
  const char *cmd = 0;
  if (!jstr(&root, "execute", &cmd)) {
    send_error(fd, "execute field required", id);
    return;
  }
  struct jval *args = json_get(&root, "arguments");
  static struct jval empty_obj;
  if (!args || args->type != J_OBJ) {
    memset(&empty_obj, 0, sizeof empty_obj);
    empty_obj.type = J_OBJ;
    args = &empty_obj;
  }
  struct sbuf b;
  sb_reset(&b, vb_buf, (int)sizeof vb_buf);
  const char *err = 0;
  int prefix_ff = 0;
  int r = dispatch(cmd, args, &b, &err, &prefix_ff, &fd, id);
  if (r == 1) return; /* success-response=false, no reply */
  if (r != 0) {
    send_error(fd, err ? err : "command failed", id);
    return;
  }
  if (b.ovf) {
    send_error(fd, "response too large", id);
    return;
  }
  send_reply(fd, vb_buf, prefix_ff, id);
}

static void feed_bytes(int fd, const char *buf, int n) {
  for (int i = 0; i < n; i++) {
    unsigned char c = (unsigned char)buf[i];
    if (c == 0xFF) {
      /* guest-sync-delimited request prefix: flush partial line */
      line_len = 0;
      continue;
    }
    if (c == '\n' || c == '\r') {
      if (line_len > 0) {
        line_buf[line_len] = '\0';
        handle_line(fd, line_buf);
        line_len = 0;
      }
      continue;
    }
    if (line_len < LINE_MAX - 1) line_buf[line_len++] = (char)c;
  }
}

int main(void) {
  int fd = -1;
  for (int tries = 0; tries < 50; tries++) {
    fd = open(AGENT_PORT, O_RDWR);
    if (fd >= 0) break;
    if (errno == EBUSY) return 0; /* another agent instance owns it */
    if (errno != ENOENT && errno != ENODEV) break;
    usleep(100000);
  }
  if (fd < 0) {
    print("[QEMUGA] no virtio-serial guest agent port\n");
    return 1;
  }
  fcntl(fd, F_SETFD, FD_CLOEXEC);
  print("[QEMUGA] ready on " AGENT_PORT "\n");

  for (;;) {
    exec_poll_all();
    fd_set rf;
    FD_ZERO(&rf);
    FD_SET(fd, &rf);
    int r = select(fd + 1, &rf, 0, 0, 200);
    if (r > 0 && FD_ISSET(fd, &rf)) {
      char chunk[2048];
      ssize_t n = read(fd, chunk, sizeof chunk);
      if (n > 0) feed_bytes(fd, chunk, (int)n);
      else if (n < 0 && errno != EAGAIN) {
        usleep(10000);
      }
    }
    exec_poll_all();
  }
  return 0;
}
