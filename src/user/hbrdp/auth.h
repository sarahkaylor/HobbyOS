/* src/user/hbrdp/auth.h — Remote-only authentication, PBKDF2-SHA256, sessions. */
#ifndef HBRDP_AUTH_H
#define HBRDP_AUTH_H

#include <stddef.h>
#include <stdint.h>

#define HBRDP_AUTH_MAX_USER 64
#define HBRDP_AUTH_MAX_PASS 128

enum hbrdp_auth_rc {
  HBRDP_AUTH_OK          = 0,
  HBRDP_AUTH_ERR_INVALID = -1,
  HBRDP_AUTH_ERR_EXISTS  = -2,
  HBRDP_AUTH_ERR_DENIED  = -3,
  HBRDP_AUTH_ERR_THROTTLE = -4,
  HBRDP_AUTH_ERR_IO      = -5,
};

/* Initialize auth subsystem and load existing auth.db if present.
 * Returns 0 on success (even if auth.db does not exist yet), -1 on fatal error.
 */
int hbrdp_auth_init(const char *db_path);
void hbrdp_auth_shutdown(void);

/* CSPRNG bytes (thread-safe). */
int hbrdp_rand_bytes(uint8_t *out, size_t len);

/* Constant-time byte comparison (returns 0 if equal, non-zero otherwise). */
int hbrdp_ct_memcmp(const void *a, const void *b, size_t len);

/* Query initialization status (thread-safe). */
int hbrdp_auth_is_initialized(void);

/* First-run setup: fails with HBRDP_AUTH_ERR_EXISTS if already initialized,
 * HBRDP_AUTH_ERR_INVALID if username/password invalid, or HBRDP_AUTH_ERR_IO on
 * write failure. On success writes 64-hex NUL-terminated session ID to sid_out
 * (buffer >= 65 bytes).
 */
int hbrdp_auth_setup(const char *username, const char *password, char *sid_out,
                     size_t sid_cap);

/* Verify credentials (constant-time + brute-force throttle).
 * On HBRDP_AUTH_ERR_THROTTLE or DENIED, retry_after_out (if non-NULL) gets
 * remaining cooldown seconds. On OK, sid_out receives 64-hex session ID.
 */
int hbrdp_auth_login(const char *username, const char *password,
                     const char *peer_key, char *sid_out, size_t sid_cap,
                     int *retry_after_out);

/* Validate Cookie header value (looks for hbrdp_sid=<64-hex>).
 * Returns 1 if authenticated (and copies username into user_out if non-NULL),
 * 0 otherwise.
 */
int hbrdp_auth_check_cookie(const char *cookie_hdr, char *user_out,
                            size_t user_cap);

/* Revoke session found in Cookie header (no-op if absent/unknown). */
void hbrdp_auth_logout_cookie(const char *cookie_hdr);

#endif /* HBRDP_AUTH_H */
