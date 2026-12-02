/*
 * src/kernel/linux_compat_ns.c — Layer-1 Linux Sandbox: User / PID / Network
 * namespaces, unshare(2), chroot(2), wait4 PID-ns translation, and /proc
 * sandbox virtual files (Gate C6b).
 *
 * Pure core functions (lns_*) compile both into freestanding kernels (x86_64
 * and ARM64) and into host-side differential tests (-DHOST_TEST).
 */

#include "linux_compat_ns.h"

#ifdef HOST_TEST
#include <errno.h>
#include <stddef.h>
#else
#include "errno.h"
#include "fs.h"
#include "linux_compat.h"
#include "linux_compat_cred.h"
#include "linux_syscall.h"
#include "lock.h"
#include "process.h"
#include "timer.h"
#include "vfs.h"
#endif

/* ---- freestanding string & formatting helpers --------------------------- */

static int ns_strlen(const char *s) {
  int n = 0;
  if (!s) return 0;
  while (s[n]) n++;
  return n;
}

static __attribute__((unused)) int ns_streq(const char *a, const char *b) {
  if (!a || !b) return 0;
  while (*a && *a == *b) {
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

static __attribute__((unused)) int ns_prefix(const char *s, const char *pfx,
                                             const char **rest) {
  if (!s || !pfx) return 0;
  while (*pfx) {
    if (*s != *pfx) return 0;
    s++;
    pfx++;
  }
  if (rest) *rest = s;
  return 1;
}

static void ns_strcpy(char *dst, int cap, const char *src) {
  if (!dst || cap <= 0) return;
  int i = 0;
  if (src) {
    while (src[i] && i < cap - 1) {
      dst[i] = src[i];
      i++;
    }
  }
  dst[i] = '\0';
}

static void ns_put_s(char *out, int *n, int cap, const char *s) {
  while (s && *s && *n < cap - 1) out[(*n)++] = *s++;
}

static void ns_put_c(char *out, int *n, int cap, char c) {
  if (*n < cap - 1) out[(*n)++] = c;
}

static __attribute__((unused)) void ns_put_u64(char *out, int *n, int cap,
                                               uint64_t v) {
  char tmp[24];
  int k = 0;
  if (v == 0) tmp[k++] = '0';
  while (v && k < 23) {
    tmp[k++] = (char)('0' + (v % 10));
    v /= 10;
  }
  while (k && *n < cap - 1) out[(*n)++] = tmp[--k];
}

static void ns_put_u32_pad10(char *out, int *n, int cap, uint32_t v) {
  char tmp[16];
  int k = 0;
  if (v == 0) tmp[k++] = '0';
  while (v && k < 15) {
    tmp[k++] = (char)('0' + (v % 10));
    v /= 10;
  }
  for (int p = k; p < 10; p++) ns_put_c(out, n, cap, ' ');
  while (k && *n < cap - 1) out[(*n)++] = tmp[--k];
}

static __attribute__((unused)) void ns_put_hex16(char *out, int *n, int cap,
                                                 uint64_t v) {
  static const char hx[] = "0123456789abcdef";
  for (int sh = 60; sh >= 0; sh -= 4) {
    ns_put_c(out, n, cap, hx[(v >> sh) & 0xFu]);
  }
}

static int ns_parse_u32_span(const char *s, int len, int *pos, uint32_t *out) {
  int i = *pos;
  while (i < len && (s[i] == ' ' || s[i] == '\t')) i++;
  if (i >= len || s[i] < '0' || s[i] > '9') return -1;
  uint64_t v = 0;
  while (i < len && s[i] >= '0' && s[i] <= '9') {
    v = v * 10ULL + (uint64_t)(s[i] - '0');
    if (v > 0xFFFFFFFFULL) return -1;
    i++;
  }
  *pos = i;
  *out = (uint32_t)v;
  return 0;
}

/* ---- Pure User Namespace ID mapping ------------------------------------- */

void lns_user_ns_init_root(struct lns_user_ns *u) {
  if (!u) return;
  uint8_t *b = (uint8_t *)u;
  for (unsigned i = 0; i < sizeof(*u); i++) b[i] = 0;
  u->active = 1;
  u->refcount = 1;
  u->parent_id = -1;
  u->level = 0;
  u->setgroups = L_SETGROUPS_ALLOW;
  u->uid_map.written = 1;
  u->uid_map.count = 1;
  u->uid_map.ext[0].ns_id = 0;
  u->uid_map.ext[0].host_id = 0;
  u->uid_map.ext[0].count = 0xFFFFFFFFu;
  u->gid_map = u->uid_map;
}

void lns_user_ns_init_child(struct lns_user_ns *u, int parent_id, int level,
                            uint32_t owner_kuid, uint32_t owner_kgid) {
  if (!u) return;
  uint8_t *b = (uint8_t *)u;
  for (unsigned i = 0; i < sizeof(*u); i++) b[i] = 0;
  u->active = 1;
  u->refcount = 1;
  u->parent_id = parent_id;
  u->level = level;
  u->owner_kuid = owner_kuid;
  u->owner_kgid = owner_kgid;
  u->setgroups = L_SETGROUPS_UNSET;
}

uint32_t lns_map_from_host(const struct lns_id_map *m, uint32_t host_id,
                           int is_init_ns) {
  if (is_init_ns || !m) return host_id;
  if (!m->written) return LINUX_OVERFLOW_ID;
  for (uint32_t i = 0; i < m->count && i < LINUX_ID_MAP_MAX; i++) {
    uint64_t lo = m->ext[i].host_id;
    uint64_t hi = lo + (uint64_t)m->ext[i].count;
    if ((uint64_t)host_id >= lo && (uint64_t)host_id < hi) {
      return m->ext[i].ns_id + (host_id - m->ext[i].host_id);
    }
  }
  return LINUX_OVERFLOW_ID;
}

int lns_map_to_host(const struct lns_id_map *m, uint32_t ns_id,
                    uint32_t *host_out, int is_init_ns) {
  if (is_init_ns || !m) {
    if (host_out) *host_out = ns_id;
    return 0;
  }
  if (!m->written) return -1;
  for (uint32_t i = 0; i < m->count && i < LINUX_ID_MAP_MAX; i++) {
    uint64_t lo = m->ext[i].ns_id;
    uint64_t hi = lo + (uint64_t)m->ext[i].count;
    if ((uint64_t)ns_id >= lo && (uint64_t)ns_id < hi) {
      if (host_out) *host_out = m->ext[i].host_id + (ns_id - m->ext[i].ns_id);
      return 0;
    }
  }
  return -1;
}

int lns_map_render(const struct lns_id_map *m, int is_init_ns, char *out,
                   int cap) {
  int n = 0;
  if (is_init_ns) {
    ns_put_u32_pad10(out, &n, cap, 0);
    ns_put_c(out, &n, cap, ' ');
    ns_put_u32_pad10(out, &n, cap, 0);
    ns_put_c(out, &n, cap, ' ');
    ns_put_u32_pad10(out, &n, cap, 4294967295u);
    ns_put_c(out, &n, cap, '\n');
    out[n] = '\0';
    return n;
  }
  if (!m || !m->written) {
    if (cap > 0) out[0] = '\0';
    return 0;
  }
  for (uint32_t i = 0; i < m->count && i < LINUX_ID_MAP_MAX; i++) {
    ns_put_u32_pad10(out, &n, cap, m->ext[i].ns_id);
    ns_put_c(out, &n, cap, ' ');
    ns_put_u32_pad10(out, &n, cap, m->ext[i].host_id);
    ns_put_c(out, &n, cap, ' ');
    ns_put_u32_pad10(out, &n, cap, m->ext[i].count);
    ns_put_c(out, &n, cap, '\n');
  }
  if (cap > 0) out[n] = '\0';
  return n;
}

static int lns_ranges_overlap(uint32_t a, uint32_t alen, uint32_t b,
                              uint32_t blen) {
  uint64_t a_end = (uint64_t)a + (uint64_t)alen;
  uint64_t b_end = (uint64_t)b + (uint64_t)blen;
  return ((uint64_t)a < b_end) && ((uint64_t)b < a_end);
}

int lns_map_write(struct lns_user_ns *target,
                  const struct lns_user_ns *parent, int parent_is_init,
                  int is_gid, int writer_has_cap_in_parent,
                  uint32_t writer_euid_or_egid, const char *buf, int len) {
  if (!target || !buf || len <= 0) return -EINVAL;
  struct lns_id_map *dst = is_gid ? &target->gid_map : &target->uid_map;
  /* Write-once semantics (Linux kernel/user_namespace.c map_write). */
  if (dst->written) return -EPERM;

  /* Unprivileged gid_map write requires setgroups == "deny" first
     (CVE-2014-8989 / Linux user_namespaces(7)). */
  if (is_gid && !writer_has_cap_in_parent &&
      target->setgroups != L_SETGROUPS_DENY) {
    return -EPERM;
  }

  struct lns_id_map parsed;
  parsed.count = 0;
  parsed.written = 0;

  int pos = 0;
  while (pos < len) {
    while (pos < len && (buf[pos] == ' ' || buf[pos] == '\t' ||
                         buf[pos] == '\r' || buf[pos] == '\n')) {
      pos++;
    }
    if (pos >= len) break;
    if (parsed.count >= LINUX_ID_MAP_MAX) return -EINVAL;

    uint32_t ns_id = 0, out_id = 0, cnt = 0;
    if (ns_parse_u32_span(buf, len, &pos, &ns_id) != 0) return -EINVAL;
    if (ns_parse_u32_span(buf, len, &pos, &out_id) != 0) return -EINVAL;
    if (ns_parse_u32_span(buf, len, &pos, &cnt) != 0) return -EINVAL;

    while (pos < len && (buf[pos] == ' ' || buf[pos] == '\t' || buf[pos] == '\r'))
      pos++;
    if (pos < len && buf[pos] != '\n') return -EINVAL;
    if (pos < len && buf[pos] == '\n') pos++;

    if (cnt == 0) return -EINVAL;
    if ((uint64_t)ns_id + (uint64_t)cnt > 0xFFFFFFFFULL) return -EINVAL;
    if ((uint64_t)out_id + (uint64_t)cnt > 0xFFFFFFFFULL) return -EINVAL;

    /* Unprivileged rule: at most 1 single-ID mapping matching caller's own ID. */
    if (!writer_has_cap_in_parent) {
      if (parsed.count > 0 || cnt != 1 || out_id != writer_euid_or_egid) {
        return -EPERM;
      }
    }

    /* Translate outer ID into host coordinates through parent userns. */
    uint32_t host_id = out_id;
    if (!parent_is_init && parent) {
      const struct lns_id_map *pmap =
          is_gid ? &parent->gid_map : &parent->uid_map;
      if (lns_map_to_host(pmap, out_id, &host_id, 0) != 0) return -EPERM;
      /* Verify entire range [out_id, out_id + cnt) is mapped contiguously in parent. */
      uint32_t end_host = 0;
      if (lns_map_to_host(pmap, out_id + cnt - 1, &end_host, 0) != 0 ||
          end_host - host_id != cnt - 1)
        return -EPERM;
    }

    for (uint32_t j = 0; j < parsed.count; j++) {
      if (lns_ranges_overlap(parsed.ext[j].ns_id, parsed.ext[j].count, ns_id,
                             cnt) ||
          lns_ranges_overlap(parsed.ext[j].host_id, parsed.ext[j].count,
                             host_id, cnt)) {
        return -EINVAL;
      }
    }

    parsed.ext[parsed.count].ns_id = ns_id;
    parsed.ext[parsed.count].host_id = host_id;
    parsed.ext[parsed.count].count = cnt;
    parsed.count++;
  }

  if (parsed.count == 0) return -EINVAL;
  parsed.written = 1;
  *dst = parsed;
  if (is_gid && target->setgroups == L_SETGROUPS_UNSET) {
    target->setgroups = L_SETGROUPS_ALLOW;
  }
  return len;
}

int lns_setgroups_write(struct lns_user_ns *u, const char *buf, int len) {
  if (!u || !buf || len <= 0) return -EINVAL;
  /* Trim trailing newline / whitespace. */
  int end = len;
  while (end > 0 && (buf[end - 1] == '\n' || buf[end - 1] == '\r' ||
                     buf[end - 1] == ' ' || buf[end - 1] == '\t')) {
    end--;
  }
  int is_deny = (end == 4 && buf[0] == 'd' && buf[1] == 'e' && buf[2] == 'n' &&
                 buf[3] == 'y');
  int is_allow = (end == 5 && buf[0] == 'a' && buf[1] == 'l' && buf[2] == 'l' &&
                  buf[3] == 'o' && buf[4] == 'w');
  if (!is_deny && !is_allow) return -EINVAL;

  if (u->gid_map.written) return -EPERM;
  if (is_allow && u->setgroups == L_SETGROUPS_DENY) return -EPERM;
  u->setgroups = is_deny ? L_SETGROUPS_DENY : L_SETGROUPS_ALLOW;
  return len;
}

int lns_setgroups_render(const struct lns_user_ns *u, char *out, int cap) {
  const char *s = (u && u->setgroups == L_SETGROUPS_DENY) ? "deny\n" : "allow\n";
  int n = 0;
  ns_put_s(out, &n, cap, s);
  if (cap > 0) out[n] = '\0';
  return n;
}

/* ---- Pure Chroot Path Confinement --------------------------------------- */

/* Clean an absolute path into canonical form, strictly clamping ".." at "/".
   Returns 0 on success, -ENAMETOOLONG on overflow. */
static int lns_clean_abs(const char *raw, char *out, int cap) {
  if (!raw || raw[0] != '/' || cap < 2) return -EINVAL;
  const char *seg_ptr[128];
  int seg_len[128];
  int nseg = 0;

  int i = 0;
  while (raw[i]) {
    while (raw[i] == '/') i++;
    if (!raw[i]) break;
    int s = i;
    while (raw[i] && raw[i] != '/') i++;
    int sl = i - s;
    if (sl == 1 && raw[s] == '.') continue;
    if (sl == 2 && raw[s] == '.' && raw[s + 1] == '.') {
      if (nseg > 0) nseg--;
      continue;
    }
    if (nseg >= 128) return -ENAMETOOLONG;
    seg_ptr[nseg] = raw + s;
    seg_len[nseg] = sl;
    nseg++;
  }

  if (nseg == 0) {
    out[0] = '/';
    out[1] = '\0';
    return 0;
  }
  int pos = 0;
  for (int k = 0; k < nseg; k++) {
    if (pos + 1 + seg_len[k] >= cap) return -ENAMETOOLONG;
    out[pos++] = '/';
    for (int j = 0; j < seg_len[k]; j++) out[pos++] = seg_ptr[k][j];
  }
  out[pos] = '\0';
  return 0;
}

static int lns_root_is_active(const char *root) {
  return root && root[0] == '/' && root[1] != '\0';
}

int lns_chroot_contains(const char *chroot_root, const char *host_abs) {
  if (!lns_root_is_active(chroot_root)) return 1;
  if (!host_abs || host_abs[0] != '/') return 0;
  int rlen = ns_strlen(chroot_root);
  while (rlen > 1 && chroot_root[rlen - 1] == '/') rlen--;
  for (int i = 0; i < rlen; i++) {
    if (host_abs[i] != chroot_root[i]) return 0;
  }
  return host_abs[rlen] == '\0' || host_abs[rlen] == '/';
}

int lns_chroot_strip(const char *chroot_root, const char *host_abs, char *out,
                     int cap) {
  if (!host_abs || cap < 2) return -EINVAL;
  if (!lns_root_is_active(chroot_root)) {
    if (ns_strlen(host_abs) >= cap) return -ENAMETOOLONG;
    ns_strcpy(out, cap, host_abs);
    return 0;
  }
  if (!lns_chroot_contains(chroot_root, host_abs)) {
    ns_strcpy(out, cap, "/");
    return 0;
  }
  int rlen = ns_strlen(chroot_root);
  while (rlen > 1 && chroot_root[rlen - 1] == '/') rlen--;
  const char *rest = host_abs + rlen;
  if (*rest == '\0') {
    out[0] = '/';
    out[1] = '\0';
    return 0;
  }
  if (ns_strlen(rest) >= cap) return -ENAMETOOLONG;
  ns_strcpy(out, cap, rest);
  return 0;
}

static int lns_prepend_root(const char *chroot_root, const char *vpath,
                            char *host_out, int cap) {
  if (!lns_root_is_active(chroot_root)) {
    if (ns_strlen(vpath) >= cap) return -ENAMETOOLONG;
    ns_strcpy(host_out, cap, vpath);
    return 0;
  }
  int rlen = ns_strlen(chroot_root);
  while (rlen > 1 && chroot_root[rlen - 1] == '/') rlen--;
  if (vpath[0] == '/' && vpath[1] == '\0') {
    if (rlen >= cap) return -ENAMETOOLONG;
    for (int i = 0; i < rlen; i++) host_out[i] = chroot_root[i];
    host_out[rlen] = '\0';
    return 0;
  }
  int vlen = ns_strlen(vpath);
  if (rlen + vlen >= cap) return -ENAMETOOLONG;
  for (int i = 0; i < rlen; i++) host_out[i] = chroot_root[i];
  for (int i = 0; i <= vlen; i++) host_out[rlen + i] = vpath[i];
  return 0;
}

static int lns_join_and_clean(const char *vbase, const char *rel, char *vout,
                              int cap) {
  char joined[2 * LINUX_NS_PATH_MAX];
  int pos = 0;
  int blen = ns_strlen(vbase);
  int rlen = ns_strlen(rel);
  if (blen + 1 + rlen >= (int)sizeof(joined)) return -ENAMETOOLONG;
  for (int i = 0; i < blen; i++) joined[pos++] = vbase[i];
  if (pos == 0 || joined[pos - 1] != '/') joined[pos++] = '/';
  for (int i = 0; i < rlen; i++) joined[pos++] = rel[i];
  joined[pos] = '\0';
  return lns_clean_abs(joined, vout, cap);
}

int lns_chroot_resolve(const char *chroot_root, const char *host_cwd,
                       const char *user_path, char *host_out, int cap) {
  if (!user_path || !host_out || cap < 2) return -EINVAL;
  if (user_path[0] == '\0') return -ENOENT;
  char vpath[LINUX_NS_PATH_MAX];
  int rc;
  if (user_path[0] == '/') {
    rc = lns_clean_abs(user_path, vpath, sizeof(vpath));
  } else {
    char vcwd[LINUX_NS_PATH_MAX];
    const char *cwd = (host_cwd && host_cwd[0] == '/') ? host_cwd : "/";
    rc = lns_chroot_strip(chroot_root, cwd, vcwd, sizeof(vcwd));
    if (rc != 0) return rc;
    rc = lns_join_and_clean(vcwd, user_path, vpath, sizeof(vpath));
  }
  if (rc != 0) return rc;
  return lns_prepend_root(chroot_root, vpath, host_out, cap);
}

int lns_chroot_resolve_dirfd(const char *chroot_root,
                             const char *dir_host_path, const char *user_path,
                             char *host_out, int cap) {
  if (!user_path || !host_out || cap < 2) return -EINVAL;
  if (user_path[0] == '\0') return -ENOENT;
  if (user_path[0] == '/') {
    return lns_chroot_resolve(chroot_root, "/", user_path, host_out, cap);
  }
  if (!dir_host_path || dir_host_path[0] != '/') return -ENOENT;
  if (lns_root_is_active(chroot_root) &&
      !lns_chroot_contains(chroot_root, dir_host_path)) {
    /* Linux capability-dirfd semantics (e.g. Chrome Zygote holding open
       proc_fd = open("/proc", O_RDONLY|O_DIRECTORY) before chrooting into
       /proc/self/fdinfo, then calling openat(proc_fd, "self/fd") and
       fstatat(proc_fd, "self/task")): allow strict descendant lookup beneath
       dir_host_path, while rejecting any ".." escaping above dir_host_path. */
    int depth = 0;
    const char *s = user_path;
    while (*s) {
      while (*s == '/') s++;
      if (!*s) break;
      const char *start = s;
      while (*s && *s != '/') s++;
      int clen = (int)(s - start);
      if (clen == 1 && start[0] == '.') continue;
      if (clen == 2 && start[0] == '.' && start[1] == '.') {
        if (depth == 0) return -ENOENT;
        depth--;
      } else {
        depth++;
      }
    }
    char vrel[LINUX_NS_PATH_MAX];
    int rc = lns_join_and_clean("/", user_path, vrel, sizeof(vrel));
    if (rc != 0) return rc;
    return lns_prepend_root(dir_host_path, vrel, host_out, cap);
  }
  char vdir[LINUX_NS_PATH_MAX];
  int rc = lns_chroot_strip(chroot_root, dir_host_path, vdir, sizeof(vdir));
  if (rc != 0) return rc;
  char vpath[LINUX_NS_PATH_MAX];
  rc = lns_join_and_clean(vdir, user_path, vpath, sizeof(vpath));
  if (rc != 0) return rc;
  return lns_prepend_root(chroot_root, vpath, host_out, cap);
}

int lns_chroot_symlink(const char *chroot_root, const char *link_host_path,
                       const char *link_target, char *host_out, int cap) {
  if (!link_target || !host_out || cap < 2) return -EINVAL;
  if (!lns_root_is_active(chroot_root)) {
    if (link_target[0] == '/') {
      return lns_clean_abs(link_target, host_out, cap);
    }
    char dir[LINUX_NS_PATH_MAX];
    ns_strcpy(dir, sizeof(dir), link_host_path ? link_host_path : "/");
    int slash = -1;
    for (int i = 0; dir[i]; i++)
      if (dir[i] == '/') slash = i;
    if (slash <= 0) {
      dir[0] = '/';
      dir[1] = '\0';
    } else {
      dir[slash] = '\0';
    }
    return lns_join_and_clean(dir, link_target, host_out, cap);
  }
  /* Inside a chroot: absolute symlink targets re-root at chroot_root;
     relative targets resolve against link's parent inside the jail with
     ".." clamped at chroot_root. */
  if (link_target[0] == '/') {
    return lns_chroot_resolve(chroot_root, "/", link_target, host_out, cap);
  }
  char dir[LINUX_NS_PATH_MAX];
  ns_strcpy(dir, sizeof(dir), link_host_path ? link_host_path : chroot_root);
  int slash = -1;
  for (int i = 0; dir[i]; i++)
    if (dir[i] == '/') slash = i;
  if (slash <= 0) {
    dir[0] = '/';
    dir[1] = '\0';
  } else {
    dir[slash] = '\0';
  }
  return lns_chroot_resolve_dirfd(chroot_root, dir, link_target, host_out, cap);
}

/* ---- Pure Network Namespace Isolation Checks ---------------------------- */

int lns_is_loopback_v4(uint32_t ip_be) {
  /* Network byte order: first octet is in low 8 bits on little-endian. */
  return (ip_be & 0xFFu) == 127u;
}

int lns_is_loopback_v6(const uint8_t addr[16]) {
  if (!addr) return 0;
  for (int i = 0; i < 15; i++) {
    if (addr[i] != 0) return 0;
  }
  return addr[15] == 1;
}

static int lns_is_any_v6(const uint8_t addr[16]) {
  if (!addr) return 0;
  for (int i = 0; i < 16; i++) {
    if (addr[i] != 0) return 0;
  }
  return 1;
}

int lns_net_check_connect_v4(int net_ns_id, uint32_t ip_be) {
  if (net_ns_id == 0) return 0;
  if (lns_is_loopback_v4(ip_be)) return 0;
  return -ENETUNREACH;
}

int lns_net_check_connect_v6(int net_ns_id, const uint8_t addr[16]) {
  if (net_ns_id == 0) return 0;
  if (lns_is_loopback_v6(addr)) return 0;
  return -ENETUNREACH;
}

int lns_net_check_bind_v4(int net_ns_id, uint32_t ip_be) {
  if (net_ns_id == 0) return 0;
  if (ip_be == 0u || lns_is_loopback_v4(ip_be)) return 0;
  return -EADDRNOTAVAIL;
}

int lns_net_check_bind_v6(int net_ns_id, const uint8_t addr[16]) {
  if (net_ns_id == 0) return 0;
  if (lns_is_any_v6(addr) || lns_is_loopback_v6(addr)) return 0;
  return -EADDRNOTAVAIL;
}

/* ========================================================================= */
/* Kernel Namespace Tables, Syscalls & /proc Virtual Files                   */
/* ========================================================================= */
#ifndef HOST_TEST

/* Weak seccomp introspection hooks (defined in linux_compat_seccomp.c in C6c). */
extern int linux_seccomp_get_mode(struct process *p) __attribute__((weak));
extern uint32_t linux_seccomp_get_filter_count(struct process *p)
    __attribute__((weak));
extern uint32_t linux_compat_umask(void) __attribute__((weak));

struct lns_chroot_ent {
  int active;
  int refcount;
  char root[LINUX_NS_PATH_MAX];
};

struct lns_task {
  uint32_t slot_seq;
  uint32_t fs_group_id;
  const char *cap_dirfd_root;
  /* Lock-free snapshot for getpid()/gettid(): ((uint64_t)(uint32_t)vpid << 32) | slot_seq.
   * 0 = unpublished; a task's own vpid in its PID namespace is immutable after birth. */
  uint64_t pub_vpid_seq;
  uint8_t initialized;
  uint8_t pid_depth;
  int16_t user_ns_id;
  int16_t pid_ns_id;
  int16_t pid_ns_for_children;
  int16_t net_ns_id;
  int16_t chroot_id;
  int16_t pid_chain_ns[LINUX_PID_NS_MAX_DEPTH];
  int32_t pid_chain_vpid[LINUX_PID_NS_MAX_DEPTH];
};

#define LNS_PORT_TRACK_MAX 128
struct lns_port_owner {
  uint8_t active;
  uint8_t proto;
  uint16_t port_host;
  int16_t net_ns_id;
  int32_t owner_pid;
  uint32_t owner_seq;
};

static struct lns_user_ns g_user_ns[LINUX_NS_MAX_USER];
static struct lns_pid_ns g_pid_ns[LINUX_NS_MAX_PID];
static struct lns_net_ns g_net_ns[LINUX_NS_MAX_NET];
static struct lns_chroot_ent g_chroots[LINUX_NS_MAX_CHROOT];
static struct lns_task g_ns_tasks[MAX_PROCESSES];
static struct lns_port_owner g_net_ports[LNS_PORT_TRACK_MAX];

static uint32_t g_unprivileged_userns_clone = 1;
static uint32_t g_max_user_namespaces = 15000;
static uint32_t g_active_user_namespaces = 1;
static uint32_t g_next_fs_group = 1;

static spinlock_t g_ns_lock;
static volatile int g_ns_ready;

static void ns_init_once(void) {
  if (__atomic_load_n(&g_ns_ready, __ATOMIC_ACQUIRE)) return;
  static volatile int state;
  int expect = 0;
  if (__atomic_compare_exchange_n(&state, &expect, 1, 0, __ATOMIC_ACQ_REL,
                                  __ATOMIC_ACQUIRE)) {
    spinlock_init(&g_ns_lock);
    lock_register(&g_ns_lock, "linux_ns_lock", 64, LOCK_CLASS_PROCESS);
    lns_user_ns_init_root(&g_user_ns[0]);
    g_pid_ns[0].active = 1;
    g_pid_ns[0].refcount = 1;
    g_pid_ns[0].parent_id = -1;
    g_pid_ns[0].level = 0;
    g_pid_ns[0].user_ns_id = 0;
    g_pid_ns[0].next_vpid = 1;
    g_pid_ns[0].init_host_pid = 1;
    g_pid_ns[0].dead = 0;
    g_net_ns[0].active = 1;
    g_net_ns[0].refcount = 1;
    g_net_ns[0].user_ns_id = 0;
    g_chroots[0].active = 1;
    g_chroots[0].refcount = 1;
    g_chroots[0].root[0] = '/';
    g_chroots[0].root[1] = '\0';
    __atomic_store_n(&g_ns_ready, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&state, 2, __ATOMIC_RELEASE);
  } else {
    while (__atomic_load_n(&state, __ATOMIC_ACQUIRE) != 2)
      ;
  }
}

static int ns_slot_of(struct process *p) {
  if (!p || p->pid <= 0 || p->pid >= MAX_PROCESSES) return -1;
  return p->pid;
}

static void ns_user_put_locked(int id) {
  if (id <= 0 || id >= LINUX_NS_MAX_USER || !g_user_ns[id].active) return;
  if (g_user_ns[id].refcount > 0) g_user_ns[id].refcount--;
  if (g_user_ns[id].refcount == 0) {
    int parent = g_user_ns[id].parent_id;
    g_user_ns[id].active = 0;
    if (g_active_user_namespaces > 1) g_active_user_namespaces--;
    if (parent > 0) ns_user_put_locked(parent);
  }
}

static void ns_pid_put_locked(int id) {
  if (id <= 0 || id >= LINUX_NS_MAX_PID || !g_pid_ns[id].active) return;
  if (g_pid_ns[id].refcount > 0) g_pid_ns[id].refcount--;
  if (g_pid_ns[id].refcount == 0) {
    int parent = g_pid_ns[id].parent_id;
    int uns = g_pid_ns[id].user_ns_id;
    g_pid_ns[id].active = 0;
    if (parent > 0) ns_pid_put_locked(parent);
    if (uns > 0) ns_user_put_locked(uns);
  }
}

static void ns_net_put_locked(int id) {
  if (id <= 0 || id >= LINUX_NS_MAX_NET || !g_net_ns[id].active) return;
  if (g_net_ns[id].refcount > 0) g_net_ns[id].refcount--;
  if (g_net_ns[id].refcount == 0) {
    int uns = g_net_ns[id].user_ns_id;
    g_net_ns[id].active = 0;
    if (uns > 0) ns_user_put_locked(uns);
  }
}

static void ns_chroot_put_locked(int id) {
  if (id <= 0 || id >= LINUX_NS_MAX_CHROOT || !g_chroots[id].active) return;
  if (g_chroots[id].refcount > 0) g_chroots[id].refcount--;
  if (g_chroots[id].refcount == 0) {
    g_chroots[id].active = 0;
    g_chroots[id].root[0] = '\0';
  }
}

static inline void ns_publish_vpid_locked(struct lns_task *t, int vpid,
                                          uint32_t seq) {
  uint64_t pack = (vpid > 0) ? (((uint64_t)(uint32_t)vpid << 32) | (uint64_t)seq)
                             : 0ULL;
  __atomic_store_n(&t->pub_vpid_seq, pack, __ATOMIC_RELEASE);
}

static void ns_task_release_locked(struct lns_task *t) {
  if (!t || !t->initialized) return;
  __atomic_store_n(&t->pub_vpid_seq, 0ULL, __ATOMIC_RELEASE);
  if (t->user_ns_id > 0) ns_user_put_locked(t->user_ns_id);
  if (t->pid_ns_id > 0) ns_pid_put_locked(t->pid_ns_id);
  if (t->pid_ns_for_children > 0 && t->pid_ns_for_children != t->pid_ns_id)
    ns_pid_put_locked(t->pid_ns_for_children);
  if (t->net_ns_id > 0) ns_net_put_locked(t->net_ns_id);
  if (t->chroot_id > 0) ns_chroot_put_locked(t->chroot_id);
  t->initialized = 0;
  t->fs_group_id = 0;
  t->cap_dirfd_root = 0;
  t->user_ns_id = 0;
  t->pid_ns_id = 0;
  t->pid_ns_for_children = 0;
  t->net_ns_id = 0;
  t->chroot_id = 0;
  t->pid_depth = 1;
}

static void ns_task_init_root_locked(struct lns_task *t, int host_pid,
                                     uint32_t seq) {
  t->slot_seq = seq;
  t->fs_group_id = 0;
  t->cap_dirfd_root = 0;
  t->initialized = 1;
  t->user_ns_id = 0;
  t->pid_ns_id = 0;
  t->pid_ns_for_children = 0;
  t->net_ns_id = 0;
  t->chroot_id = 0;
  t->pid_depth = 1;
  t->pid_chain_ns[0] = 0;
  t->pid_chain_vpid[0] = host_pid;
  ns_publish_vpid_locked(t, host_pid, seq);
}

static struct lns_task *ns_ensure_locked(struct process *p) {
  int slot = ns_slot_of(p);
  if (slot < 0) return 0;
  uint32_t seq = process_slot_seq(slot);
  struct lns_task *t = &g_ns_tasks[slot];
  if (!t->initialized || t->slot_seq != seq) {
    if (t->initialized) ns_task_release_locked(t);
    ns_task_init_root_locked(t, slot, seq);
  }
  return t;
}

#ifndef EUSERS
#define EUSERS 87
#endif

static int ns_alloc_user_locked(int parent_id, uint32_t owner_kuid,
                                uint32_t owner_kgid) {
  if (parent_id < 0 || parent_id >= LINUX_NS_MAX_USER ||
      !g_user_ns[parent_id].active)
    return -EINVAL;
  if (g_user_ns[parent_id].level >= 32) return -EUSERS;
  if (g_active_user_namespaces >= g_max_user_namespaces) return -ENOSPC;
  for (int i = 1; i < LINUX_NS_MAX_USER; i++) {
    if (!g_user_ns[i].active) {
      lns_user_ns_init_child(&g_user_ns[i], parent_id,
                             g_user_ns[parent_id].level + 1, owner_kuid,
                             owner_kgid);
      if (parent_id > 0) g_user_ns[parent_id].refcount++;
      g_active_user_namespaces++;
      return i;
    }
  }
  return -ENOSPC;
}

static int ns_alloc_pid_locked(int parent_id, int user_ns_id) {
  if (parent_id < 0 || parent_id >= LINUX_NS_MAX_PID ||
      !g_pid_ns[parent_id].active)
    return -EINVAL;
  if (g_pid_ns[parent_id].level + 1 >= LINUX_PID_NS_MAX_DEPTH) return -ENOSPC;
  for (int i = 1; i < LINUX_NS_MAX_PID; i++) {
    if (!g_pid_ns[i].active) {
      g_pid_ns[i].active = 1;
      g_pid_ns[i].refcount = 1;
      g_pid_ns[i].parent_id = parent_id;
      g_pid_ns[i].level = g_pid_ns[parent_id].level + 1;
      g_pid_ns[i].user_ns_id = user_ns_id;
      g_pid_ns[i].next_vpid = 1;
      g_pid_ns[i].init_host_pid = 0;
      g_pid_ns[i].dead = 0;
      if (parent_id > 0) g_pid_ns[parent_id].refcount++;
      if (user_ns_id > 0) g_user_ns[user_ns_id].refcount++;
      return i;
    }
  }
  return -ENOSPC;
}

static int ns_alloc_net_locked(int user_ns_id) {
  for (int i = 1; i < LINUX_NS_MAX_NET; i++) {
    if (!g_net_ns[i].active) {
      g_net_ns[i].active = 1;
      g_net_ns[i].refcount = 1;
      g_net_ns[i].user_ns_id = user_ns_id;
      if (user_ns_id > 0) g_user_ns[user_ns_id].refcount++;
      return i;
    }
  }
  return -ENOSPC;
}

static __attribute__((unused)) int ns_alloc_chroot_locked(const char *host_root) {
  if (!host_root || host_root[0] != '/' || host_root[1] == '\0') return 0;
  /* Deduplicate identical chroot roots. */
  for (int i = 1; i < LINUX_NS_MAX_CHROOT; i++) {
    if (g_chroots[i].active && ns_streq(g_chroots[i].root, host_root)) {
      g_chroots[i].refcount++;
      return i;
    }
  }
  for (int i = 1; i < LINUX_NS_MAX_CHROOT; i++) {
    if (!g_chroots[i].active) {
      g_chroots[i].active = 1;
      g_chroots[i].refcount = 1;
      ns_strcpy(g_chroots[i].root, sizeof(g_chroots[i].root), host_root);
      return i;
    }
  }
  return -ENOMEM;
}

static int ns_user_is_ancestor_locked(int anc, int desc) {
  int cur = desc;
  for (int hops = 0; hops < 40 && cur >= 0 && cur < LINUX_NS_MAX_USER; hops++) {
    if (cur == anc) return 1;
    if (!g_user_ns[cur].active) break;
    cur = g_user_ns[cur].parent_id;
  }
  return 0;
}

static int ns_pid_is_ancestor_locked(int anc, int desc) {
  int cur = desc;
  for (int hops = 0; hops < LINUX_PID_NS_MAX_DEPTH + 2 && cur >= 0 &&
                     cur < LINUX_NS_MAX_PID;
       hops++) {
    if (cur == anc) return 1;
    if (!g_pid_ns[cur].active) break;
    cur = g_pid_ns[cur].parent_id;
  }
  return 0;
}

/* Populate child's pid_chain_ns[] / pid_chain_vpid[] from root (0) down to
   target_pid_ns. */
static void ns_assign_pid_chain_locked(struct lns_task *ct, int child_host_pid,
                                       int target_pid_ns) {
  int rev[LINUX_PID_NS_MAX_DEPTH];
  int depth = 0;
  int cur = target_pid_ns;
  while (cur >= 0 && cur < LINUX_NS_MAX_PID && depth < LINUX_PID_NS_MAX_DEPTH) {
    rev[depth++] = cur;
    if (cur == 0) break;
    cur = g_pid_ns[cur].parent_id;
  }
  ct->pid_depth = (uint8_t)depth;
  for (int i = 0; i < depth; i++) {
    int nsid = rev[depth - 1 - i];
    ct->pid_chain_ns[i] = (int16_t)nsid;
    if (nsid == 0) {
      ct->pid_chain_vpid[i] = child_host_pid;
    } else {
      int vpid = g_pid_ns[nsid].next_vpid++;
      ct->pid_chain_vpid[i] = vpid;
      if (vpid == 1 && g_pid_ns[nsid].init_host_pid == 0) {
        g_pid_ns[nsid].init_host_pid = child_host_pid;
      }
    }
  }
  int self_vpid = (depth > 0) ? ct->pid_chain_vpid[depth - 1] : child_host_pid;
  ns_publish_vpid_locked(ct, self_vpid, ct->slot_seq);
}

/* ---- Lifecycle hooks ---------------------------------------------------- */

void linux_ns_slot_reset(struct process *p) {
  ns_init_once();
  int slot = ns_slot_of(p);
  if (slot < 0) return;
  uint32_t seq = process_slot_seq(slot);
  spinlock_acquire(&g_ns_lock);
  if (g_ns_tasks[slot].initialized) ns_task_release_locked(&g_ns_tasks[slot]);
  ns_task_init_root_locked(&g_ns_tasks[slot], slot, seq);
  spinlock_release(&g_ns_lock);
}

void linux_ns_on_clone(struct process *creator, struct process *thr) {
  ns_init_once();
  int ps = ns_slot_of(creator);
  int cs = ns_slot_of(thr);
  if (ps < 0 || cs < 0) return;
  uint32_t cseq = process_slot_seq(cs);
  spinlock_acquire(&g_ns_lock);
  struct lns_task *pt = ns_ensure_locked(creator);
  struct lns_task *ct = &g_ns_tasks[cs];
  if (ct->initialized) ns_task_release_locked(ct);
  if (!pt) {
    ns_task_init_root_locked(ct, cs, cseq);
    spinlock_release(&g_ns_lock);
    return;
  }
  ct->slot_seq = cseq;
  ct->fs_group_id = pt->fs_group_id;
  ct->initialized = 1;
  ct->user_ns_id = pt->user_ns_id;
  ct->pid_ns_id = pt->pid_ns_id;
  ct->pid_ns_for_children = pt->pid_ns_for_children;
  ct->net_ns_id = pt->net_ns_id;
  ct->chroot_id = pt->chroot_id;
  if (ct->user_ns_id > 0) g_user_ns[ct->user_ns_id].refcount++;
  if (ct->pid_ns_id > 0) g_pid_ns[ct->pid_ns_id].refcount++;
  if (ct->pid_ns_for_children > 0 && ct->pid_ns_for_children != ct->pid_ns_id)
    g_pid_ns[ct->pid_ns_for_children].refcount++;
  if (ct->net_ns_id > 0) g_net_ns[ct->net_ns_id].refcount++;
  if (ct->chroot_id > 0) g_chroots[ct->chroot_id].refcount++;
  ns_assign_pid_chain_locked(ct, cs, ct->pid_ns_id);
  spinlock_release(&g_ns_lock);
}

void linux_ns_on_exec_transfer(struct process *old_cur,
                               struct process *leader) {
  ns_init_once();
  if (!old_cur || !leader || old_cur == leader) return;
  int os = ns_slot_of(old_cur);
  int ls = ns_slot_of(leader);
  if (os < 0 || ls < 0) return;

  spinlock_acquire(&g_ns_lock);
  struct lns_task *ot = ns_ensure_locked(old_cur);
  struct lns_task *lt = ns_ensure_locked(leader);
  if (ot && lt) {
    int16_t new_user = ot->user_ns_id;
    int16_t new_pfc = ot->pid_ns_for_children;
    int16_t new_net = ot->net_ns_id;
    int16_t new_chr = ot->chroot_id;

    /* Bump new refs BEFORE dropping leader's old refs so shared IDs stay live. */
    if (new_user > 0) g_user_ns[new_user].refcount++;
    if (new_pfc > 0 && new_pfc != lt->pid_ns_id) g_pid_ns[new_pfc].refcount++;
    if (new_net > 0) g_net_ns[new_net].refcount++;
    if (new_chr > 0) g_chroots[new_chr].refcount++;

    if (lt->user_ns_id > 0) ns_user_put_locked(lt->user_ns_id);
    if (lt->pid_ns_for_children > 0 && lt->pid_ns_for_children != lt->pid_ns_id)
      ns_pid_put_locked(lt->pid_ns_for_children);
    if (lt->net_ns_id > 0) ns_net_put_locked(lt->net_ns_id);
    if (lt->chroot_id > 0) ns_chroot_put_locked(lt->chroot_id);

    lt->user_ns_id = new_user;
    lt->pid_ns_for_children = new_pfc;
    lt->net_ns_id = new_net;
    lt->chroot_id = new_chr;
    lt->fs_group_id = ot->fs_group_id;
  }
  spinlock_release(&g_ns_lock);
}

static int ns_has_free_user_locked(void) {
  for (int i = 1; i < LINUX_NS_MAX_USER; i++) {
    if (!g_user_ns[i].active) return 1;
  }
  return 0;
}

static int ns_has_free_pid_locked(void) {
  for (int i = 1; i < LINUX_NS_MAX_PID; i++) {
    if (!g_pid_ns[i].active) return 1;
  }
  return 0;
}

static int ns_has_free_net_locked(void) {
  for (int i = 1; i < LINUX_NS_MAX_NET; i++) {
    if (!g_net_ns[i].active) return 1;
  }
  return 0;
}

static int ns_check_clone_privs(struct process *parent, uint64_t clone_flags) {
  int want_user = (clone_flags & L_NS_CLONE_NEWUSER) != 0;
  int want_pid = (clone_flags & L_NS_CLONE_NEWPID) != 0;
  int want_net = (clone_flags & L_NS_CLONE_NEWNET) != 0;

  if (want_user && (clone_flags & L_NS_CLONE_FS)) return -EINVAL;

  if (want_user) {
    int in_init = linux_ns_in_init_userns(parent);
    if (!g_unprivileged_userns_clone &&
        !(in_init && linux_cred_capable(parent, L_CAP_SYS_ADMIN))) {
      return -EPERM;
    }
  }
  /* Without CLONE_NEWUSER, creating NEWPID/NEWNET requires CAP_SYS_ADMIN in
     caller's current userns.  With CLONE_NEWUSER, the child gains CAP_SYS_ADMIN
     in its new userns first, so unprivileged CLONE_NEWUSER|NEWPID|NEWNET works! */
  if ((want_pid || want_net) && !want_user) {
    if (!linux_cred_capable(parent, L_CAP_SYS_ADMIN)) return -EPERM;
  }
  return 0;
}

int linux_ns_clone_preflight(struct process *parent, uint64_t clone_flags) {
  ns_init_once();
  if (!parent) return -EINVAL;
  int prc = ns_check_clone_privs(parent, clone_flags);
  if (prc != 0) return prc;

  int want_user = (clone_flags & L_NS_CLONE_NEWUSER) != 0;
  int want_pid = (clone_flags & L_NS_CLONE_NEWPID) != 0;
  int want_net = (clone_flags & L_NS_CLONE_NEWNET) != 0;

  int rc = 0;
  spinlock_acquire(&g_ns_lock);
  struct lns_task *pt = ns_ensure_locked(parent);
  if (!pt) {
    rc = -EINVAL;
  } else {
    int pns = pt->pid_ns_for_children;
    if (pns > 0 && pns < LINUX_NS_MAX_PID && g_pid_ns[pns].dead && !want_pid) {
      rc = -ENOMEM;
    } else if (want_user) {
      if (pt->user_ns_id < 0 || pt->user_ns_id >= LINUX_NS_MAX_USER ||
          !g_user_ns[pt->user_ns_id].active) {
        rc = -EINVAL;
      } else if (g_user_ns[pt->user_ns_id].level >= 32) {
        rc = -EUSERS;
      } else if (g_active_user_namespaces >= g_max_user_namespaces ||
                 !ns_has_free_user_locked()) {
        rc = -ENOSPC;
      }
    }
    if (rc == 0 && want_pid) {
      if (pns < 0 || pns >= LINUX_NS_MAX_PID || !g_pid_ns[pns].active) {
        rc = -EINVAL;
      } else if (g_pid_ns[pns].level + 1 >= LINUX_PID_NS_MAX_DEPTH ||
                 !ns_has_free_pid_locked()) {
        rc = -ENOSPC;
      }
    }
    if (rc == 0 && want_net) {
      if (!ns_has_free_net_locked()) rc = -ENOSPC;
    }
  }
  spinlock_release(&g_ns_lock);
  return rc;
}

int linux_ns_clone_prepare(struct process *parent, uint64_t clone_flags,
                           struct linux_ns_prealloc *out) {
  ns_init_once();
  if (!parent || !out) return -EINVAL;
  out->valid = 0;
  out->consumed = 0;
  out->want_user = (clone_flags & L_NS_CLONE_NEWUSER) != 0;
  out->want_pid = (clone_flags & L_NS_CLONE_NEWPID) != 0;
  out->want_net = (clone_flags & L_NS_CLONE_NEWNET) != 0;
  out->share_fs = (clone_flags & L_NS_CLONE_FS) != 0;
  out->user_ns_id = 0;
  out->pid_ns_id = 0;
  out->net_ns_id = 0;

  int prc = ns_check_clone_privs(parent, clone_flags);
  if (prc != 0) return prc;

  struct linux_cred pcred;
  linux_cred_get_snapshot(parent, &pcred);

  int rc = 0;
  spinlock_acquire(&g_ns_lock);
  struct lns_task *pt = ns_ensure_locked(parent);
  if (!pt) {
    rc = -EINVAL;
    goto out_unlock;
  }
  int pns = pt->pid_ns_for_children;
  if (pns > 0 && pns < LINUX_NS_MAX_PID && g_pid_ns[pns].dead &&
      !out->want_pid) {
    rc = -ENOMEM;
    goto out_unlock;
  }

  int eff_user = pt->user_ns_id;
  if (out->want_user) {
    int uid = ns_alloc_user_locked(pt->user_ns_id, pcred.euid, pcred.egid);
    if (uid < 0) {
      rc = uid;
      goto out_rollback;
    }
    out->user_ns_id = uid;
    eff_user = uid;
  }
  if (out->want_pid) {
    int pidns = ns_alloc_pid_locked(pt->pid_ns_for_children, eff_user);
    if (pidns < 0) {
      rc = pidns;
      goto out_rollback;
    }
    out->pid_ns_id = pidns;
  }
  if (out->want_net) {
    int netid = ns_alloc_net_locked(eff_user);
    if (netid < 0) {
      rc = netid;
      goto out_rollback;
    }
    out->net_ns_id = netid;
  }

  out->valid = 1;
  goto out_unlock;

out_rollback:
  if (out->net_ns_id > 0) ns_net_put_locked(out->net_ns_id);
  if (out->pid_ns_id > 0) ns_pid_put_locked(out->pid_ns_id);
  if (out->user_ns_id > 0) ns_user_put_locked(out->user_ns_id);
  out->user_ns_id = 0;
  out->pid_ns_id = 0;
  out->net_ns_id = 0;
out_unlock:
  spinlock_release(&g_ns_lock);
  return rc;
}

void linux_ns_clone_abort(struct linux_ns_prealloc *pa) {
  ns_init_once();
  if (!pa || !pa->valid || pa->consumed) return;
  spinlock_acquire(&g_ns_lock);
  if (pa->net_ns_id > 0) ns_net_put_locked(pa->net_ns_id);
  if (pa->pid_ns_id > 0) ns_pid_put_locked(pa->pid_ns_id);
  if (pa->user_ns_id > 0) ns_user_put_locked(pa->user_ns_id);
  spinlock_release(&g_ns_lock);
  pa->user_ns_id = 0;
  pa->pid_ns_id = 0;
  pa->net_ns_id = 0;
  pa->valid = 0;
}

int linux_ns_on_fork_commit(struct process *parent, struct process *child,
                            struct linux_ns_prealloc *pa) {
  ns_init_once();
  int ps = ns_slot_of(parent);
  int cs = ns_slot_of(child);
  if (ps < 0 || cs < 0 || !pa || !pa->valid || pa->consumed) return -EINVAL;
  uint32_t cseq = process_slot_seq(cs);
  int entered_userns = 0;

  spinlock_acquire(&g_ns_lock);
  struct lns_task *pt = ns_ensure_locked(parent);
  struct lns_task *ct = &g_ns_tasks[cs];
  if (ct->initialized) ns_task_release_locked(ct);
  if (!pt) {
    ns_task_init_root_locked(ct, cs, cseq);
    if (pa->net_ns_id > 0) ns_net_put_locked(pa->net_ns_id);
    if (pa->pid_ns_id > 0) ns_pid_put_locked(pa->pid_ns_id);
    if (pa->user_ns_id > 0) ns_user_put_locked(pa->user_ns_id);
    pa->valid = 0;
    pa->consumed = 1;
    spinlock_release(&g_ns_lock);
    return -EINVAL;
  }

  ct->slot_seq = cseq;
  ct->initialized = 1;

  /* 1. User namespace (transfer prealloc ref directly, never fail open) */
  if (pa->want_user) {
    ct->user_ns_id = (int16_t)pa->user_ns_id;
    entered_userns = 1;
  } else {
    ct->user_ns_id = pt->user_ns_id;
    if (ct->user_ns_id > 0) g_user_ns[ct->user_ns_id].refcount++;
  }

  /* 2. PID namespace */
  if (pa->want_pid) {
    ct->pid_ns_id = (int16_t)pa->pid_ns_id;
    ct->pid_ns_for_children = (int16_t)pa->pid_ns_id;
  } else {
    int target_pid_ns = pt->pid_ns_for_children;
    ct->pid_ns_id = (int16_t)target_pid_ns;
    ct->pid_ns_for_children = (int16_t)target_pid_ns;
    if (target_pid_ns > 0) g_pid_ns[target_pid_ns].refcount++;
  }
  ns_assign_pid_chain_locked(ct, cs, ct->pid_ns_id);

  /* 3. Network namespace */
  if (pa->want_net) {
    ct->net_ns_id = (int16_t)pa->net_ns_id;
  } else {
    ct->net_ns_id = pt->net_ns_id;
    if (ct->net_ns_id > 0) g_net_ns[ct->net_ns_id].refcount++;
  }

  /* 4. Chroot root & optional CLONE_FS shared fs_struct group */
  ct->chroot_id = pt->chroot_id;
  if (ct->chroot_id > 0) g_chroots[ct->chroot_id].refcount++;
  if (pa->share_fs) {
    struct process *pgrp = process_group(parent);
    struct lns_task *pgt = (pgrp && pgrp != parent) ? ns_ensure_locked(pgrp) : pt;
    uint32_t fg = pt->fs_group_id ? pt->fs_group_id : (pgt ? pgt->fs_group_id : 0);
    if (fg == 0) {
      fg = g_next_fs_group++;
      if (fg == 0) fg = g_next_fs_group++;
    }
    pt->fs_group_id = fg;
    if (pgt) pgt->fs_group_id = fg;
    ct->fs_group_id = fg;
  } else {
    ct->fs_group_id = 0;
  }

  pa->consumed = 1;
  pa->valid = 0;
  pa->user_ns_id = 0;
  pa->pid_ns_id = 0;
  pa->net_ns_id = 0;
  spinlock_release(&g_ns_lock);

  /* Entering a new userns grants full capabilities inside that userns. */
  if (entered_userns) {
    linux_cred_enter_userns(child);
  }
  return 0;
}

int linux_ns_on_fork_flags(struct process *parent, struct process *child,
                           uint64_t clone_flags) {
  struct linux_ns_prealloc pa;
  int rc = linux_ns_clone_prepare(parent, clone_flags, &pa);
  if (rc != 0) return rc;
  rc = linux_ns_on_fork_commit(parent, child, &pa);
  if (rc != 0) linux_ns_clone_abort(&pa);
  return rc;
}

void linux_ns_on_exit(struct process *grp) {
  ns_init_once();
  if (!grp) return;
  grp = process_group(grp);
  int slot = ns_slot_of(grp);
  if (slot < 0) return;

  struct {
    int pid;
    uint32_t seq;
  } victims[64];
  int nvictims = 0;
  int killed_pns = 0;
  int scan_from = 1;

  spinlock_acquire(&g_ns_lock);
  struct lns_task *t = &g_ns_tasks[slot];
  if (t->initialized && t->slot_seq == process_slot_seq(slot)) {
    int pns = t->pid_ns_id;
    /* PID namespace init (PID 1) exit: mark namespace dead and cascade
       SIGKILL to EVERY live member in this PID ns or descendants (draining
       all 1..MAX_PROCESSES-1 in 64-entry batches, never silently stopping at 64). */
    if (pns > 0 && pns < LINUX_NS_MAX_PID && g_pid_ns[pns].active &&
        g_pid_ns[pns].init_host_pid == slot && !g_pid_ns[pns].dead) {
      g_pid_ns[pns].dead = 1;
      killed_pns = pns;
      while (scan_from < MAX_PROCESSES && nvictims < 64) {
        int i = scan_from++;
        if (i == slot) continue;
        struct lns_task *mt = &g_ns_tasks[i];
        uint32_t mseq = process_slot_seq(i);
        if (!mt->initialized || mt->slot_seq != mseq) continue;
        if (ns_pid_is_ancestor_locked(pns, mt->pid_ns_id)) {
          victims[nvictims].pid = i;
          victims[nvictims].seq = mseq;
          nvictims++;
        }
      }
      /* Keep killed_pns slot pinned until all remaining batches finish scanning. */
      if (scan_from < MAX_PROCESSES) {
        g_pid_ns[killed_pns].refcount++;
      }
    }
    /* Clear any netns port ownership entries belonging to this dying group. */
    for (int i = 0; i < LNS_PORT_TRACK_MAX; i++) {
      if (g_net_ports[i].active && g_net_ports[i].owner_pid == slot) {
        g_net_ports[i].active = 0;
      }
    }
    /* Drop pool references immediately so repeated namespace creation/exit
       never exhausts the refcounted pools; keep pid_chain_* values intact
       until slot reuse so parent wait4() still translates the exited vpid. */
    if (t->user_ns_id > 0) {
      ns_user_put_locked(t->user_ns_id);
      t->user_ns_id = 0;
    }
    if (t->pid_ns_for_children > 0 && t->pid_ns_for_children != t->pid_ns_id) {
      ns_pid_put_locked(t->pid_ns_for_children);
    }
    if (t->pid_ns_id > 0) {
      ns_pid_put_locked(t->pid_ns_id);
      t->pid_ns_id = 0;
    }
    t->pid_ns_for_children = 0;
    if (t->net_ns_id > 0) {
      ns_net_put_locked(t->net_ns_id);
      t->net_ns_id = 0;
    }
    if (t->chroot_id > 0) {
      ns_chroot_put_locked(t->chroot_id);
      t->chroot_id = 0;
    }
    /* Also release namespace pool refs held by any secondary threads of this
       exiting thread group so cloned threads never leak pool refcounts. */
    for (int i = 1; i < MAX_PROCESSES; i++) {
      if (i == slot) continue;
      struct process *m = process_get_pcb(i);
      if (!m || m->state == PROC_STATE_FREE || m->tgid != slot) continue;
      struct lns_task *mt = &g_ns_tasks[i];
      if (!mt->initialized || mt->slot_seq != process_slot_seq(i)) continue;
      if (mt->user_ns_id > 0) { ns_user_put_locked(mt->user_ns_id); mt->user_ns_id = 0; }
      if (mt->pid_ns_for_children > 0 && mt->pid_ns_for_children != mt->pid_ns_id)
        ns_pid_put_locked(mt->pid_ns_for_children);
      if (mt->pid_ns_id > 0) { ns_pid_put_locked(mt->pid_ns_id); mt->pid_ns_id = 0; }
      mt->pid_ns_for_children = 0;
      if (mt->net_ns_id > 0) { ns_net_put_locked(mt->net_ns_id); mt->net_ns_id = 0; }
      if (mt->chroot_id > 0) { ns_chroot_put_locked(mt->chroot_id); mt->chroot_id = 0; }
    }
  }
  spinlock_release(&g_ns_lock);

  for (;;) {
    for (int i = 0; i < nvictims; i++) {
      int vpid = victims[i].pid;
      struct process *vp = process_get_pcb(vpid);
      if (!vp || vp->is_thread) continue;
      if (process_slot_seq(vpid) != victims[i].seq) continue;
      if (vp->state == PROC_STATE_FREE || vp->state == PROC_STATE_EXITED ||
          vp->state == PROC_STATE_THREAD_DONE)
        continue;
      process_kill_group_sig(vp, HO_SIGKILL);
    }
    if (!killed_pns || scan_from >= MAX_PROCESSES) break;
    nvictims = 0;
    spinlock_acquire(&g_ns_lock);
    while (scan_from < MAX_PROCESSES && nvictims < 64) {
      int i = scan_from++;
      if (i == slot) continue;
      struct lns_task *mt = &g_ns_tasks[i];
      uint32_t mseq = process_slot_seq(i);
      if (!mt->initialized || mt->slot_seq != mseq) continue;
      if (ns_pid_is_ancestor_locked(killed_pns, mt->pid_ns_id)) {
        victims[nvictims].pid = i;
        victims[nvictims].seq = mseq;
        nvictims++;
      }
    }
    if (scan_from >= MAX_PROCESSES) {
      ns_pid_put_locked(killed_pns);
    }
    spinlock_release(&g_ns_lock);
  }
}

/* ---- User namespace translation hooks for linux_compat_cred.c ----------- */

uint32_t linux_ns_from_kuid(struct process *p, uint32_t kuid) {
  ns_init_once();
  if (!p) return kuid;
  spinlock_acquire(&g_ns_lock);
  struct lns_task *t = ns_ensure_locked(p);
  int uid_ns = t ? t->user_ns_id : 0;
  uint32_t r = (uid_ns == 0)
                   ? kuid
                   : lns_map_from_host(&g_user_ns[uid_ns].uid_map, kuid, 0);
  spinlock_release(&g_ns_lock);
  return r;
}

uint32_t linux_ns_from_kgid(struct process *p, uint32_t kgid) {
  ns_init_once();
  if (!p) return kgid;
  spinlock_acquire(&g_ns_lock);
  struct lns_task *t = ns_ensure_locked(p);
  int uid_ns = t ? t->user_ns_id : 0;
  uint32_t r = (uid_ns == 0)
                   ? kgid
                   : lns_map_from_host(&g_user_ns[uid_ns].gid_map, kgid, 0);
  spinlock_release(&g_ns_lock);
  return r;
}

int linux_ns_to_kuid(struct process *p, uint32_t uid, uint32_t *kuid_out) {
  ns_init_once();
  if (!p) {
    if (kuid_out) *kuid_out = uid;
    return 0;
  }
  spinlock_acquire(&g_ns_lock);
  struct lns_task *t = ns_ensure_locked(p);
  int uid_ns = t ? t->user_ns_id : 0;
  int rc = (uid_ns == 0)
               ? (kuid_out ? (*kuid_out = uid, 0) : 0)
               : lns_map_to_host(&g_user_ns[uid_ns].uid_map, uid, kuid_out, 0);
  spinlock_release(&g_ns_lock);
  return rc;
}

int linux_ns_to_kgid(struct process *p, uint32_t gid, uint32_t *kgid_out) {
  ns_init_once();
  if (!p) {
    if (kgid_out) *kgid_out = gid;
    return 0;
  }
  spinlock_acquire(&g_ns_lock);
  struct lns_task *t = ns_ensure_locked(p);
  int uid_ns = t ? t->user_ns_id : 0;
  int rc = (uid_ns == 0)
               ? (kgid_out ? (*kgid_out = gid, 0) : 0)
               : lns_map_to_host(&g_user_ns[uid_ns].gid_map, gid, kgid_out, 0);
  spinlock_release(&g_ns_lock);
  return rc;
}

uint32_t linux_ns_root_kuid(struct process *p) {
  uint32_t rk = 0;
  if (linux_ns_to_kuid(p, 0, &rk) != 0) return (uint32_t)-1;
  return rk;
}

int linux_ns_in_init_userns(struct process *p) {
  ns_init_once();
  if (!p) return 1;
  spinlock_acquire(&g_ns_lock);
  struct lns_task *t = ns_ensure_locked(p);
  int res = (!t || t->user_ns_id == 0) ? 1 : 0;
  spinlock_release(&g_ns_lock);
  return res;
}

int linux_ns_setgroups_denied(struct process *p) {
  ns_init_once();
  if (!p) return 0;
  spinlock_acquire(&g_ns_lock);
  struct lns_task *t = ns_ensure_locked(p);
  int denied = (t && t->user_ns_id > 0 &&
                g_user_ns[t->user_ns_id].setgroups == L_SETGROUPS_DENY)
                   ? 1
                   : 0;
  spinlock_release(&g_ns_lock);
  return denied;
}

int linux_ns_same_or_descendant_userns(struct process *caller,
                                       struct process *target) {
  ns_init_once();
  if (!caller || !target) return 1;
  spinlock_acquire(&g_ns_lock);
  struct lns_task *ct = ns_ensure_locked(caller);
  struct lns_task *tt = ns_ensure_locked(target);
  int ok = (ct && tt) ? ns_user_is_ancestor_locked(ct->user_ns_id, tt->user_ns_id)
                      : 0;
  spinlock_release(&g_ns_lock);
  return ok;
}

/* ---- PID namespace translation helpers ---------------------------------- */

static int ns_vpid_in_ns_locked(const struct lns_task *t, int ns_id) {
  if (!t || !t->initialized) return 0;
  for (int i = 0; i < t->pid_depth && i < LINUX_PID_NS_MAX_DEPTH; i++) {
    if (t->pid_chain_ns[i] == ns_id) return t->pid_chain_vpid[i];
  }
  return 0;
}

static inline int ns_fast_self_vpid(struct process *target) {
  int slot = ns_slot_of(target);
  if (slot < 0) return 0;
  uint32_t seq = process_slot_seq(slot);
  uint64_t pack =
      __atomic_load_n(&g_ns_tasks[slot].pub_vpid_seq, __ATOMIC_ACQUIRE);
  uint32_t v = (uint32_t)(pack >> 32);
  if (v > 0u && (uint32_t)pack == seq) return (int)v;
  return 0;
}

int linux_ns_getpid(struct process *p) {
  struct process *grp = p ? process_group(p) : 0;
  if (!grp) return -1;
  int fast = ns_fast_self_vpid(grp);
  if (fast > 0) return fast;
  ns_init_once();
  spinlock_acquire(&g_ns_lock);
  struct lns_task *t = ns_ensure_locked(grp);
  int v = (t && t->pid_depth > 0) ? t->pid_chain_vpid[t->pid_depth - 1]
                                  : grp->pid;
  spinlock_release(&g_ns_lock);
  return v;
}

int linux_ns_gettid(struct process *p) {
  if (!p) return -1;
  int fast = ns_fast_self_vpid(p);
  if (fast > 0) return fast;
  ns_init_once();
  spinlock_acquire(&g_ns_lock);
  struct lns_task *t = ns_ensure_locked(p);
  int v = (t && t->pid_depth > 0) ? t->pid_chain_vpid[t->pid_depth - 1]
                                  : p->pid;
  spinlock_release(&g_ns_lock);
  return v;
}

int linux_ns_getppid(struct process *p) {
  ns_init_once();
  struct process *grp = p ? process_group(p) : 0;
  if (!grp) return 0;
  int ppid = grp->parent_pid;
  if (ppid <= 0 || ppid >= MAX_PROCESSES) return 0;
  struct process *parent = process_get_pcb(ppid);
  spinlock_acquire(&g_ns_lock);
  struct lns_task *gt = ns_ensure_locked(grp);
  int my_ns = gt ? gt->pid_ns_id : 0;
  int r = 0;
  if (my_ns == 0) {
    r = ppid;
  } else if (parent && parent->state != PROC_STATE_FREE) {
    struct lns_task *pt = ns_ensure_locked(parent);
    r = ns_vpid_in_ns_locked(pt, my_ns); /* 0 if parent is outside my_ns */
  }
  spinlock_release(&g_ns_lock);
  return r;
}

int linux_ns_vpid_in_caller(struct process *caller, struct process *target) {
  ns_init_once();
  if (!caller || !target) return 0;
  int tslot = ns_slot_of(target);
  if (tslot < 0) return 0;
  spinlock_acquire(&g_ns_lock);
  struct lns_task *ct = ns_ensure_locked(caller);
  int cns = ct ? ct->pid_ns_id : 0;
  int v = 0;
  if (cns == 0) {
    v = tslot;
  } else {
    struct lns_task *tt = &g_ns_tasks[tslot];
    if (tt->initialized) v = ns_vpid_in_ns_locked(tt, cns);
  }
  spinlock_release(&g_ns_lock);
  return v;
}

int linux_ns_resolve_pid(struct process *caller, int vpid) {
  ns_init_once();
  if (vpid <= 0) return -ESRCH;
  if (!caller) return vpid;
  spinlock_acquire(&g_ns_lock);
  struct lns_task *ct = ns_ensure_locked(caller);
  int cns = ct ? ct->pid_ns_id : 0;
  if (cns == 0) {
    spinlock_release(&g_ns_lock);
    return (vpid < MAX_PROCESSES) ? vpid : -ESRCH;
  }
  int found = -ESRCH;
  for (int i = 1; i < MAX_PROCESSES; i++) {
    struct lns_task *mt = &g_ns_tasks[i];
    if (!mt->initialized || mt->slot_seq != process_slot_seq(i)) continue;
    if (ns_vpid_in_ns_locked(mt, cns) == vpid) {
      struct process *mp = process_get_pcb(i);
      if (mp && mp->state != PROC_STATE_FREE) {
        found = i;
        break;
      }
    }
  }
  spinlock_release(&g_ns_lock);
  return found;
}

int linux_ns_in_root_pidns(struct process *p) {
  ns_init_once();
  if (!p) return 1;
  spinlock_acquire(&g_ns_lock);
  struct lns_task *t = ns_ensure_locked(p);
  int r = (!t || t->pid_ns_id == 0) ? 1 : 0;
  spinlock_release(&g_ns_lock);
  return r;
}

int linux_ns_is_descendant_pidns(struct process *caller, struct process *target) {
  ns_init_once();
  if (!caller || !target) return 0;
  spinlock_acquire(&g_ns_lock);
  struct lns_task *ct = ns_ensure_locked(caller);
  struct lns_task *tt = ns_ensure_locked(target);
  int ok = (ct && tt) ? ns_pid_is_ancestor_locked(ct->pid_ns_id, tt->pid_ns_id)
                      : 0;
  spinlock_release(&g_ns_lock);
  return ok;
}

/* ---- Network namespace isolation helpers -------------------------------- */

int linux_ns_net_id(struct process *p) {
  ns_init_once();
  if (!p) return 0;
  spinlock_acquire(&g_ns_lock);
  struct lns_task *t = ns_ensure_locked(p);
  int id = t ? (int)t->net_ns_id : 0;
  spinlock_release(&g_ns_lock);
  return id;
}

int linux_ns_net_check_bind(struct process *p, int proto, int is_v6,
                            uint32_t ip_be, const uint8_t ip6[16],
                            uint16_t port_host) {
  (void)proto;
  (void)port_host;
  int nid = linux_ns_net_id(p);
  if (nid == 0) return 0;
  return is_v6 ? lns_net_check_bind_v6(nid, ip6)
               : lns_net_check_bind_v4(nid, ip_be);
}

void linux_ns_net_record_bind(struct process *p, int proto,
                              uint16_t port_host) {
  ns_init_once();
  if (!p || port_host == 0) return;
  struct process *grp = process_group(p);
  int pid = grp ? grp->pid : p->pid;
  uint32_t seq = (pid > 0 && pid < MAX_PROCESSES) ? process_slot_seq(pid) : 0;
  int nid = linux_ns_net_id(p);
  spinlock_acquire(&g_ns_lock);
  int free_idx = -1;
  for (int i = 0; i < LNS_PORT_TRACK_MAX; i++) {
    if (g_net_ports[i].active) {
      if (g_net_ports[i].proto == (uint8_t)proto &&
          g_net_ports[i].port_host == port_host) {
        g_net_ports[i].net_ns_id = (int16_t)nid;
        g_net_ports[i].owner_pid = pid;
        g_net_ports[i].owner_seq = seq;
        spinlock_release(&g_ns_lock);
        return;
      }
      struct process *op = process_get_pcb(g_net_ports[i].owner_pid);
      if (!op || op->state == PROC_STATE_FREE || op->state == PROC_STATE_EXITED ||
          process_slot_seq(g_net_ports[i].owner_pid) !=
              g_net_ports[i].owner_seq) {
        g_net_ports[i].active = 0;
        if (free_idx < 0) free_idx = i;
      }
    } else if (free_idx < 0) {
      free_idx = i;
    }
  }
  if (free_idx >= 0) {
    g_net_ports[free_idx].active = 1;
    g_net_ports[free_idx].proto = (uint8_t)proto;
    g_net_ports[free_idx].port_host = port_host;
    g_net_ports[free_idx].net_ns_id = (int16_t)nid;
    g_net_ports[free_idx].owner_pid = pid;
    g_net_ports[free_idx].owner_seq = seq;
  }
  spinlock_release(&g_ns_lock);
}

int linux_ns_net_check_peer(struct process *p, int proto, int is_v6,
                            uint32_t ip_be, const uint8_t ip6[16],
                            uint16_t port_host) {
  ns_init_once();
  int nid = linux_ns_net_id(p);
  int rc = is_v6 ? lns_net_check_connect_v6(nid, ip6)
                 : lns_net_check_connect_v4(nid, ip_be);
  if (rc != 0) return rc;

  /* Loopback isolation across network namespaces: prevent a process in an
     isolated netns from connecting to a host netns loopback listener (or vice
     versa). */
  int is_lo = is_v6 ? lns_is_loopback_v6(ip6) : lns_is_loopback_v4(ip_be);
  if (!is_lo || port_host == 0) return 0;

  int blocked = 0;
  spinlock_acquire(&g_ns_lock);
  for (int i = 0; i < LNS_PORT_TRACK_MAX; i++) {
    if (!g_net_ports[i].active) continue;
    if (g_net_ports[i].proto != (uint8_t)proto ||
        g_net_ports[i].port_host != port_host)
      continue;
    struct process *op = process_get_pcb(g_net_ports[i].owner_pid);
    if (!op || op->state == PROC_STATE_FREE || op->state == PROC_STATE_EXITED ||
        process_slot_seq(g_net_ports[i].owner_pid) !=
            g_net_ports[i].owner_seq) {
      g_net_ports[i].active = 0;
      continue;
    }
    if ((int)g_net_ports[i].net_ns_id != nid) {
      blocked = 1;
    }
    break;
  }
  spinlock_release(&g_ns_lock);
  return blocked ? -ECONNREFUSED : 0;
}

/* ---- Chroot helpers ----------------------------------------------------- */

int linux_ns_has_chroot(struct process *p) {
  ns_init_once();
  if (!p) return 0;
  struct process *grp = process_group(p);
  spinlock_acquire(&g_ns_lock);
  struct lns_task *t = ns_ensure_locked(grp ? grp : p);
  int has = (t && t->chroot_id > 0 && g_chroots[t->chroot_id].active) ? 1 : 0;
  spinlock_release(&g_ns_lock);
  return has;
}

int linux_ns_get_chroot(struct process *p, char *out, int cap) {
  ns_init_once();
  if (!out || cap < 2) return -EINVAL;
  out[0] = '/';
  out[1] = '\0';
  if (!p) return 0;
  struct process *grp = process_group(p);
  spinlock_acquire(&g_ns_lock);
  struct lns_task *t = ns_ensure_locked(grp ? grp : p);
  if (t && t->chroot_id > 0 && g_chroots[t->chroot_id].active) {
    ns_strcpy(out, cap, g_chroots[t->chroot_id].root);
  }
  spinlock_release(&g_ns_lock);
  return 0;
}

int linux_ns_resolve_path(struct process *p, int dirfd, const char *user_path,
                          char *host_abs, int cap) {
  if (!user_path || !host_abs || cap < 2) return -EINVAL;
  if (user_path[0] == '\0') return -ENOENT;
  char root[LINUX_NS_PATH_MAX];
  linux_ns_get_chroot(p, root, sizeof(root));
  struct process *grp = p ? process_group(p) : 0;
  const char *cwd = (grp && grp->cwd[0] == '/') ? grp->cwd : "/";

  if (user_path[0] == '/' || dirfd == L_AT_FDCWD) {
    return lns_chroot_resolve(root, cwd, user_path, host_abs, cap);
  }
  char dir[VFS_PATH_MAX];
  int r = file_path_of(grp ? grp : p, dirfd, dir, sizeof(dir));
  if (r == -EBADF) return -EBADF;
  if (r != 0) return -ENOTDIR;
  return lns_chroot_resolve_dirfd(root, dir, user_path, host_abs, cap);
}

void linux_ns_cap_dirfd_begin(struct process *p, int dirfd,
                              const char *user_path, char *buf, int cap) {
  ns_init_once();
  if (!p || !buf || cap < 2 || dirfd == L_AT_FDCWD || !user_path ||
      user_path[0] == '/' || !linux_ns_has_chroot(p)) {
    return;
  }
  struct process *grp = process_group(p);
  struct process *fdo = grp ? grp : p;
  if (file_fd_is_dir(fdo, dirfd) != 1) return;
  if (file_path_of(fdo, dirfd, buf, cap) != 0 || buf[0] != '/') return;
  char root[LINUX_NS_PATH_MAX];
  linux_ns_get_chroot(p, root, sizeof(root));
  if (lns_chroot_contains(root, buf)) return;
  spinlock_acquire(&g_ns_lock);
  struct lns_task *t = ns_ensure_locked(p);
  if (t) t->cap_dirfd_root = buf;
  spinlock_release(&g_ns_lock);
}

void linux_ns_cap_dirfd_end(struct process *p) {
  ns_init_once();
  if (!p) return;
  int slot = ns_slot_of(p);
  if (slot < 0) return;
  spinlock_acquire(&g_ns_lock);
  if (g_ns_tasks[slot].initialized &&
      g_ns_tasks[slot].slot_seq == process_slot_seq(slot)) {
    g_ns_tasks[slot].cap_dirfd_root = 0;
  }
  spinlock_release(&g_ns_lock);
}

int linux_ns_chroot_allows(struct process *p, const char *host_abs) {
  if (!p || !linux_ns_has_chroot(p)) return 1;
  char root[LINUX_NS_PATH_MAX];
  linux_ns_get_chroot(p, root, sizeof(root));
  if (lns_chroot_contains(root, host_abs)) return 1;
  int slot = ns_slot_of(p);
  if (slot >= 0) {
    char cap_root[LINUX_NS_PATH_MAX];
    cap_root[0] = '\0';
    spinlock_acquire(&g_ns_lock);
    if (g_ns_tasks[slot].initialized &&
        g_ns_tasks[slot].slot_seq == process_slot_seq(slot) &&
        g_ns_tasks[slot].cap_dirfd_root &&
        g_ns_tasks[slot].cap_dirfd_root[0] == '/') {
      ns_strcpy(cap_root, sizeof(cap_root), g_ns_tasks[slot].cap_dirfd_root);
    }
    spinlock_release(&g_ns_lock);
    if (cap_root[0] == '/' && lns_chroot_contains(cap_root, host_abs))
      return 1;
  }
  return 0;
}

int linux_ns_chroot_symlink(struct process *p, const char *link_host_path,
                            const char *link_target, char *host_out, int cap) {
  char root[LINUX_NS_PATH_MAX];
  linux_ns_get_chroot(p, root, sizeof(root));
  return lns_chroot_symlink(root, link_host_path, link_target, host_out, cap);
}

int linux_ns_strip_chroot(struct process *p, const char *host_abs, char *out,
                          int cap) {
  char root[LINUX_NS_PATH_MAX];
  linux_ns_get_chroot(p, root, sizeof(root));
  return lns_chroot_strip(root, host_abs, out, cap);
}

/* Propagate chdir/fchdir across processes sharing fs_struct via CLONE_FS
   (used by Chrome Credentials::DropFileSystemAccess chroot helper). */
void linux_ns_sync_fs_cwd(struct process *p, const char *new_cwd) {
  ns_init_once();
  if (!p || !new_cwd) return;
  struct process *grp = process_group(p);
  int gpid = grp ? grp->pid : p->pid;
  int pslot = ns_slot_of(p);
  if (pslot < 0 || gpid <= 0 || gpid >= MAX_PROCESSES) return;

  struct {
    int pid;
    uint32_t seq;
  } peers[32];
  int npeers = 0;

  spinlock_acquire(&g_ns_lock);
  struct lns_task *pt = ns_ensure_locked(p);
  struct lns_task *gt = (grp && grp != p) ? ns_ensure_locked(grp) : pt;
  uint32_t fg = (pt && pt->fs_group_id) ? pt->fs_group_id
                                        : (gt ? gt->fs_group_id : 0);
  if (fg != 0) {
    for (int i = 1; i < MAX_PROCESSES && npeers < 32; i++) {
      struct process *m = process_get_pcb(i);
      if (!m || m->state == PROC_STATE_FREE || m->state == PROC_STATE_EXITED)
        continue;
      if (m->pid != m->tgid || m->pid == gpid) continue;
      if (!g_ns_tasks[i].initialized) continue;
      uint32_t seq = process_slot_seq(i);
      if (g_ns_tasks[i].slot_seq != seq || g_ns_tasks[i].fs_group_id != fg)
        continue;
      peers[npeers].pid = i;
      peers[npeers].seq = seq;
      npeers++;
    }
  }
  spinlock_release(&g_ns_lock);

  if (npeers == 0) return;

  int n = 0;
  while (new_cwd[n]) n++;
  if (n >= VFS_PATH_MAX) return;

  uint64_t fl = spinlock_acquire_irqsave(&proc_lock);
  for (int k = 0; k < npeers; k++) {
    int pid = peers[k].pid;
    struct process *m = process_get_pcb(pid);
    if (!m || m->state == PROC_STATE_FREE || m->state == PROC_STATE_EXITED)
      continue;
    if (process_slot_seq(pid) != peers[k].seq) continue;
    for (int c = 0; c <= n; c++) m->cwd[c] = new_cwd[c];
  }
  spinlock_release_irqrestore(&proc_lock, fl);
}

/* ---- Virtual /proc sandbox files ---------------------------------------- */

enum lns_proc_kind {
  LNS_PROC_NONE = 0,
  LNS_PROC_STATUS,
  LNS_PROC_UID_MAP,
  LNS_PROC_GID_MAP,
  LNS_PROC_SETGROUPS,
  LNS_PROC_SYS_UNPRIV_USERNS,
  LNS_PROC_SYS_MAX_USERNS,
  LNS_PROC_SYS_YAMA_PTRACE,
  LNS_PROC_NS_USER,
  LNS_PROC_NS_PID,
  LNS_PROC_NS_NET,
};

/* Parse /proc/self/<leaf>, /proc/<vpid>/<leaf>, or /proc/sys/... */
static enum lns_proc_kind ns_classify_proc(struct process *caller,
                                           const char *path,
                                           struct process **target_out) {
  if (target_out) *target_out = 0;
  if (!path || path[0] != '/') return LNS_PROC_NONE;
  if (ns_streq(path, "/proc/sys/kernel/unprivileged_userns_clone"))
    return LNS_PROC_SYS_UNPRIV_USERNS;
  if (ns_streq(path, "/proc/sys/user/max_user_namespaces"))
    return LNS_PROC_SYS_MAX_USERNS;
  if (ns_streq(path, "/proc/sys/kernel/yama/ptrace_scope"))
    return LNS_PROC_SYS_YAMA_PTRACE;

  const char *rest = 0;
  if (!ns_prefix(path, "/proc/", &rest)) return LNS_PROC_NONE;

  struct process *tgt = 0;
  const char *leaf = 0;
  if (ns_prefix(rest, "self/", &leaf)) {
    tgt = caller ? process_group(caller) : 0;
  } else if (rest[0] >= '1' && rest[0] <= '9') {
    int pos = 0;
    int rlen = ns_strlen(rest);
    uint32_t vpid = 0;
    if (ns_parse_u32_span(rest, rlen, &pos, &vpid) != 0) return LNS_PROC_NONE;
    if (rest[pos] != '/') return LNS_PROC_NONE;
    leaf = rest + pos + 1;
    int hpid = linux_ns_resolve_pid(caller, (int)vpid);
    if (hpid <= 0) return LNS_PROC_NONE;
    tgt = process_get_pcb(hpid);
    if (!tgt || tgt->state == PROC_STATE_FREE ||
        tgt->state == PROC_STATE_EXITED ||
        tgt->state == PROC_STATE_THREAD_DONE)
      return LNS_PROC_NONE;
  } else {
    return LNS_PROC_NONE;
  }

  if (!tgt || !leaf) return LNS_PROC_NONE;
  if (target_out) *target_out = tgt;
  if (ns_streq(leaf, "status")) return LNS_PROC_STATUS;
  if (ns_streq(leaf, "uid_map")) return LNS_PROC_UID_MAP;
  if (ns_streq(leaf, "gid_map")) return LNS_PROC_GID_MAP;
  if (ns_streq(leaf, "setgroups")) return LNS_PROC_SETGROUPS;
  if (ns_streq(leaf, "ns/user")) return LNS_PROC_NS_USER;
  if (ns_streq(leaf, "ns/pid")) return LNS_PROC_NS_PID;
  if (ns_streq(leaf, "ns/net")) return LNS_PROC_NS_NET;
  return LNS_PROC_NONE;
}

int linux_compat_procfs_is_file(struct process *p, const char *path) {
  ns_init_once();
  if (!path) return 0;
  if (p && linux_ns_has_chroot(p) && !linux_ns_chroot_allows(p, path)) return 0;
  return ns_classify_proc(p, path, 0) != LNS_PROC_NONE;
}

int linux_compat_procfs_is_dir(struct process *p, const char *path) {
  ns_init_once();
  if (!path) return 0;
  if (p && linux_ns_has_chroot(p) && !linux_ns_chroot_allows(p, path)) return 0;
  if (ns_streq(path, "/proc") || ns_streq(path, "/proc/self") ||
      ns_streq(path, "/proc/self/fdinfo") || ns_streq(path, "/proc/self/ns") ||
      ns_streq(path, "/proc/sys") ||
      ns_streq(path, "/proc/sys/kernel") ||
      ns_streq(path, "/proc/sys/kernel/yama") || ns_streq(path, "/proc/sys/user"))
    return 1;
  const char *rest = 0;
  if (ns_prefix(path, "/proc/", &rest) && rest[0] >= '1' && rest[0] <= '9') {
    int pos = 0, rlen = ns_strlen(rest);
    uint32_t vpid = 0;
    if (ns_parse_u32_span(rest, rlen, &pos, &vpid) == 0 &&
        (rest[pos] == '\0' || ns_streq(rest + pos, "/fdinfo") ||
         ns_streq(rest + pos, "/ns"))) {
      int hpid = linux_ns_resolve_pid(p, (int)vpid);
      if (hpid > 0) {
        struct process *t = process_get_pcb(hpid);
        if (t && t->state != PROC_STATE_FREE && t->state != PROC_STATE_EXITED &&
            t->state != PROC_STATE_THREAD_DONE)
          return 1;
      }
    }
  }
  return 0;
}

static int ns_render_status(struct process *caller, struct process *tgt,
                            char *out, int cap) {
  struct process *grp = process_group(tgt);
  struct linux_cred cred;
  linux_cred_get_snapshot(tgt, &cred);

  int n = 0;
  ns_put_s(out, &n, cap, "Name:\t");
  ns_put_s(out, &n, cap, (tgt->name[0]) ? tgt->name : "hobbyos");
  ns_put_c(out, &n, cap, '\n');

  uint32_t um = linux_compat_umask ? linux_compat_umask() : 022u;
  ns_put_s(out, &n, cap, "Umask:\t0");
  ns_put_c(out, &n, cap, (char)('0' + ((um >> 6) & 7)));
  ns_put_c(out, &n, cap, (char)('0' + ((um >> 3) & 7)));
  ns_put_c(out, &n, cap, (char)('0' + (um & 7)));
  ns_put_c(out, &n, cap, '\n');

  ns_put_s(out, &n, cap, "State:\tR (running)\n");

  int vtgid = linux_ns_vpid_in_caller(caller, grp ? grp : tgt);
  int vpid = linux_ns_vpid_in_caller(caller, tgt);
  int vppid = linux_ns_getppid(tgt);
  if (vtgid <= 0) vtgid = linux_ns_getpid(tgt);
  if (vpid <= 0) vpid = linux_ns_gettid(tgt);

  ns_put_s(out, &n, cap, "Tgid:\t");
  ns_put_u64(out, &n, cap, (uint64_t)(vtgid > 0 ? vtgid : 0));
  ns_put_c(out, &n, cap, '\n');

  ns_put_s(out, &n, cap, "Pid:\t");
  ns_put_u64(out, &n, cap, (uint64_t)(vpid > 0 ? vpid : 0));
  ns_put_c(out, &n, cap, '\n');

  ns_put_s(out, &n, cap, "PPid:\t");
  ns_put_u64(out, &n, cap, (uint64_t)(vppid > 0 ? vppid : 0));
  ns_put_c(out, &n, cap, '\n');

  ns_put_s(out, &n, cap, "TracerPid:\t0\n");

  /* Uid / Gid lines in caller's user namespace */
  ns_put_s(out, &n, cap, "Uid:\t");
  ns_put_u64(out, &n, cap, linux_ns_from_kuid(caller, cred.uid));
  ns_put_c(out, &n, cap, '\t');
  ns_put_u64(out, &n, cap, linux_ns_from_kuid(caller, cred.euid));
  ns_put_c(out, &n, cap, '\t');
  ns_put_u64(out, &n, cap, linux_ns_from_kuid(caller, cred.suid));
  ns_put_c(out, &n, cap, '\t');
  ns_put_u64(out, &n, cap, linux_ns_from_kuid(caller, cred.fsuid));
  ns_put_c(out, &n, cap, '\n');

  ns_put_s(out, &n, cap, "Gid:\t");
  ns_put_u64(out, &n, cap, linux_ns_from_kgid(caller, cred.gid));
  ns_put_c(out, &n, cap, '\t');
  ns_put_u64(out, &n, cap, linux_ns_from_kgid(caller, cred.egid));
  ns_put_c(out, &n, cap, '\t');
  ns_put_u64(out, &n, cap, linux_ns_from_kgid(caller, cred.sgid));
  ns_put_c(out, &n, cap, '\t');
  ns_put_u64(out, &n, cap, linux_ns_from_kgid(caller, cred.fsgid));
  ns_put_c(out, &n, cap, '\n');

  ns_put_s(out, &n, cap, "Groups:\t");
  for (uint32_t i = 0; i < cred.ngroups && i < LINUX_NGROUPS_MAX; i++) {
    if (i > 0) ns_put_c(out, &n, cap, ' ');
    ns_put_u64(out, &n, cap, linux_ns_from_kgid(caller, cred.groups[i]));
  }
  ns_put_c(out, &n, cap, '\n');

  /* NStgid / NSpid chain from caller's PID ns down to target's innermost ns */
  int32_t chain_vpid[LINUX_PID_NS_MAX_DEPTH];
  int chain_n = 0;
  spinlock_acquire(&g_ns_lock);
  struct lns_task *ct = ns_ensure_locked(caller);
  struct lns_task *tt = ns_ensure_locked(tgt);
  int cns = ct ? ct->pid_ns_id : 0;
  if (tt) {
    int start = 0;
    for (int i = 0; i < tt->pid_depth; i++) {
      if (tt->pid_chain_ns[i] == cns) {
        start = i;
        break;
      }
    }
    for (int i = start; i < tt->pid_depth && chain_n < LINUX_PID_NS_MAX_DEPTH;
         i++) {
      chain_vpid[chain_n++] = tt->pid_chain_vpid[i];
    }
  }
  spinlock_release(&g_ns_lock);

  ns_put_s(out, &n, cap, "NStgid:");
  for (int i = 0; i < chain_n; i++) {
    ns_put_c(out, &n, cap, '\t');
    ns_put_u64(out, &n, cap, (uint64_t)(chain_vpid[i] > 0 ? chain_vpid[i] : 0));
  }
  ns_put_c(out, &n, cap, '\n');

  ns_put_s(out, &n, cap, "NSpid:");
  for (int i = 0; i < chain_n; i++) {
    ns_put_c(out, &n, cap, '\t');
    ns_put_u64(out, &n, cap, (uint64_t)(chain_vpid[i] > 0 ? chain_vpid[i] : 0));
  }
  ns_put_c(out, &n, cap, '\n');

  int nthr = (grp && grp->live_threads > 0) ? grp->live_threads : 1;
  ns_put_s(out, &n, cap, "Threads:\t");
  ns_put_u64(out, &n, cap, (uint64_t)nthr);
  ns_put_c(out, &n, cap, '\n');

  ns_put_s(out, &n, cap, "CapInh:\t");
  ns_put_hex16(out, &n, cap, cred.cap_inheritable);
  ns_put_c(out, &n, cap, '\n');
  ns_put_s(out, &n, cap, "CapPrm:\t");
  ns_put_hex16(out, &n, cap, cred.cap_permitted);
  ns_put_c(out, &n, cap, '\n');
  ns_put_s(out, &n, cap, "CapEff:\t");
  ns_put_hex16(out, &n, cap, cred.cap_effective);
  ns_put_c(out, &n, cap, '\n');
  ns_put_s(out, &n, cap, "CapBnd:\t");
  ns_put_hex16(out, &n, cap, cred.cap_bounding);
  ns_put_c(out, &n, cap, '\n');
  ns_put_s(out, &n, cap, "CapAmb:\t");
  ns_put_hex16(out, &n, cap, cred.cap_ambient);
  ns_put_c(out, &n, cap, '\n');

  ns_put_s(out, &n, cap, "NoNewPrivs:\t");
  ns_put_c(out, &n, cap, cred.no_new_privs ? '1' : '0');
  ns_put_c(out, &n, cap, '\n');

  int sc_mode = linux_seccomp_get_mode ? linux_seccomp_get_mode(tgt) : 0;
  uint32_t sc_cnt =
      linux_seccomp_get_filter_count ? linux_seccomp_get_filter_count(tgt) : 0;
  ns_put_s(out, &n, cap, "Seccomp:\t");
  ns_put_u64(out, &n, cap, (uint64_t)(sc_mode >= 0 ? sc_mode : 0));
  ns_put_c(out, &n, cap, '\n');
  ns_put_s(out, &n, cap, "Seccomp_filters:\t");
  ns_put_u64(out, &n, cap, (uint64_t)sc_cnt);
  ns_put_c(out, &n, cap, '\n');

  out[n] = '\0';
  return n;
}

int linux_compat_procfs_read(struct process *p, const char *path,
                             uint32_t *cursor, char *ubuf, int size) {
  ns_init_once();
  if (!p || !path || !cursor || !ubuf || size <= 0) return 0;
  struct process *tgt = 0;
  enum lns_proc_kind kind = ns_classify_proc(p, path, &tgt);
  if (kind == LNS_PROC_NONE) return -1;

  char tmp[1024];
  int len = 0;
  switch (kind) {
  case LNS_PROC_STATUS:
    len = ns_render_status(p, tgt, tmp, (int)sizeof(tmp));
    break;
  case LNS_PROC_UID_MAP:
  case LNS_PROC_GID_MAP: {
    spinlock_acquire(&g_ns_lock);
    struct lns_task *tt = ns_ensure_locked(tgt);
    int uid_ns = tt ? tt->user_ns_id : 0;
    const struct lns_id_map *m = (kind == LNS_PROC_GID_MAP)
                                     ? &g_user_ns[uid_ns].gid_map
                                     : &g_user_ns[uid_ns].uid_map;
    len = lns_map_render(m, uid_ns == 0, tmp, (int)sizeof(tmp));
    spinlock_release(&g_ns_lock);
    break;
  }
  case LNS_PROC_SETGROUPS: {
    spinlock_acquire(&g_ns_lock);
    struct lns_task *tt = ns_ensure_locked(tgt);
    int uid_ns = tt ? tt->user_ns_id : 0;
    len = lns_setgroups_render(&g_user_ns[uid_ns], tmp, (int)sizeof(tmp));
    spinlock_release(&g_ns_lock);
    break;
  }
  case LNS_PROC_SYS_UNPRIV_USERNS:
    ns_put_u64(tmp, &len, (int)sizeof(tmp), g_unprivileged_userns_clone);
    ns_put_c(tmp, &len, (int)sizeof(tmp), '\n');
    tmp[len] = '\0';
    break;
  case LNS_PROC_SYS_MAX_USERNS:
    ns_put_u64(tmp, &len, (int)sizeof(tmp), g_max_user_namespaces);
    ns_put_c(tmp, &len, (int)sizeof(tmp), '\n');
    tmp[len] = '\0';
    break;
  case LNS_PROC_SYS_YAMA_PTRACE:
    ns_put_s(tmp, &len, (int)sizeof(tmp), "1\n");
    tmp[len] = '\0';
    break;
  case LNS_PROC_NS_USER:
  case LNS_PROC_NS_PID:
  case LNS_PROC_NS_NET:
    len = 0;
    break;
  default:
    return -1;
  }

  if (len <= 0 || *cursor >= (uint32_t)len) return 0;
  int rem = len - (int)*cursor;
  int chunk = rem < size ? rem : size;
  for (int k = 0; k < chunk; k++) ubuf[k] = tmp[*cursor + (uint32_t)k];
  *cursor += (uint32_t)chunk;
  return chunk;
}

/* Linux security/commoncap.c:cap_capable(cred, targ_ns, cap): returns 1 iff
   writer in `wns` with `wcred` holds `cap_bit` over `targ_ns` (either inside
   `targ_ns` with cap, owner of an ancestor child of `wns` leading to `targ_ns`,
   or holds cap in an ancestor userns). */
static int ns_capable_userns_locked(int wns, const struct linux_cred *wcred,
                                    int targ_ns, int cap_bit) {
  int cur = targ_ns;
  for (int hops = 0; hops < 40 && cur >= 0 && cur < LINUX_NS_MAX_USER; hops++) {
    if (!g_user_ns[cur].active) return 0;
    if (cur == wns) return lcred_capable(wcred, cap_bit);
    if (cur == 0) return 0; /* reached init_user_ns without hitting wns */
    if (g_user_ns[cur].parent_id == wns &&
        g_user_ns[cur].owner_kuid == wcred->euid) {
      return 1;
    }
    cur = g_user_ns[cur].parent_id;
  }
  return 0;
}

int linux_compat_procfs_write(struct process *p, const char *path,
                              const void *buf, int size) {
  ns_init_once();
  if (!p || !path || !buf || size <= 0) return -EINVAL;
  struct process *tgt = 0;
  enum lns_proc_kind kind = ns_classify_proc(p, path, &tgt);
  if (kind == LNS_PROC_NONE) return -EINVAL;

  char kbuf[512];
  int copy = size < (int)sizeof(kbuf) - 1 ? size : (int)sizeof(kbuf) - 1;
  const uint8_t *ub = (const uint8_t *)buf;
  for (int i = 0; i < copy; i++) kbuf[i] = (char)ub[i];
  kbuf[copy] = '\0';

  if (kind == LNS_PROC_SYS_UNPRIV_USERNS || kind == LNS_PROC_SYS_MAX_USERNS) {
    if (!linux_ns_in_init_userns(p) || !linux_cred_capable(p, L_CAP_SYS_ADMIN))
      return -EPERM;
    int pos = 0;
    uint32_t val = 0;
    if (ns_parse_u32_span(kbuf, copy, &pos, &val) != 0) return -EINVAL;
    if (kind == LNS_PROC_SYS_UNPRIV_USERNS) {
      g_unprivileged_userns_clone = val ? 1u : 0u;
    } else {
      g_max_user_namespaces = val;
    }
    return size;
  }

  if (kind == LNS_PROC_STATUS || kind == LNS_PROC_SYS_YAMA_PTRACE) {
    return -EACCES;
  }

  if (kind == LNS_PROC_SETGROUPS) {
    struct linux_cred wcred;
    linux_cred_get_snapshot(p, &wcred);
    spinlock_acquire(&g_ns_lock);
    struct lns_task *wt = ns_ensure_locked(p);
    struct lns_task *tt = ns_ensure_locked(tgt);
    int wns = wt ? wt->user_ns_id : 0;
    int uid_ns = tt ? tt->user_ns_id : 0;
    int rc;
    if (uid_ns == 0) {
      rc = -EPERM;
    } else if (!ns_capable_userns_locked(wns, &wcred, uid_ns,
                                         L_CAP_SYS_ADMIN)) {
      /* Linux proc_setgroups_write: requires ns_capable(ns, CAP_SYS_ADMIN). */
      rc = -EPERM;
    } else {
      rc = lns_setgroups_write(&g_user_ns[uid_ns], kbuf, copy);
    }
    spinlock_release(&g_ns_lock);
    return rc < 0 ? rc : size;
  }

  if (kind == LNS_PROC_UID_MAP || kind == LNS_PROC_GID_MAP) {
    int is_gid = (kind == LNS_PROC_GID_MAP);
    struct linux_cred wcred;
    linux_cred_get_snapshot(p, &wcred);
    int cap_bit = is_gid ? L_CAP_SETGID : L_CAP_SETUID;

    spinlock_acquire(&g_ns_lock);
    struct lns_task *wt = ns_ensure_locked(p);
    struct lns_task *tt = ns_ensure_locked(tgt);
    int tns = tt ? tt->user_ns_id : 0;
    int wns = wt ? wt->user_ns_id : 0;
    if (tns == 0) {
      spinlock_release(&g_ns_lock);
      return -EPERM;
    }
    int pns = g_user_ns[tns].parent_id;
    /* Linux map_write: writer must hold CAP_SET{U,G}ID over tns (blocks
       unrelated unprivileged processes from writing /proc/<victim>/uid_map). */
    if (!ns_capable_userns_locked(wns, &wcred, tns, cap_bit)) {
      spinlock_release(&g_ns_lock);
      return -EPERM;
    }
    int has_cap_in_parent =
        ns_capable_userns_locked(wns, &wcred, pns, cap_bit);
    if (!has_cap_in_parent) {
      /* Unprivileged single-ID mapping (Linux new_idmap_permitted): writer
         must live in tns or pns and match the namespace owner's euid/egid. */
      if ((wns != tns && wns != pns) ||
          wcred.euid != g_user_ns[tns].owner_kuid ||
          (is_gid && wcred.egid != g_user_ns[tns].owner_kgid)) {
        spinlock_release(&g_ns_lock);
        return -EPERM;
      }
    }
    /* Writer's euid/egid in parent_ns coordinates. */
    uint32_t raw_id = is_gid ? wcred.egid : wcred.euid;
    uint32_t id_in_parent =
        (pns == 0) ? raw_id
                   : lns_map_from_host(is_gid ? &g_user_ns[pns].gid_map
                                              : &g_user_ns[pns].uid_map,
                                       raw_id, 0);
    int rc = lns_map_write(&g_user_ns[tns], &g_user_ns[pns], pns == 0, is_gid,
                           has_cap_in_parent, id_in_parent, kbuf, copy);
    spinlock_release(&g_ns_lock);
    return rc < 0 ? rc : size;
  }

  return -EINVAL;
}

/* ---- x86_64 Linux Syscalls: unshare(2), chroot(2), wait4(2) ------------- */
#if defined(__x86_64__) || defined(__aarch64__)

static int l_ns_ret(struct trap_frame *tf, int64_t v) {
  tf->regs[0] = (uint64_t)v;
  return 1;
}

static int l_ns_unshare(struct process *p, struct trap_frame *tf) {
  ns_init_once();
  if (!p) return l_ns_ret(tf, -EINVAL);
  uint64_t flags = l_arg(tf, 0);
  uint64_t supported = L_NS_CLONE_FS | L_NS_CLONE_FILES | L_NS_CLONE_SYSVSEM |
                       L_NS_CLONE_NEWUSER | L_NS_CLONE_NEWPID |
                       L_NS_CLONE_NEWNET;
  if (flags & ~supported) return l_ns_ret(tf, -EINVAL);
  if (flags == 0) return l_ns_ret(tf, 0);

  struct process *grp = process_group(p);
  int multithreaded = (grp && grp->live_threads > 1);
  if ((flags & L_NS_CLONE_NEWUSER) && multithreaded) {
    /* Linux refuses unshare(CLONE_NEWUSER) in a multi-threaded process. */
    return l_ns_ret(tf, -EINVAL);
  }

  int want_user = (flags & L_NS_CLONE_NEWUSER) != 0;
  int want_pid = (flags & L_NS_CLONE_NEWPID) != 0;
  int want_net = (flags & L_NS_CLONE_NEWNET) != 0;

  if (want_user) {
    int in_init = linux_ns_in_init_userns(p);
    if (!g_unprivileged_userns_clone &&
        !(in_init && linux_cred_capable(p, L_CAP_SYS_ADMIN))) {
      return l_ns_ret(tf, -EPERM);
    }
  }
  if ((want_pid || want_net) && !want_user) {
    if (!linux_cred_capable(p, L_CAP_SYS_ADMIN)) return l_ns_ret(tf, -EPERM);
  }

  struct linux_cred snap;
  linux_cred_get_snapshot(p, &snap);

  int new_user = -1, new_pid = -1, new_net = -1;
  int rc = 0;

  spinlock_acquire(&g_ns_lock);
  struct lns_task *t = ns_ensure_locked(p);
  if (!t) {
    spinlock_release(&g_ns_lock);
    return l_ns_ret(tf, -EINVAL);
  }
  int cur_user = t->user_ns_id;
  if (want_user) {
    new_user = ns_alloc_user_locked(cur_user, snap.euid, snap.egid);
    if (new_user < 0) {
      rc = new_user;
      goto out_err;
    }
    cur_user = new_user;
  }
  if (want_pid) {
    new_pid = ns_alloc_pid_locked(t->pid_ns_for_children, cur_user);
    if (new_pid < 0) {
      rc = new_pid;
      goto out_err;
    }
  }
  if (want_net) {
    new_net = ns_alloc_net_locked(cur_user);
    if (new_net < 0) {
      rc = new_net;
      goto out_err;
    }
  }

  /* Commit atomically. */
  if ((flags & L_NS_CLONE_FS) || want_user) {
    t->fs_group_id = 0;
  }
  if (new_user > 0) {
    int old = t->user_ns_id;
    t->user_ns_id = (int16_t)new_user;
    if (old > 0) ns_user_put_locked(old);
  }
  if (new_pid > 0) {
    /* Linux semantics: unshare(CLONE_NEWPID) changes pid_ns_for_children ONLY;
       caller keeps its own pid_ns_id and PID, and its NEXT child becomes PID 1
       in the new PID namespace! */
    int old_fc = t->pid_ns_for_children;
    t->pid_ns_for_children = (int16_t)new_pid;
    if (old_fc > 0 && old_fc != t->pid_ns_id) ns_pid_put_locked(old_fc);
  }
  if (new_net > 0) {
    int old = t->net_ns_id;
    t->net_ns_id = (int16_t)new_net;
    if (old > 0) ns_net_put_locked(old);
  }
  spinlock_release(&g_ns_lock);

  if (new_user > 0) {
    linux_cred_enter_userns(p);
  }
  return l_ns_ret(tf, 0);

out_err:
  if (new_net > 0) ns_net_put_locked(new_net);
  if (new_pid > 0) ns_pid_put_locked(new_pid);
  if (new_user > 0) ns_user_put_locked(new_user);
  spinlock_release(&g_ns_lock);
  return l_ns_ret(tf, rc);
}

static int l_ns_chroot(struct process *p, struct trap_frame *tf) {
  ns_init_once();
  if (!p) return l_ns_ret(tf, -EINVAL);
  if (!linux_cred_capable(p, L_CAP_SYS_CHROOT)) return l_ns_ret(tf, -EPERM);

  char upath[VFS_PATH_MAX];
  int r = l_copy_cstr(p, upath, l_arg(tf, 0), sizeof(upath));
  if (r != 0) return l_ns_ret(tf, r);
  if (upath[0] == '\0') return l_ns_ret(tf, -ENOENT);

  char host_abs[VFS_PATH_MAX];
  r = linux_ns_resolve_path(p, L_AT_FDCWD, upath, host_abs, sizeof(host_abs));
  if (r != 0) return l_ns_ret(tf, r);

  struct k_stat st;
  int err = 0;
  if (file_stat_path(p, host_abs, &st, &err) != 0)
    return l_ns_ret(tf, -(err ? err : ENOENT));
  if ((st.st_mode & K_S_IFMT) != K_S_IFDIR) return l_ns_ret(tf, -ENOTDIR);
  r = linux_cred_check_perm(p, &st, L_CRED_X_OK, 0);
  if (r != 0) return l_ns_ret(tf, r);

  struct process *grp = process_group(p);
  spinlock_acquire(&g_ns_lock);
  int cid = ns_alloc_chroot_locked(host_abs);
  if (cid < 0) {
    spinlock_release(&g_ns_lock);
    return l_ns_ret(tf, cid);
  }
  /* Update chroot on the group leader, all threads sharing this group, and
     any CLONE_FS peers sharing fs_struct (Chrome Credentials::DropFileSystemAccess). */
  int gpid = grp ? grp->pid : p->pid;
  struct lns_task *ct = ns_ensure_locked(p);
  struct lns_task *gt = (grp && grp != p) ? ns_ensure_locked(grp) : ct;
  uint32_t fg = (ct && ct->fs_group_id) ? ct->fs_group_id
                                        : (gt ? gt->fs_group_id : 0);
  for (int i = 1; i < MAX_PROCESSES; i++) {
    struct process *m = process_get_pcb(i);
    if (!m || m->state == PROC_STATE_FREE) continue;
    int match = (m->tgid == gpid || m->pid == gpid);
    if (!match && fg != 0) {
      if (g_ns_tasks[i].initialized &&
          g_ns_tasks[i].slot_seq == process_slot_seq(i) &&
          g_ns_tasks[i].fs_group_id == fg) {
        match = 1;
      } else if (m->tgid > 0 && m->tgid < MAX_PROCESSES &&
                 g_ns_tasks[m->tgid].initialized &&
                 g_ns_tasks[m->tgid].slot_seq == process_slot_seq(m->tgid) &&
                 g_ns_tasks[m->tgid].fs_group_id == fg) {
        match = 1;
      }
    }
    if (!match) continue;
    struct lns_task *mt = ns_ensure_locked(m);
    if (!mt) continue;
    int old = mt->chroot_id;
    mt->chroot_id = (int16_t)cid;
    if (cid > 0) g_chroots[cid].refcount++;
    if (old > 0) ns_chroot_put_locked(old);
  }
  /* Drop our initial allocation ref (transferred to group members above). */
  if (cid > 0) ns_chroot_put_locked(cid);
  spinlock_release(&g_ns_lock);
  return l_ns_ret(tf, 0);
}

/* wait4(pid, status, options, rusage): handles __WALL/__WCLONE/WCONTINUED flags
   and translates child PIDs across PID namespaces cleanly. */
#define L_WCONTINUED 0x00000008
#define L_WCLONE     0x80000000
#define L_WALL       0x40000000

static int l_ns_wait4(struct process *p, struct trap_frame *tf) {
  int want_vpid = (int)l_argi(tf, 0);
  int *ustatus = (int *)l_arg(tf, 1);
  int orig_opts = (int)l_argi(tf, 2);
  uint64_t urusage = l_arg(tf, 3);

  int allowed_opts = L_WNOHANG | L_WUNTRACED | L_WCONTINUED | L_WCLONE | L_WALL;
  if (orig_opts & ~allowed_opts) return l_ns_ret(tf, -EINVAL);
  int kern_opts = orig_opts & (L_WNOHANG | L_WUNTRACED);

  /* Fast path: root PID namespace uses native process_wait_args directly. */
  if (linux_ns_in_root_pidns(p)) {
    int rc = process_wait_args(tf, want_vpid, ustatus, kern_opts, urusage);
    return l_ns_ret(tf, rc);
  }

  /* Inside a child PID namespace: translate want_vpid -> host pid and
     reaped host pid -> vpid in caller's PID namespace. */
  int want_hpid = want_vpid;
  if (want_vpid > 0) {
    want_hpid = linux_ns_resolve_pid(p, want_vpid);
    if (want_hpid <= 0) return l_ns_ret(tf, -ECHILD);
  } else if (want_vpid < -1) {
    want_hpid = -1;
  }

  int rc = process_wait_args(tf, want_hpid, ustatus, kern_opts | L_WNOHANG,
                             urusage);
  if (rc > 0) {
    /* Translate reaped host PID -> vpid in caller's PID namespace! */
    struct process *ch = process_get_pcb(rc);
    int vpid = ch ? linux_ns_vpid_in_caller(p, ch) : rc;
    return l_ns_ret(tf, vpid > 0 ? vpid : rc);
  }
  if (rc < 0 || (orig_opts & L_WNOHANG)) {
    return l_ns_ret(tf, rc);
  }

  /* Blocking wait inside child PID ns: if a signal is pending return -EINTR,
     otherwise sleep briefly with a rewound syscall so we re-check without
     spinning and preserve exact vpid translation on reap. */
  if (linux_compat_sig_deliverable(p)) {
    return l_ns_ret(tf, -EINTR);
  }
  uint64_t fl = spinlock_acquire_irqsave(&proc_lock);
  if (p->state == PROC_STATE_EXITED || p->state == PROC_STATE_THREAD_DONE) {
    spinlock_release_irqrestore(&proc_lock, fl);
    return l_ns_ret(tf, -EINTR);
  }
  proc_set_deadline_us(p, timer_get_us() + 2000ULL);
  p->sig_park_kind = 2;
  p->sig_park_nr = L_SYS_wait4;
  p->state = PROC_STATE_BLOCKED;
  spinlock_release_irqrestore(&proc_lock, fl);
#ifdef __x86_64__
  if ((tf->cs & 3) == 3) tf->elr -= 2;
#else
  tf->elr -= 4;
#endif
  save_context(p, tf);
  schedule(tf, 0);
  return 1;
}

const struct l_sysent l_tab_ns[] = {
    {L_SYS_unshare, l_ns_unshare, "unshare"},
    {L_SYS_chroot, l_ns_chroot, "chroot"},
    {L_SYS_wait4, l_ns_wait4, "wait4"},
    L_SYSENT_END,
};

#endif /* __x86_64__ */
#endif /* !HOST_TEST */
