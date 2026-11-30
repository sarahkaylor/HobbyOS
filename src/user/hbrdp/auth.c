/* src/user/hbrdp/auth.c — Persistent PBKDF2-SHA256 auth + session management.
 *
 * File format (Locked Contract B):
 *   v1:<username>:<32-hex-salt>:<64-hex-pbkdf2-sha256-100000>
 */
#define _GNU_SOURCE
#include "auth.h"
#include "proto.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/md.h>
#include <mbedtls/pkcs5.h>
#include <mbedtls/platform_util.h>

#define MAX_SESSIONS     64
#define SESSION_TTL_SEC  (24 * 3600)
#define MAX_THROTTLE_SLOTS 32
#define THROTTLE_FREE_ATTEMPTS 5
#define THROTTLE_MAX_BACKOFF_SEC 16

struct auth_session {
  int      active;
  char     sid[HBRDP_SID_HEX_LEN + 1];
  char     username[HBRDP_AUTH_MAX_USER + 1];
  int64_t  expires_mono_sec;
};

struct throttle_entry {
  int      used;
  char     peer[64];
  int      failures;
  int64_t  lock_until_mono_sec;
  int64_t  last_seen_mono_sec;
};

static pthread_mutex_t g_auth_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_rng_mu  = PTHREAD_MUTEX_INITIALIZER;

static mbedtls_entropy_context  g_entropy;
static mbedtls_ctr_drbg_context g_drbg;
static int g_rng_inited = 0;

static char g_db_path[512];
static int  g_initialized = 0;
static char g_user[HBRDP_AUTH_MAX_USER + 1];
static uint8_t g_salt[16];
static uint8_t g_hash[32];

static struct auth_session   g_sessions[MAX_SESSIONS];
static struct throttle_entry g_throttle[MAX_THROTTLE_SLOTS];

static int64_t mono_sec(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
    return 0;
  return (int64_t)ts.tv_sec;
}

static int hbrdp_entropy_poll_getrandom(void *data, unsigned char *output,
                                        size_t len, size_t *olen) {
  (void)data;
  size_t got = 0;
  while (got < len) {
#ifdef SYS_getrandom
    long r = syscall(SYS_getrandom, output + got, len - got, 0);
    if (r > 0) {
      got += (size_t)r;
      continue;
    }
    if (r < 0 && errno == EINTR)
      continue;
#endif
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0)
      return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
    ssize_t n = read(fd, output + got, len - got);
    close(fd);
    if (n <= 0)
      return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
    got += (size_t)n;
  }
  *olen = got;
  return 0;
}

static int ensure_rng_locked(void) {
  if (g_rng_inited)
    return 0;
  mbedtls_entropy_init(&g_entropy);
  mbedtls_ctr_drbg_init(&g_drbg);
  /* Register explicit getrandom+/dev/urandom strong source as fallback/primary. */
  mbedtls_entropy_add_source(&g_entropy, hbrdp_entropy_poll_getrandom, NULL,
                             32, MBEDTLS_ENTROPY_SOURCE_STRONG);
  const char *pers = "hbrdpd-auth-v1";
  int rc = mbedtls_ctr_drbg_seed(&g_drbg, mbedtls_entropy_func, &g_entropy,
                                 (const unsigned char *)pers, strlen(pers));
  if (rc != 0)
    return -1;
  g_rng_inited = 1;
  return 0;
}

int hbrdp_rand_bytes(uint8_t *out, size_t len) {
  pthread_mutex_lock(&g_rng_mu);
  int rc = ensure_rng_locked();
  if (rc == 0)
    rc = mbedtls_ctr_drbg_random(&g_drbg, out, len);
  pthread_mutex_unlock(&g_rng_mu);
  return rc == 0 ? 0 : -1;
}

int hbrdp_ct_memcmp(const void *a, const void *b, size_t len) {
  const volatile uint8_t *pa = (const volatile uint8_t *)a;
  const volatile uint8_t *pb = (const volatile uint8_t *)b;
  uint8_t diff = 0;
  for (size_t i = 0; i < len; i++)
    diff |= (uint8_t)(pa[i] ^ pb[i]);
  return diff != 0;
}

static void hex_encode(const uint8_t *in, size_t len, char *out) {
  static const char hex[] = "0123456789abcdef";
  for (size_t i = 0; i < len; i++) {
    out[i * 2]     = hex[(in[i] >> 4) & 0xF];
    out[i * 2 + 1] = hex[in[i] & 0xF];
  }
  out[len * 2] = '\0';
}

