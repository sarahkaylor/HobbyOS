#ifndef HOBBYOS_XSESS_SERVICES_H
#define HOBBYOS_XSESS_SERVICES_H

/*
 * Pure helper routines for XSESSION.BIN desktop services integration (Gate C8).
 * Kept header-only and free of OS-specific calls so it compiles identically in
 * HobbyOS freestanding userland (xsession.c) and in host unit tests.
 */
#include <stddef.h>
#include <string.h>

#define XSESS_SERVICES_SCRIPT "/usr/local/libexec/hobbyos-session-services.sh"
#define XSESS_RUN_AS_HOBBY "/usr/local/bin/hobbyos-run-as-hobby"
#define XSESS_SHELL_BIN "/usr/bin/bash"
#define XSESS_SHELL_FALLBACK "/bin/bash"
#define XSESS_SERVICES_ENV_FILE "/run/user/1000/hobbyos-session.env"
#define XSESS_DBUS_SYSTEM_SOCK "/run/dbus/system_bus_socket"
#define XSESS_DBUS_SESSION_SOCK "/run/user/1000/bus"
#define XSESS_PULSE_SOCK "/run/user/1000/pulse/native"

#define XSESS_OPT_NO_SERVICES "XSESS_NO_SERVICES"
#define XSESS_OPT_NO_DROP_PRIVS "XSESS_NO_DROP_PRIVS"
#define XSESS_SERVICES_READY_MS 10000

static inline int xs_starts_with(const char *s, const char *prefix) {
  size_t i = 0;
  while (prefix[i]) {
    if (s[i] != prefix[i]) return 0;
    i++;
  }
  return 1;
}

/* Parse KEY=VALUE lines in place from a NUL-terminated buffer and invoke
 * add_fn(line) for each valid entry.  Returns number of entries applied. */
static inline int xs_parse_env_buf(char *buf, void (*add_fn)(char *)) {
  char *p = buf;
  int added = 0;
  while (*p) {
    char *line = p;
    while (*p && *p != '\n' && *p != '\r') p++;
    if (*p) *p++ = '\0';
    while (*line == ' ' || *line == '\t') line++;
    if (!line[0] || line[0] == '#') continue;
    /* Require a non-empty key followed by '='. */
    char *eq = line;
    while (*eq && *eq != '=') eq++;
    if (*eq != '=' || eq == line) continue;
    add_fn(line);
    added++;
  }
  return added;
}

/* Decide whether an /XSTART.TXT entry should run as uid=1000 (hobby) via
 * hobbyos-run-as-hobby.  Explicit prefixes:
 *   "@hobby <cmd> ..." -> always wrap (if helper exists)
 *   "@root <cmd> ..."  -> never wrap
 * Otherwise wrap Linux-rootfs executables (/usr/, /opt/, /bin/, /sbin/, /home/)
 * when helper exists and drop_disabled == 0.
 *
 * Writes final argv into out_argv (capacity out_cap including trailing NULL)
 * and sets *out_path to the executable to pass to spawn_ex().
 * Returns final argc (>= 0). */
static inline int xs_prepare_start_argv(char *line, int have_hobby_helper,
                                        int drop_disabled,
                                        const char *shell_path,
                                        const char **out_path,
                                        char **out_argv, int out_cap) {
  char *raw[32];
  int rawc = 0;
  char *q = line;
  while (*q && rawc < 31) {
    while (*q == ' ' || *q == '\t') q++;
    if (!*q) break;
    raw[rawc++] = q;
    while (*q && *q != ' ' && *q != '\t') q++;
    if (*q) *q++ = '\0';
  }
  if (rawc == 0 || out_cap < 2) return 0;

  int force_hobby = 0;
  int force_root = 0;
  int start_idx = 0;
  if (strcmp(raw[0], "@hobby") == 0) {
    force_hobby = 1;
    start_idx = 1;
  } else if (strcmp(raw[0], "@root") == 0) {
    force_root = 1;
    start_idx = 1;
  }
  if (start_idx >= rawc) return 0;

  const char *cmd = raw[start_idx];
  int is_linux_path = xs_starts_with(cmd, "/usr/") ||
                      xs_starts_with(cmd, "/opt/") ||
                      xs_starts_with(cmd, "/bin/") ||
                      xs_starts_with(cmd, "/sbin/") ||
                      xs_starts_with(cmd, "/home/");
  int wrap = have_hobby_helper && !force_root &&
             (force_hobby || (!drop_disabled && is_linux_path));

  int outc = 0;
  if (wrap && out_cap >= 4) {
    *out_path = shell_path;
    out_argv[outc++] = (char *)shell_path;
    out_argv[outc++] = (char *)XSESS_RUN_AS_HOBBY;
    for (int i = start_idx; i < rawc && outc < out_cap - 1; i++)
      out_argv[outc++] = raw[i];
  } else {
    *out_path = cmd;
    for (int i = start_idx; i < rawc && outc < out_cap - 1; i++)
      out_argv[outc++] = raw[i];
  }
  out_argv[outc] = NULL;
  return outc;
}

#endif /* HOBBYOS_XSESS_SERVICES_H */
