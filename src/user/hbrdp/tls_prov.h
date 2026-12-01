/* src/user/hbrdp/tls_prov.h — Persistent Local Root CA + dynamic-SAN leaf cert provisioning.
 *
 * Generates and persists an ECDSA P-256 Local Root CA (ca.crt / ca.key) and a
 * CA-signed server leaf certificate (server.crt / server.key) with:
 *   - Chrome-compliant BasicConstraints, KeyUsage, EKU (serverAuth), SKI/AKI
 *   - Leaf validity <= 396 days (strictly <= 398-day Chrome limit)
 *   - Dynamic SANs covering localhost, 127.0.0.1, ::1, hostname, detected local
 *     IPv4/IPv6 interface addresses (via getifaddrs()), and --tls-san overrides
 *   - Automatic leaf re-issuance on IP/SAN change or approaching expiry while
 *     keeping the trusted Local Root CA stable across reboots
 *   - Optional bring-your-own --tls-cert / --tls-key / --tls-ca support
 */
#ifndef HBRDP_TLS_PROV_H
#define HBRDP_TLS_PROV_H

#include <stddef.h>
#include <stdint.h>

#include <mbedtls/pk.h>
#include <mbedtls/x509_crt.h>

#define HBRDP_TLS_MAX_EXTRA_SANS 16

struct hbrdp_tls_cfg {
  const char *tls_dir;    /* persistent CA/leaf dir (default /EXT/hbrdp/certs) */
  const char *cert_path;  /* optional BYO server cert/chain PEM */
  const char *key_path;   /* optional BYO server private key PEM */
  const char *ca_path;    /* optional BYO CA PEM to serve at /ca.crt */
  const char *extra_sans[HBRDP_TLS_MAX_EXTRA_SANS];
  int         extra_san_count;
  uint16_t    https_port; /* reported in /api/tls/info */
};

struct hbrdp_tls_material {
  mbedtls_x509_crt   cert_chain; /* leaf -> CA chain served in TLS handshake */
  mbedtls_pk_context leaf_key;
  char              *ca_pem;     /* NUL-terminated PEM for GET /ca.crt (or NULL) */
  size_t             ca_pem_len;
  char               mode[16];   /* "auto-ca", "custom", or "ephemeral" */
  char               ca_sha256[96];
  char               leaf_sha256[96];
  char               leaf_not_before[32];
  char               leaf_not_after[32];
  char               info_json[2048];
  int                loaded;
};

int  hbrdp_tls_provision(const struct hbrdp_tls_cfg *cfg,
                         struct hbrdp_tls_material *out);
void hbrdp_tls_material_free(struct hbrdp_tls_material *mat);

#endif /* HBRDP_TLS_PROV_H */
