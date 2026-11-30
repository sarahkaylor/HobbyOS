/* src/user/hbrdp/tls.c — Self-signed ECDSA P-256 cert + mbedTLS 3.6.7 server. */
#include "tls.h"
#include "auth.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <mbedtls/ecp.h>
#include <mbedtls/error.h>
#include <mbedtls/oid.h>
#include <mbedtls/pk.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>

static mbedtls_x509_crt g_cert;
static mbedtls_pk_context g_key;
static int g_cert_loaded = 0;

static int tls_rng_cb(void *p_rng, unsigned char *output, size_t output_len) {
  (void)p_rng;
  return hbrdp_rand_bytes(output, output_len) == 0 ? 0 : -1;
}

int hbrdp_tls_bio_send(void *ctx, const unsigned char *buf, size_t len) {
  int fd = *(int *)ctx;
  ssize_t r = send(fd, buf, len, MSG_NOSIGNAL);
  if (r >= 0)
    return (int)r;
  if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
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

int hbrdp_tls_init(struct hbrdp_tls_server *srv) {
  memset(srv, 0, sizeof(*srv));
  mbedtls_ssl_config_init(&srv->conf);
  mbedtls_x509_crt_init(&g_cert);
  mbedtls_pk_init(&g_key);

  if (psa_crypto_init() != PSA_SUCCESS) {
    fprintf(stderr, "[hbrdpd] psa_crypto_init failed\n");
    return -1;
  }

  int rc = mbedtls_pk_setup(&g_key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY));
  if (rc != 0) {
    fprintf(stderr, "[hbrdpd] pk_setup failed: -0x%04x\n", -rc);
    return -1;
  }

  rc = mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(g_key),
                           tls_rng_cb, NULL);
  if (rc != 0) {
    fprintf(stderr, "[hbrdpd] ecp_gen_key failed: -0x%04x\n", -rc);
    return -1;
  }

  mbedtls_x509write_cert crt;
  mbedtls_x509write_crt_init(&crt);
  mbedtls_x509write_crt_set_version(&crt, MBEDTLS_X509_CRT_VERSION_3);
  mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);
  mbedtls_x509write_crt_set_subject_key(&crt, &g_key);
  mbedtls_x509write_crt_set_issuer_key(&crt, &g_key);

  rc = mbedtls_x509write_crt_set_subject_name(&crt, "CN=HobbyOS Remote Desktop,O=HobbyOS");
  if (rc == 0)
    rc = mbedtls_x509write_crt_set_issuer_name(&crt, "CN=HobbyOS Remote Desktop,O=HobbyOS");
  if (rc == 0) {
    uint8_t serial[16];
    if (hbrdp_rand_bytes(serial, sizeof(serial)) != 0) {
      mbedtls_x509write_crt_free(&crt);
      return -1;
    }
    serial[0] &= 0x7f; /* positive ASN.1 INTEGER */
    serial[0] |= 0x01;
    rc = mbedtls_x509write_crt_set_serial_raw(&crt, serial, sizeof(serial));
  }
  if (rc == 0)
    rc = mbedtls_x509write_crt_set_validity(&crt, "20200101000000", "20391231235959");
  if (rc == 0)
    rc = mbedtls_x509write_crt_set_basic_constraints(&crt, 0, -1);
  if (rc == 0)
    rc = mbedtls_x509write_crt_set_key_usage(&crt,
                                             MBEDTLS_X509_KU_DIGITAL_SIGNATURE |
                                             MBEDTLS_X509_KU_KEY_ENCIPHERMENT);

  /* Add SAN: DNS:localhost + IP:127.0.0.1 */
  if (rc == 0) {
    mbedtls_x509_san_list san_ip;
    mbedtls_x509_san_list san_dns;
    uint8_t ip4[4] = {127, 0, 0, 1};
    memset(&san_dns, 0, sizeof(san_dns));
    memset(&san_ip, 0, sizeof(san_ip));
    san_dns.node.type = MBEDTLS_X509_SAN_DNS_NAME;
    san_dns.node.san.unstructured_name.p = (unsigned char *)"localhost";
    san_dns.node.san.unstructured_name.len = 9;
    san_dns.next = &san_ip;
    san_ip.node.type = MBEDTLS_X509_SAN_IP_ADDRESS;
    san_ip.node.san.unstructured_name.p = ip4;
    san_ip.node.san.unstructured_name.len = 4;
    san_ip.next = NULL;
    (void)mbedtls_x509write_crt_set_subject_alternative_name(&crt, &san_dns);
  }

  unsigned char der_buf[4096];
  int der_len = -1;
  if (rc == 0) {
    der_len = mbedtls_x509write_crt_der(&crt, der_buf, sizeof(der_buf),
                                        tls_rng_cb, NULL);
  }
  mbedtls_x509write_crt_free(&crt);
  if (rc != 0 || der_len <= 0) {
    fprintf(stderr, "[hbrdpd] x509write_crt_der failed: rc=%d der_len=%d\n",
            rc, der_len);
    return -1;
  }

  /* DER is written at the end of der_buf. */
  const unsigned char *der_start = der_buf + sizeof(der_buf) - (size_t)der_len;
  rc = mbedtls_x509_crt_parse_der(&g_cert, der_start, (size_t)der_len);
  if (rc != 0) {
    fprintf(stderr, "[hbrdpd] x509_crt_parse_der failed: -0x%04x\n", -rc);
    return -1;
  }
  g_cert_loaded = 1;

  rc = mbedtls_ssl_config_defaults(&srv->conf,
                                   MBEDTLS_SSL_IS_SERVER,
                                   MBEDTLS_SSL_TRANSPORT_STREAM,
                                   MBEDTLS_SSL_PRESET_DEFAULT);
  if (rc != 0) {
    fprintf(stderr, "[hbrdpd] ssl_config_defaults failed: -0x%04x\n", -rc);
    return -1;
  }

  mbedtls_ssl_conf_rng(&srv->conf, tls_rng_cb, NULL);
  mbedtls_ssl_conf_min_tls_version(&srv->conf, MBEDTLS_SSL_VERSION_TLS1_2);
  mbedtls_ssl_conf_max_tls_version(&srv->conf, MBEDTLS_SSL_VERSION_TLS1_2);
  rc = mbedtls_ssl_conf_own_cert(&srv->conf, &g_cert, &g_key);
  if (rc != 0) {
    fprintf(stderr, "[hbrdpd] ssl_conf_own_cert failed: -0x%04x\n", -rc);
    return -1;
  }

  srv->ready = 1;
  return 0;
}

void hbrdp_tls_free(struct hbrdp_tls_server *srv) {
  if (srv) {
    mbedtls_ssl_config_free(&srv->conf);
    srv->ready = 0;
  }
  if (g_cert_loaded) {
    mbedtls_x509_crt_free(&g_cert);
    mbedtls_pk_free(&g_key);
    g_cert_loaded = 0;
  }
}
