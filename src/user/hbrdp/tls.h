/* src/user/hbrdp/tls.h — mbedTLS 3.6.7 TLS 1.2/1.3 server context for HTTPS/WSS. */
#ifndef HBRDP_TLS_H
#define HBRDP_TLS_H

#include "tls_prov.h"

#include <stddef.h>
#include <mbedtls/ssl.h>

struct hbrdp_tls_server {
  mbedtls_ssl_config        conf;
  struct hbrdp_tls_material mat;
  int                       ready;
};

int  hbrdp_tls_init(struct hbrdp_tls_server *srv, const struct hbrdp_tls_cfg *cfg);
void hbrdp_tls_free(struct hbrdp_tls_server *srv);

/* Read-only accessors for GET /ca.crt and GET /api/tls/info. */
const char *hbrdp_tls_get_ca_pem(const struct hbrdp_tls_server *srv, size_t *len_out);
const char *hbrdp_tls_get_info_json(const struct hbrdp_tls_server *srv);

/* Non-blocking BIO callbacks over a POSIX socket fd (errno=EAGAIN/EWOULDBLOCK
 * maps to MBEDTLS_ERR_SSL_WANT_READ / MBEDTLS_ERR_SSL_WANT_WRITE). */
int hbrdp_tls_bio_send(void *ctx, const unsigned char *buf, size_t len);
int hbrdp_tls_bio_recv(void *ctx, unsigned char *buf, size_t len);

#endif /* HBRDP_TLS_H */