static int hex_val(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static int hex_decode(const char *in, size_t hex_len, uint8_t *out) {
  if (!in || (hex_len & 1u) != 0)
    return -1;
  for (size_t i = 0; i < hex_len / 2; i++) {
    int hi = hex_val(in[i * 2]);
    int lo = hex_val(in[i * 2 + 1]);
    if (hi < 0 || lo < 0)
      return -1;
    out[i] = (uint8_t)((hi << 4) | lo);
  }
  return 0;
}

static int valid_username(const char *u) {
  if (!u) return 0;
  size_t len = strlen(u);
  if (len == 0 || len > HBRDP_AUTH_MAX_USER)
    return 0;
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)u[i];
    if (!(isalnum(c) || c == '_' || c == '-' || c == '.'))
      return 0;
  }
  return 1;
}

static int valid_password(const char *p) {
  if (!p) return 0;
  size_t len = strlen(p);
  if (len == 0 || len > HBRDP_AUTH_MAX_PASS)
    return 0;
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)p[i];
    if (c < 0x20 || c == 0x7f)
      return 0;
  }
  return 1;
}

static int mkdir_p_parent(const char *file_path) {
  char tmp[512];
  size_t len = strlen(file_path);
  if (len == 0 || len >= sizeof(tmp))
    return -1;
  memcpy(tmp, file_path, len + 1);
  char *slash = strrchr(tmp, '/');
  if (!slash || slash == tmp)
    return 0;
  *slash = '\0';
  for (char *p = tmp + 1; *p; p++) {
    if (*p == '/') {
      *p = '\0';
      if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
        return -1;
      *p = '/';
    }
  }
  if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
    return -1;
  return 0;
}

static int parse_db_line(const char *line) {
  /* Expected: v1:<username>:<32-hex-salt>:<64-hex-hash> */
  if (strncmp(line, "v1:", 3) != 0)
    return -1;
  const char *u_start = line + 3;
  const char *c1 = strchr(u_start, ':');
  if (!c1) return -1;
  size_t u_len = (size_t)(c1 - u_start);
  if (u_len == 0 || u_len > HBRDP_AUTH_MAX_USER)
    return -1;

  char user[HBRDP_AUTH_MAX_USER + 1];
  memcpy(user, u_start, u_len);
  user[u_len] = '\0';
  if (!valid_username(user))
    return -1;

  const char *s_start = c1 + 1;
  const char *c2 = strchr(s_start, ':');
  if (!c2 || (size_t)(c2 - s_start) != HBRDP_SALT_HEX_LEN)
    return -1;

  const char *h_start = c2 + 1;
  size_t h_len = 0;
  while (h_start[h_len] && h_start[h_len] != '\n' && h_start[h_len] != '\r')
    h_len++;
  if (h_len != HBRDP_HASH_HEX_LEN)
    return -1;

  uint8_t salt[16], hash[32];
  if (hex_decode(s_start, HBRDP_SALT_HEX_LEN, salt) != 0)
    return -1;
  if (hex_decode(h_start, HBRDP_HASH_HEX_LEN, hash) != 0)
    return -1;

  memcpy(g_user, user, u_len + 1);
  memcpy(g_salt, salt, 16);
  memcpy(g_hash, hash, 32);
  g_initialized = 1;
  return 0;
}

static int compute_pbkdf2(const char *password, const uint8_t salt[16],
                          uint8_t out[32]) {
  return mbedtls_pkcs5_pbkdf2_hmac_ext(
      MBEDTLS_MD_SHA256,
      (const unsigned char *)password, strlen(password),
      salt, 16,
      HBRDP_PBKDF2_ITERS,
      32, out);
}

