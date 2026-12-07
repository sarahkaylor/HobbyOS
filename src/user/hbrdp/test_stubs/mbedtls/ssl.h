/* Minimal mbedTLS stub for standalone host tests of http_ws.c (HTTP/WS only). */
#ifndef TEST_STUB_MBEDTLS_SSL_H
#define TEST_STUB_MBEDTLS_SSL_H
#include <stddef.h>

#define MBEDTLS_ERR_SSL_WANT_READ (-0x6900)
#define MBEDTLS_ERR_SSL_WANT_WRITE (-0x6880)
#define MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY (-0x7880)

typedef struct {
  int dummy;
} mbedtls_ssl_config;

typedef struct {
  int dummy;
} mbedtls_ssl_context;

typedef int (*mbedtls_ssl_send_t)(void *, const unsigned char *, size_t);
typedef int (*mbedtls_ssl_recv_t)(void *, unsigned char *, size_t);

static inline void mbedtls_ssl_init(mbedtls_ssl_context *c) { (void)c; }
static inline void mbedtls_ssl_free(mbedtls_ssl_context *c) { (void)c; }
static inline int mbedtls_ssl_setup(mbedtls_ssl_context *c,
                                    const mbedtls_ssl_config *cfg) {
  (void)c;
  (void)cfg;
  return -1;
}
static inline void mbedtls_ssl_set_bio(mbedtls_ssl_context *c, void *bio,
                                       mbedtls_ssl_send_t s,
                                       mbedtls_ssl_recv_t r, void *rt) {
  (void)c;
  (void)bio;
  (void)s;
  (void)r;
  (void)rt;
}
static inline int mbedtls_ssl_handshake(mbedtls_ssl_context *c) {
  (void)c;
  return -1;
}
static inline int mbedtls_ssl_read(mbedtls_ssl_context *c, unsigned char *b,
                                   size_t l) {
  (void)c;
  (void)b;
  (void)l;
  return -1;
}
static inline int mbedtls_ssl_write(mbedtls_ssl_context *c,
                                    const unsigned char *b, size_t l) {
  (void)c;
  (void)b;
  (void)l;
  return -1;
}
static inline size_t mbedtls_ssl_get_bytes_avail(const mbedtls_ssl_context *c) {
  (void)c;
  return 0;
}
static inline int mbedtls_ssl_close_notify(mbedtls_ssl_context *c) {
  (void)c;
  return 0;
}
#endif
