/* src/user/hbrdp/tls.c — Persistent CA/leaf ECDSA P-256 + mbedTLS 3.6.7 TLS 1.2/1.3 server. */
#include "tls.h"
#include "auth.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

static int tls_rng_cb(void *p_rng, unsigned char *output, size_t output_len) {
  (void)p_rng;
  return hbrdp_rand_bytes(output, output_len) == 0 ? 0 : -1;
}

int hbrdp_tls_bio_send(void *ctx, const unsigned char *buf, size_t len) {
  int fd = *(int *)ctx;
  ssize_t r = send(fd, buf, len, MSG_NOSIGNAL);
  if (r >= 0)
    return (int)r;
  if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ||
      errno == ENOBUFS)
    return MBEDTLS_ERR_SSL_WANT_WRITE;
  return -1;
}

int hbrdp_tls_bio_recv(void *ctx, unsigned char *buf, size_t len) {
  int fd = *(int *)ctx;
  ssize_t r = recv(fd, buf, len, 0);
  if (r >= 0)
    return (int)r;
  if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
    return MBEDTLS_ERR_SSL_WANT_READ;
  return -1;
}

int hbrdp_tls_init(struct hbrdp_tls_server *srv, const struct hbrdp_tls_cfg *cfg) {
  memset(srv, 0, sizeof(*srv));
  mbedtls_ssl_config_init(&srv->conf);

  if (hbrdp_tls_provision(cfg, &srv->mat) != 0)
    return -1;

  int rc = mbedtls_ssl_config_defaults(&srv->conf,
                                       MBEDTLS_SSL_IS_SERVER,
                                       MBEDTLS_SSL_TRANSPORT_STREAM,
                                       MBEDTLS_SSL_PRESET_DEFAULT);
  if (rc != 0) {
    fprintf(stderr, "[hbrdpd:tls] ssl_config_defaults failed: -0x%04x\n", -rc);
    hbrdp_tls_free(srv);
    return -1;
  }

  mbedtls_ssl_conf_rng(&srv->conf, tls_rng_cb, NULL);
  mbedtls_ssl_conf_min_tls_version(&srv->conf, MBEDTLS_SSL_VERSION_TLS1_2);
  mbedtls_ssl_conf_max_tls_version(&srv->conf, MBEDTLS_SSL_VERSION_TLS1_3);

  rc = mbedtls_ssl_conf_own_cert(&srv->conf, &srv->mat.cert_chain,
                                 &srv->mat.leaf_key);
  if (rc != 0) {
    fprintf(stderr, "[hbrdpd:tls] ssl_conf_own_cert failed: -0x%04x\n", -rc);
    hbrdp_tls_free(srv);
    return -1;
  }

  srv->ready = 1;
  return 0;
}

void hbrdp_tls_free(struct hbrdp_tls_server *srv) {
  if (!srv) return;
  mbedtls_ssl_config_free(&srv->conf);
  hbrdp_tls_material_free(&srv->mat);
  srv->ready = 0;
}

const char *hbrdp_tls_get_ca_pem(const struct hbrdp_tls_server *srv, size_t *len_out) {
  if (len_out) *len_out = 0;
  if (!srv || !srv->ready || !srv->mat.ca_pem)
    return NULL;
  if (len_out) *len_out = srv->mat.ca_pem_len;
  return srv->mat.ca_pem;
}

const char *hbrdp_tls_get_info_json(const struct hbrdp_tls_server *srv) {
  if (!srv || !srv->ready)
    return "{\"mode\":\"disabled\",\"ca_available\":false,\"sans\":[]}";
  return srv->mat.info_json;
}