static int write_db_file(const char *user, const uint8_t salt[16],
                         const uint8_t hash[32]) {
  if (mkdir_p_parent(g_db_path) != 0)
    return -1;

  char salt_hex[HBRDP_SALT_HEX_LEN + 1];
  char hash_hex[HBRDP_HASH_HEX_LEN + 1];
  hex_encode(salt, 16, salt_hex);
  hex_encode(hash, 32, hash_hex);

  char line[256];
  int n = snprintf(line, sizeof(line), "v1:%s:%s:%s\n", user, salt_hex, hash_hex);
  if (n <= 0 || (size_t)n >= sizeof(line))
    return -1;

  char tmp_path[540];
  snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", g_db_path);
  int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
  int used_direct = 0;
  if (fd < 0) {
    fd = open(g_db_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
      return -1;
    used_direct = 1;
  }

  ssize_t off = 0;
  while (off < n) {
    ssize_t w = write(fd, line + off, (size_t)(n - off));
    if (w < 0) {
      if (errno == EINTR) continue;
      close(fd);
      if (!used_direct) unlink(tmp_path);
      return -1;
    }
    off += w;
  }
  (void)fsync(fd);
  close(fd);

  if (!used_direct) {
    if (rename(tmp_path, g_db_path) != 0) {
      unlink(tmp_path);
      /* Fallback: direct write if rename is unsupported on target FS. */
      fd = open(g_db_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
      if (fd < 0) return -1;
      ssize_t w = write(fd, line, (size_t)n);
      (void)fsync(fd);
      close(fd);
      if (w != n) return -1;
    }
  }
  return 0;
}

static int issue_session_locked(const char *username, char *sid_out,
                                size_t sid_cap) {
  if (!sid_out || sid_cap < HBRDP_SID_HEX_LEN + 1)
    return -1;
  uint8_t raw[32];
  if (hbrdp_rand_bytes(raw, sizeof(raw)) != 0)
    return -1;

  int64_t now = mono_sec();
  int slot = -1;
  int oldest_idx = 0;
  int64_t oldest_exp = INT64_MAX;
  for (int i = 0; i < MAX_SESSIONS; i++) {
    if (!g_sessions[i].active || g_sessions[i].expires_mono_sec <= now) {
      g_sessions[i].active = 0;
      if (slot < 0) slot = i;
    } else if (g_sessions[i].expires_mono_sec < oldest_exp) {
      oldest_exp = g_sessions[i].expires_mono_sec;
      oldest_idx = i;
    }
  }
  if (slot < 0)
    slot = oldest_idx;

  struct auth_session *s = &g_sessions[slot];
  s->active = 1;
  hex_encode(raw, sizeof(raw), s->sid);
  snprintf(s->username, sizeof(s->username), "%s", username);
  s->expires_mono_sec = now + SESSION_TTL_SEC;

  memcpy(sid_out, s->sid, HBRDP_SID_HEX_LEN + 1);
  mbedtls_platform_zeroize(raw, sizeof(raw));
  return 0;
}

static struct throttle_entry *get_throttle_locked(const char *peer_key,
                                                  int64_t now) {
  const char *key = (peer_key && peer_key[0]) ? peer_key : "global";
  int empty = -1;
  int lru = 0;
  int64_t lru_ts = INT64_MAX;
  for (int i = 0; i < MAX_THROTTLE_SLOTS; i++) {
    if (g_throttle[i].used && strncmp(g_throttle[i].peer, key,
                                      sizeof(g_throttle[i].peer) - 1) == 0) {
      g_throttle[i].last_seen_mono_sec = now;
      return &g_throttle[i];
    }
    if (!g_throttle[i].used && empty < 0)
      empty = i;
    if (g_throttle[i].used && g_throttle[i].last_seen_mono_sec < lru_ts) {
      lru_ts = g_throttle[i].last_seen_mono_sec;
      lru = i;
    }
  }
  struct throttle_entry *e = &g_throttle[empty >= 0 ? empty : lru];
  memset(e, 0, sizeof(*e));
  e->used = 1;
  snprintf(e->peer, sizeof(e->peer), "%s", key);
  e->last_seen_mono_sec = now;
  return e;
}

int hbrdp_auth_init(const char *db_path) {
  pthread_mutex_lock(&g_auth_mu);
  g_initialized = 0;
  memset(g_user, 0, sizeof(g_user));
  memset(g_salt, 0, sizeof(g_salt));
  memset(g_hash, 0, sizeof(g_hash));
  memset(g_sessions, 0, sizeof(g_sessions));
  memset(g_throttle, 0, sizeof(g_throttle));

  snprintf(g_db_path, sizeof(g_db_path), "%s",
           (db_path && db_path[0]) ? db_path : HBRDP_DEFAULT_AUTH_DB);

  pthread_mutex_lock(&g_rng_mu);
  int rng_rc = ensure_rng_locked();
  pthread_mutex_unlock(&g_rng_mu);
  if (rng_rc != 0) {
    pthread_mutex_unlock(&g_auth_mu);
    return -1;
  }

  FILE *f = fopen(g_db_path, "r");
  if (f) {
    char line[512];
    while (fgets(line, sizeof(line), f)) {
      if (line[0] == '#' || line[0] == '\n' || line[0] == '\r')
        continue;
      if (parse_db_line(line) == 0)
        break;
    }
    fclose(f);
  }
  pthread_mutex_unlock(&g_auth_mu);
  return 0;
}

void hbrdp_auth_shutdown(void) {
  pthread_mutex_lock(&g_auth_mu);
  mbedtls_platform_zeroize(g_salt, sizeof(g_salt));
  mbedtls_platform_zeroize(g_hash, sizeof(g_hash));
  mbedtls_platform_zeroize(g_sessions, sizeof(g_sessions));
  g_initialized = 0;
  pthread_mutex_unlock(&g_auth_mu);

  pthread_mutex_lock(&g_rng_mu);
  if (g_rng_inited) {
    mbedtls_ctr_drbg_free(&g_drbg);
    mbedtls_entropy_free(&g_entropy);
    g_rng_inited = 0;
  }
  pthread_mutex_unlock(&g_rng_mu);
}

int hbrdp_auth_is_initialized(void) {
  pthread_mutex_lock(&g_auth_mu);
  int v = g_initialized;
  pthread_mutex_unlock(&g_auth_mu);
  return v;
}

int hbrdp_auth_setup(const char *username, const char *password, char *sid_out,
                     size_t sid_cap) {
  if (!valid_username(username) || !valid_password(password))
    return HBRDP_AUTH_ERR_INVALID;

  pthread_mutex_lock(&g_auth_mu);
  if (g_initialized) {
    pthread_mutex_unlock(&g_auth_mu);
    return HBRDP_AUTH_ERR_EXISTS;
  }

  uint8_t salt[16], hash[32];
  if (hbrdp_rand_bytes(salt, sizeof(salt)) != 0 ||
      compute_pbkdf2(password, salt, hash) != 0) {
    pthread_mutex_unlock(&g_auth_mu);
    return HBRDP_AUTH_ERR_IO;
  }

  if (write_db_file(username, salt, hash) != 0) {
    mbedtls_platform_zeroize(hash, sizeof(hash));
    pthread_mutex_unlock(&g_auth_mu);
    return HBRDP_AUTH_ERR_IO;
  }

  snprintf(g_user, sizeof(g_user), "%s", username);
  memcpy(g_salt, salt, 16);
  memcpy(g_hash, hash, 32);
  g_initialized = 1;
  mbedtls_platform_zeroize(hash, sizeof(hash));

  int rc = issue_session_locked(g_user, sid_out, sid_cap);
  pthread_mutex_unlock(&g_auth_mu);
  return rc == 0 ? HBRDP_AUTH_OK : HBRDP_AUTH_ERR_IO;
}

int hbrdp_auth_login(const char *username, const char *password,
                     const char *peer_key, char *sid_out, size_t sid_cap,
                     int *retry_after_out) {
  if (retry_after_out) *retry_after_out = 0;
  if (!username || !password)
    return HBRDP_AUTH_ERR_DENIED;

  pthread_mutex_lock(&g_auth_mu);
  if (!g_initialized) {
    pthread_mutex_unlock(&g_auth_mu);
    return HBRDP_AUTH_ERR_DENIED;
  }

  int64_t now = mono_sec();
  struct throttle_entry *te = get_throttle_locked(peer_key, now);
  if (te->lock_until_mono_sec > now) {
    if (retry_after_out)
      *retry_after_out = (int)(te->lock_until_mono_sec - now);
    pthread_mutex_unlock(&g_auth_mu);
    return HBRDP_AUTH_ERR_THROTTLE;
  }

  /* Copy stored salt/hash/user locally so we can unlock during PBKDF2? No,
   * keep PBKDF2 under lock or local copy: local copy avoids blocking status
   * checks during 100k SHA-256 rounds. */
  char stored_user[HBRDP_AUTH_MAX_USER + 1];
  uint8_t salt[16], expected_hash[32];
  memcpy(stored_user, g_user, sizeof(stored_user));
  memcpy(salt, g_salt, 16);
  memcpy(expected_hash, g_hash, 32);
  pthread_mutex_unlock(&g_auth_mu);

  uint8_t cand_hash[32];
  int pb_rc = compute_pbkdf2(password, salt, cand_hash);

  /* Constant-time username comparison over fixed buffer length. */
  char cand_user[HBRDP_AUTH_MAX_USER + 1];
  memset(cand_user, 0, sizeof(cand_user));
  size_t ulen = strlen(username);
  if (ulen <= HBRDP_AUTH_MAX_USER)
    memcpy(cand_user, username, ulen);
  else
    cand_user[0] = (char)(stored_user[0] ^ 0xff); /* force mismatch */

  int user_bad = hbrdp_ct_memcmp(cand_user, stored_user, sizeof(stored_user));
  int hash_bad = (pb_rc != 0) ? 1 : hbrdp_ct_memcmp(cand_hash, expected_hash, 32);
  mbedtls_platform_zeroize(cand_hash, sizeof(cand_hash));
  mbedtls_platform_zeroize(expected_hash, sizeof(expected_hash));

  pthread_mutex_lock(&g_auth_mu);
  now = mono_sec();
  te = get_throttle_locked(peer_key, now);
  if (user_bad || hash_bad) {
    te->failures++;
    if (te->failures >= THROTTLE_FREE_ATTEMPTS) {
      int exp = te->failures - THROTTLE_FREE_ATTEMPTS;
      if (exp > 4) exp = 4;
      int delay = 1 << exp;
      if (delay > THROTTLE_MAX_BACKOFF_SEC) delay = THROTTLE_MAX_BACKOFF_SEC;
      te->lock_until_mono_sec = now + delay;
      if (retry_after_out) *retry_after_out = delay;
    }
    pthread_mutex_unlock(&g_auth_mu);
    return HBRDP_AUTH_ERR_DENIED;
  }

  te->failures = 0;
  te->lock_until_mono_sec = 0;
  int s_rc = issue_session_locked(stored_user, sid_out, sid_cap);
  pthread_mutex_unlock(&g_auth_mu);
  return s_rc == 0 ? HBRDP_AUTH_OK : HBRDP_AUTH_ERR_IO;
}

static int extract_sid_from_cookie(const char *cookie_hdr, char sid_out[HBRDP_SID_HEX_LEN + 1]) {
  if (!cookie_hdr) return 0;
  const char *p = cookie_hdr;
  size_t name_len = strlen(HBRDP_SESSION_COOKIE);
  while (*p) {
    while (*p == ' ' || *p == '\t' || *p == ';') p++;
    if (!*p) break;
    const char *eq = strchr(p, '=');
    const char *semi = strchr(p, ';');
    if (!semi) semi = p + strlen(p);
    if (eq && eq < semi && (size_t)(eq - p) == name_len &&
        strncmp(p, HBRDP_SESSION_COOKIE, name_len) == 0) {
      const char *val = eq + 1;
      size_t vlen = (size_t)(semi - val);
      while (vlen > 0 && (val[vlen - 1] == ' ' || val[vlen - 1] == '\t'))
        vlen--;
      if (vlen == HBRDP_SID_HEX_LEN) {
        for (size_t i = 0; i < vlen; i++) {
          if (hex_val(val[i]) < 0) return 0;
        }
        memcpy(sid_out, val, HBRDP_SID_HEX_LEN);
        sid_out[HBRDP_SID_HEX_LEN] = '\0';
        return 1;
      }
    }
    p = *semi ? semi + 1 : semi;
  }
  return 0;
}

int hbrdp_auth_check_cookie(const char *cookie_hdr, char *user_out,
                            size_t user_cap) {
  char sid[HBRDP_SID_HEX_LEN + 1];
  if (!extract_sid_from_cookie(cookie_hdr, sid))
    return 0;

  int64_t now = mono_sec();
  int authed = 0;

  pthread_mutex_lock(&g_auth_mu);
  for (int i = 0; i < MAX_SESSIONS; i++) {
    if (!g_sessions[i].active) continue;
    if (g_sessions[i].expires_mono_sec <= now) {
      g_sessions[i].active = 0;
      continue;
    }
    if (hbrdp_ct_memcmp(g_sessions[i].sid, sid, HBRDP_SID_HEX_LEN) == 0) {
      authed = 1;
      if (user_out && user_cap > 0)
        snprintf(user_out, user_cap, "%s", g_sessions[i].username);
      break;
    }
  }
  pthread_mutex_unlock(&g_auth_mu);
  mbedtls_platform_zeroize(sid, sizeof(sid));
  return authed;
}

void hbrdp_auth_logout_cookie(const char *cookie_hdr) {
  char sid[HBRDP_SID_HEX_LEN + 1];
  if (!extract_sid_from_cookie(cookie_hdr, sid))
    return;

  pthread_mutex_lock(&g_auth_mu);
  for (int i = 0; i < MAX_SESSIONS; i++) {
    if (g_sessions[i].active &&
        hbrdp_ct_memcmp(g_sessions[i].sid, sid, HBRDP_SID_HEX_LEN) == 0) {
      mbedtls_platform_zeroize(&g_sessions[i], sizeof(g_sessions[i]));
    }
  }
  pthread_mutex_unlock(&g_auth_mu);
  mbedtls_platform_zeroize(sid, sizeof(sid));
}
