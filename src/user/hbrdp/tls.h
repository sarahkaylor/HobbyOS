/* src/user/hbrdp/tls.h — mbedTLS self-signed TLS server context for HTTPS/WSS. */
#ifndef HBRDP_TLS_H
#define HBRDP_TLS_H

#include <mbedtls/ssl.h>

struct hbrdp_tls_server {
  mbedtls_ssl_config conf;
  int                ready;
};

int  hbrdp_tls_init(struct hbrdp_tls_server *srv);
void hbrdp_tls_free(struct hbrdp_tls_server *srv);

/* Non-blocking BIO callbacks over a POSIX socket fd (errno=EAGAIN/EWOULDBLOCK
 * maps to MBEDTLS_ERR_SSL_WANT_READ / MBEDTLS_ERR_SSL_WANT_WRITE). */
int hbrdp_tls_bio_send(void *ctx, const unsigned char *buf, size_t len);
int hbrdp_tls_bio_recv(void *ctx, unsigned char *buf, size_t len);

#endif /* HBRDP_TLS_H */
