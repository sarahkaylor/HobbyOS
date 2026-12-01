/* src/user/hbrdp/tls_prov.c — Persistent Local Root CA + dynamic-SAN leaf cert provisioning. */
#define _GNU_SOURCE
#include "tls_prov.h"
#include "auth.h"
#include "proto.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <mbedtls/asn1.h>
#include <mbedtls/ecp.h>
#include <mbedtls/oid.h>
#include <mbedtls/sha256.h>
#include <mbedtls/x509.h>
#include <psa/crypto.h>

#define CA_SUBJECT_DN   "CN=HobbyOS Remote Desktop Local CA,O=HobbyOS"
#define LEAF_SUBJECT_DN "CN=HobbyOS Remote Desktop,O=HobbyOS"

#define CA_VALID_DAYS       3650
#define LEAF_VALID_DAYS     395  /* +1 day backdate = 396 days <= 398d Chrome cap */
#define RENEW_MARGIN_DAYS   30
#define MIN_VALID_RTC_EPOCH 1704067200LL /* 2024-01-01T00:00:00Z */
#define FALLBACK_RTC_EPOCH  1767225600LL /* 2026-01-01T00:00:00Z */

#define MAX_SANS 64

struct san_item {
  int     type;        /* MBEDTLS_X509_SAN_DNS_NAME or MBEDTLS_X509_SAN_IP_ADDRESS */
  uint8_t raw[128];    /* ASCII DNS name or 4/16-byte raw IP */
  size_t  raw_len;
  char    display[144]; /* "DNS:foo" or "IP:1.2.3.4" */
};

struct san_set {
  struct san_item items[MAX_SANS];
  int             count;
};

static int prov_rng_cb(void *p_rng, unsigned char *output, size_t output_len) {
  (void)p_rng;
  return hbrdp_rand_bytes(output, output_len) == 0 ? 0 : -1;
}

static int ci_eq(const uint8_t *a, const uint8_t *b, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i]))
      return 0;
  }
  return 1;
}

static int valid_dns_label_str(const char *s) {
  if (!s || !s[0]) return 0;
  size_t len = strlen(s);
  if (len == 0 || len >= 120) return 0;
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)s[i];
    if (!(isalnum(c) || c == '-' || c == '.' || c == '*'))
      return 0;
  }
  return 1;
}

static void san_add_dns(struct san_set *set, const char *dns) {
  if (!set || set->count >= MAX_SANS || !valid_dns_label_str(dns))
    return;
  size_t len = strlen(dns);
  for (int i = 0; i < set->count; i++) {
    if (set->items[i].type == MBEDTLS_X509_SAN_DNS_NAME &&
        set->items[i].raw_len == len &&
        ci_eq(set->items[i].raw, (const uint8_t *)dns, len))
      return;
  }
  struct san_item *it = &set->items[set->count++];
  memset(it, 0, sizeof(*it));
  it->type = MBEDTLS_X509_SAN_DNS_NAME;
  memcpy(it->raw, dns, len);
  it->raw_len = len;
  snprintf(it->display, sizeof(it->display), "DNS:%s", dns);
}

static void san_add_ip(struct san_set *set, const uint8_t *bytes, size_t len) {
  if (!set || set->count >= MAX_SANS || !bytes || (len != 4 && len != 16))
    return;
  for (int i = 0; i < set->count; i++) {
    if (set->items[i].type == MBEDTLS_X509_SAN_IP_ADDRESS &&
        set->items[i].raw_len == len &&
        memcmp(set->items[i].raw, bytes, len) == 0)
      return;
  }
  char ip_str[INET6_ADDRSTRLEN] = {0};
  if (len == 4)
    inet_ntop(AF_INET, bytes, ip_str, sizeof(ip_str));
  else
    inet_ntop(AF_INET6, bytes, ip_str, sizeof(ip_str));
  struct san_item *it = &set->items[set->count++];
  memset(it, 0, sizeof(*it));
  it->type = MBEDTLS_X509_SAN_IP_ADDRESS;
  memcpy(it->raw, bytes, len);
  it->raw_len = len;
  snprintf(it->display, sizeof(it->display), "IP:%s", ip_str);
}

static void san_add_token(struct san_set *set, const char *tok) {
  if (!tok) return;
  while (*tok == ' ' || *tok == '\t') tok++;
  char buf[128];
  size_t n = strlen(tok);
  while (n > 0 && (tok[n - 1] == ' ' || tok[n - 1] == '\t' ||
                   tok[n - 1] == '\r' || tok[n - 1] == '\n'))
    n--;
  if (n == 0 || n >= sizeof(buf)) return;
  memcpy(buf, tok, n);
  buf[n] = '\0';

  const char *val = buf;
  if (strncasecmp(val, "IP:", 3) == 0) val += 3;
  else if (strncasecmp(val, "DNS:", 4) == 0) val += 4;

  uint8_t ip4[4];
  uint8_t ip6[16];
  if (inet_pton(AF_INET, val, ip4) == 1) {
    san_add_ip(set, ip4, 4);
  } else if (inet_pton(AF_INET6, val, ip6) == 1) {
    san_add_ip(set, ip6, 16);
  } else {
    san_add_dns(set, val);
  }
}

static void collect_local_sans(const struct hbrdp_tls_cfg *cfg,
                               struct san_set *set) {
  memset(set, 0, sizeof(*set));

  /* Always cover loopback DNS and IPv4/IPv6. */
  san_add_dns(set, "localhost");
  static const uint8_t lo4[4] = {127, 0, 0, 1};
  static const uint8_t lo6[16] = {0, 0, 0, 0, 0, 0, 0, 0,
                                  0, 0, 0, 0, 0, 0, 0, 1};
  san_add_ip(set, lo4, 4);
  san_add_ip(set, lo6, 16);

  /* Local hostname + <hostname>.local if unqualified. */
  char host[128] = {0};
  if (gethostname(host, sizeof(host) - 1) == 0 && host[0]) {
    host[sizeof(host) - 1] = '\0';
    san_add_dns(set, host);
    if (!strchr(host, '.') && strcasecmp(host, "localhost") != 0) {
      char mdns[140];
      snprintf(mdns, sizeof(mdns), "%s.local", host);
      san_add_dns(set, mdns);
    }
  }

  /* Active interface IPv4 & non-link-local IPv6 addresses via getifaddrs(). */
  struct ifaddrs *ifa = NULL;
  if (getifaddrs(&ifa) == 0 && ifa) {
    for (struct ifaddrs *p = ifa; p; p = p->ifa_next) {
      if (!p->ifa_addr) continue;
      if (p->ifa_addr->sa_family == AF_INET) {
        const struct sockaddr_in *sin = (const struct sockaddr_in *)p->ifa_addr;
        uint8_t ip4[4];
        memcpy(ip4, &sin->sin_addr, 4);
        if (ip4[0] == 0 && ip4[1] == 0 && ip4[2] == 0 && ip4[3] == 0)
          continue;
        san_add_ip(set, ip4, 4);
      } else if (p->ifa_addr->sa_family == AF_INET6) {
        const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)p->ifa_addr;
        const uint8_t *b = sin6->sin6_addr.s6_addr;
        int all_zero = 1;
        for (int i = 0; i < 16; i++) {
          if (b[i] != 0) { all_zero = 0; break; }
        }
        if (all_zero) continue;
        /* Skip link-local fe80::/10 (zone-scoped, not matched cleanly by browsers). */
        if (b[0] == 0xfe && (b[1] & 0xc0) == 0x80) continue;
        san_add_ip(set, b, 16);
      }
    }
    freeifaddrs(ifa);
  }

  /* User-supplied --tls-san values (comma-separated or repeated). */
  if (cfg) {
    for (int i = 0; i < cfg->extra_san_count && i < HBRDP_TLS_MAX_EXTRA_SANS; i++) {
      const char *s = cfg->extra_sans[i];
      if (!s || !s[0]) continue;
      char copy[512];
      snprintf(copy, sizeof(copy), "%s", s);
      char *save = NULL;
      char *tok = strtok_r(copy, ",", &save);
      while (tok) {
        san_add_token(set, tok);
        tok = strtok_r(NULL, ",", &save);
      }
    }
  }
}

static int mkdir_p_dir(const char *dir) {
  if (!dir || !dir[0]) return -1;
  char tmp[512];
  size_t len = strlen(dir);
  if (len >= sizeof(tmp)) return -1;
  memcpy(tmp, dir, len + 1);
  while (len > 1 && tmp[len - 1] == '/') {
    tmp[--len] = '\0';
  }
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

static char *read_file_text(const char *path, size_t *len_out) {
  if (len_out) *len_out = 0;
  int fd = open(path, O_RDONLY);
  if (fd < 0) return NULL;
  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > 262144) {
    close(fd);
    return NULL;
  }
  size_t sz = (size_t)st.st_size;
  char *buf = malloc(sz + 1);
  if (!buf) {
    close(fd);
    return NULL;
  }
  size_t got = 0;
  while (got < sz) {
    ssize_t r = read(fd, buf + got, sz - got);
    if (r < 0) {
      if (errno == EINTR) continue;
      free(buf);
      close(fd);
      return NULL;
    }
    if (r == 0) break;
    got += (size_t)r;
  }
  close(fd);
  buf[got] = '\0';
  if (len_out) *len_out = got;
  return buf;
}

static int write_file_atomic(const char *path, const void *data, size_t len,
                             mode_t mode) {
  char tmp_path[560];
  snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
  int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, mode);
  int direct = 0;
  if (fd < 0) {
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) return -1;
    direct = 1;
  }
  size_t off = 0;
  while (off < len) {
    ssize_t w = write(fd, (const uint8_t *)data + off, len - off);
    if (w < 0) {
      if (errno == EINTR) continue;
      close(fd);
      if (!direct) unlink(tmp_path);
      return -1;
    }
    off += (size_t)w;
  }
  (void)fsync(fd);
  close(fd);
  if (!direct) {
    if (rename(tmp_path, path) != 0) {
      unlink(tmp_path);
      fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
      if (fd < 0) return -1;
      ssize_t w = write(fd, data, len);
      (void)fsync(fd);
      close(fd);
      if (w != (ssize_t)len) return -1;
    }
  }
  return 0;
}

static void format_x509_time_str(time_t t, char out[16]) {
  struct tm tm_utc;
  gmtime_r(&t, &tm_utc);
  snprintf(out, 16, "%04d%02d%02d%02d%02d%02d",
           tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
           tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec);
}

static void format_iso_time(const mbedtls_x509_time *xt, char out[32]) {
  snprintf(out, 32, "%04d-%02d-%02dT%02d:%02d:%02dZ",
           xt->year, xt->mon, xt->day, xt->hour, xt->min, xt->sec);
}

static time_t x509_time_to_epoch(const mbedtls_x509_time *xt) {
  struct tm tm_utc;
  memset(&tm_utc, 0, sizeof(tm_utc));
  tm_utc.tm_year = xt->year - 1900;
  tm_utc.tm_mon = xt->mon - 1;
  tm_utc.tm_mday = xt->day;
  tm_utc.tm_hour = xt->hour;
  tm_utc.tm_min = xt->min;
  tm_utc.tm_sec = xt->sec;
  return timegm(&tm_utc);
}

static void format_crt_sha256(const mbedtls_x509_crt *crt, char out[96]) {
  out[0] = '\0';
  if (!crt || !crt->raw.p || crt->raw.len == 0) return;
  uint8_t digest[32];
  if (mbedtls_sha256(crt->raw.p, crt->raw.len, digest, 0) != 0)
    return;
  static const char hex[] = "0123456789ABCDEF";
  char *p = out;
  for (int i = 0; i < 32; i++) {
    if (i > 0) *p++ = ':';
    *p++ = hex[(digest[i] >> 4) & 0xF];
    *p++ = hex[digest[i] & 0xF];
  }
  *p = '\0';
}

static int crt_has_server_auth_eku(const mbedtls_x509_crt *crt) {
  const size_t oid_len = MBEDTLS_OID_SIZE(MBEDTLS_OID_SERVER_AUTH);
  for (const mbedtls_x509_sequence *cur = &crt->ext_key_usage; cur != NULL; cur = cur->next) {
    if (cur->buf.p && cur->buf.len == oid_len &&
        memcmp(cur->buf.p, MBEDTLS_OID_SERVER_AUTH, oid_len) == 0)
      return 1;
  }
  return 0;
}

static int crt_covers_sans(const mbedtls_x509_crt *crt, const struct san_set *want) {
  for (int i = 0; i < want->count; i++) {
    const struct san_item *it = &want->items[i];
    int found = 0;
    for (const mbedtls_x509_sequence *cur = &crt->subject_alt_names;
         cur != NULL; cur = cur->next) {
      if (!cur->buf.p || cur->buf.len == 0) continue;
      int tag = cur->buf.tag & (MBEDTLS_ASN1_TAG_CLASS_MASK | MBEDTLS_ASN1_TAG_VALUE_MASK);
      if (it->type == MBEDTLS_X509_SAN_DNS_NAME &&
          tag == (MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_X509_SAN_DNS_NAME)) {
        if (cur->buf.len == it->raw_len &&
            ci_eq(cur->buf.p, it->raw, it->raw_len)) {
          found = 1;
          break;
        }
      } else if (it->type == MBEDTLS_X509_SAN_IP_ADDRESS &&
                 tag == (MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_X509_SAN_IP_ADDRESS)) {
        if (cur->buf.len == it->raw_len &&
            memcmp(cur->buf.p, it->raw, it->raw_len) == 0) {
          found = 1;
          break;
        }
      }
    }
    if (!found)
      return 0;
  }
  return 1;
}

static int generate_ec_p256_key(mbedtls_pk_context *key) {
  mbedtls_pk_free(key);
  mbedtls_pk_init(key);
  int rc = mbedtls_pk_setup(key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY));
  if (rc != 0) return -1;
  rc = mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(*key),
                           prov_rng_cb, NULL);
  return rc == 0 ? 0 : -1;
}

static int issue_x509_pem(mbedtls_pk_context *subject_key,
                          mbedtls_pk_context *issuer_key,
                          const char *subject_dn,
                          const char *issuer_dn,
                          int is_ca,
                          time_t not_before,
                          time_t not_after,
                          const struct san_set *sans,
                          char *pem_out, size_t pem_cap) {
  mbedtls_x509write_cert crt;
  mbedtls_x509write_crt_init(&crt);
  mbedtls_x509write_crt_set_version(&crt, MBEDTLS_X509_CRT_VERSION_3);
  mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);
  mbedtls_x509write_crt_set_subject_key(&crt, subject_key);
  mbedtls_x509write_crt_set_issuer_key(&crt, issuer_key);

  int rc = mbedtls_x509write_crt_set_subject_name(&crt, subject_dn);
  if (rc == 0)
    rc = mbedtls_x509write_crt_set_issuer_name(&crt, issuer_dn);
  if (rc == 0) {
    uint8_t serial[16];
    if (hbrdp_rand_bytes(serial, sizeof(serial)) != 0) {
      mbedtls_x509write_crt_free(&crt);
      return -1;
    }
    serial[0] &= 0x7f; /* positive ASN.1 INTEGER */
    serial[0] |= 0x01; /* non-zero */
    rc = mbedtls_x509write_crt_set_serial_raw(&crt, serial, sizeof(serial));
  }
  if (rc == 0) {
    char nb_s[16], na_s[16];
    format_x509_time_str(not_before, nb_s);
    format_x509_time_str(not_after, na_s);
    rc = mbedtls_x509write_crt_set_validity(&crt, nb_s, na_s);
  }
  if (rc == 0)
    rc = mbedtls_x509write_crt_set_basic_constraints(&crt, is_ca ? 1 : 0,
                                                     is_ca ? 0 : -1);
  if (rc == 0)
    rc = mbedtls_x509write_crt_set_subject_key_identifier(&crt);
  if (rc == 0)
    rc = mbedtls_x509write_crt_set_authority_key_identifier(&crt);

  if (rc == 0) {
    unsigned int ku = is_ca
      ? (MBEDTLS_X509_KU_KEY_CERT_SIGN | MBEDTLS_X509_KU_CRL_SIGN)
      : MBEDTLS_X509_KU_DIGITAL_SIGNATURE;
    rc = mbedtls_x509write_crt_set_key_usage(&crt, ku);
  }

  if (rc == 0 && !is_ca) {
    mbedtls_asn1_sequence eku;
    memset(&eku, 0, sizeof(eku));
    eku.buf.tag = MBEDTLS_ASN1_OID;
    eku.buf.p = (unsigned char *)MBEDTLS_OID_SERVER_AUTH;
    eku.buf.len = MBEDTLS_OID_SIZE(MBEDTLS_OID_SERVER_AUTH);
    eku.next = NULL;
    rc = mbedtls_x509write_crt_set_ext_key_usage(&crt, &eku);
  }

  if (rc == 0 && !is_ca && sans && sans->count > 0) {
    mbedtls_x509_san_list nodes[MAX_SANS];
    memset(nodes, 0, sizeof(nodes));
    for (int i = 0; i < sans->count; i++) {
      nodes[i].node.type = sans->items[i].type;
      nodes[i].node.san.unstructured_name.p = (unsigned char *)sans->items[i].raw;
      nodes[i].node.san.unstructured_name.len = sans->items[i].raw_len;
      nodes[i].next = (i + 1 < sans->count) ? &nodes[i + 1] : NULL;
    }
    rc = mbedtls_x509write_crt_set_subject_alternative_name(&crt, &nodes[0]);
  }

  if (rc == 0) {
    rc = mbedtls_x509write_crt_pem(&crt, (unsigned char *)pem_out, pem_cap,
                                   prov_rng_cb, NULL);
  }
  mbedtls_x509write_crt_free(&crt);
  return rc == 0 ? 0 : -1;
}

static void json_append_escaped(char *dst, size_t cap, size_t *pos, const char *s) {
  for (; s && *s && *pos + 6 < cap; s++) {
    unsigned char c = (unsigned char)*s;
    if (c == '"' || c == '\\') {
      dst[(*pos)++] = '\\';
      dst[(*pos)++] = (char)c;
    } else if (c >= 0x20 && c < 0x7f) {
      dst[(*pos)++] = (char)c;
    }
  }
  if (*pos < cap) dst[*pos] = '\0';
}

static void build_info_json(struct hbrdp_tls_material *mat, uint16_t https_port) {
  size_t pos = 0;
  size_t cap = sizeof(mat->info_json);
  int n = snprintf(mat->info_json, cap,
                   "{\"enabled\":true,\"mode\":\"%s\",\"https_port\":%u,"
                   "\"ca_available\":%s,\"ca_download_url\":\"%s\","
                   "\"ca_sha256\":\"%s\",\"leaf_sha256\":\"%s\","
                   "\"not_before\":\"%s\",\"not_after\":\"%s\","
                   "\"sans\":[",
                   mat->mode,
                   (unsigned)https_port,
                   mat->ca_pem ? "true" : "false",
                   mat->ca_pem ? "/ca.crt" : "",
                   mat->ca_sha256,
                   mat->leaf_sha256,
                   mat->leaf_not_before,
                   mat->leaf_not_after);
  if (n < 0 || (size_t)n >= cap) {
    snprintf(mat->info_json, cap, "{\"enabled\":true,\"mode\":\"%s\",\"https_port\":%u}",
             mat->mode, (unsigned)https_port);
    return;
  }
  pos = (size_t)n;

  int first = 1;
  for (const mbedtls_x509_sequence *cur = &mat->cert_chain.subject_alt_names;
       cur != NULL; cur = cur->next) {
    if (!cur->buf.p || cur->buf.len == 0) continue;
    int tag = cur->buf.tag & (MBEDTLS_ASN1_TAG_CLASS_MASK | MBEDTLS_ASN1_TAG_VALUE_MASK);
    char label[160] = {0};
    if (tag == (MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_X509_SAN_DNS_NAME)) {
      size_t dl = cur->buf.len < 140 ? cur->buf.len : 140;
      snprintf(label, sizeof(label), "DNS:%.*s", (int)dl, (const char *)cur->buf.p);
    } else if (tag == (MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_X509_SAN_IP_ADDRESS)) {
      char ip_s[INET6_ADDRSTRLEN] = {0};
      if (cur->buf.len == 4)
        inet_ntop(AF_INET, cur->buf.p, ip_s, sizeof(ip_s));
      else if (cur->buf.len == 16)
        inet_ntop(AF_INET6, cur->buf.p, ip_s, sizeof(ip_s));
      if (ip_s[0])
        snprintf(label, sizeof(label), "IP:%s", ip_s);
    }
    if (!label[0]) continue;
    if (pos + strlen(label) + 8 >= cap) break;
    if (!first) mat->info_json[pos++] = ',';
    first = 0;
    mat->info_json[pos++] = '"';
    json_append_escaped(mat->info_json, cap, &pos, label);
    mat->info_json[pos++] = '"';
    mat->info_json[pos] = '\0';
  }

  if (pos + 3 < cap) {
    mat->info_json[pos++] = ']';
    mat->info_json[pos++] = '}';
    mat->info_json[pos] = '\0';
  }
}

static int provision_custom(const struct hbrdp_tls_cfg *cfg,
                            struct hbrdp_tls_material *out) {
  size_t cert_len = 0, key_len = 0;
  char *cert_pem = read_file_text(cfg->cert_path, &cert_len);
  char *key_pem = read_file_text(cfg->key_path, &key_len);
  if (!cert_pem || !key_pem) {
    fprintf(stderr, "[hbrdpd:tls] failed to read custom cert/key (%s, %s)\n",
            cfg->cert_path, cfg->key_path);
    free(cert_pem);
    free(key_pem);
    return -1;
  }

  int rc = mbedtls_x509_crt_parse(&out->cert_chain,
                                  (const unsigned char *)cert_pem, cert_len + 1);
  if (rc == 0) {
    rc = mbedtls_pk_parse_key(&out->leaf_key,
                              (const unsigned char *)key_pem, key_len + 1,
                              NULL, 0, prov_rng_cb, NULL);
  }
  if (rc == 0) {
    rc = mbedtls_pk_check_pair(&out->cert_chain.pk, &out->leaf_key,
                               prov_rng_cb, NULL);
  }
  free(cert_pem);
  free(key_pem);
  if (rc != 0) {
    fprintf(stderr, "[hbrdpd:tls] invalid custom cert/key pair (-0x%04x)\n", -rc);
    return -1;
  }

  if (cfg->ca_path && cfg->ca_path[0]) {
    size_t ca_len = 0;
    char *ca_pem = read_file_text(cfg->ca_path, &ca_len);
    if (ca_pem) {
      mbedtls_x509_crt ca_tmp;
      mbedtls_x509_crt_init(&ca_tmp);
      if (mbedtls_x509_crt_parse(&ca_tmp, (const unsigned char *)ca_pem,
                                 ca_len + 1) == 0) {
        out->ca_pem = ca_pem;
        out->ca_pem_len = ca_len;
        format_crt_sha256(&ca_tmp, out->ca_sha256);
      } else {
        free(ca_pem);
      }
      mbedtls_x509_crt_free(&ca_tmp);
    }
  }

  snprintf(out->mode, sizeof(out->mode), "custom");
  format_crt_sha256(&out->cert_chain, out->leaf_sha256);
  format_iso_time(&out->cert_chain.valid_from, out->leaf_not_before);
  format_iso_time(&out->cert_chain.valid_to, out->leaf_not_after);
  build_info_json(out, cfg->https_port);
  out->loaded = 1;
  return 0;
}

int hbrdp_tls_provision(const struct hbrdp_tls_cfg *cfg,
                        struct hbrdp_tls_material *out) {
  if (!out) return -1;
  memset(out, 0, sizeof(*out));
  mbedtls_x509_crt_init(&out->cert_chain);
  mbedtls_pk_init(&out->leaf_key);

  if (psa_crypto_init() != PSA_SUCCESS) {
    fprintf(stderr, "[hbrdpd:tls] psa_crypto_init failed\n");
    return -1;
  }

  /* Custom BYO certificate/key mode. */
  if (cfg && ((cfg->cert_path && cfg->cert_path[0]) ||
              (cfg->key_path && cfg->key_path[0]))) {
    if (!cfg->cert_path || !cfg->cert_path[0] ||
        !cfg->key_path || !cfg->key_path[0]) {
      fprintf(stderr, "[hbrdpd:tls] both --tls-cert and --tls-key are required\n");
      return -1;
    }
    return provision_custom(cfg, out);
  }

  const char *tls_dir = (cfg && cfg->tls_dir && cfg->tls_dir[0])
                          ? cfg->tls_dir
                          : HBRDP_DEFAULT_TLS_DIR;
  int persist = (mkdir_p_dir(tls_dir) == 0);
  if (!persist) {
    fprintf(stderr, "[hbrdpd:tls] WARN: cannot create %s (%s); using in-memory CA\n",
            tls_dir, strerror(errno));
  }

  time_t real_now = time(NULL);
  int rtc_valid = (real_now >= MIN_VALID_RTC_EPOCH);
  time_t now = rtc_valid ? real_now : (time_t)FALLBACK_RTC_EPOCH;

  struct san_set want_sans;
  collect_local_sans(cfg, &want_sans);

  char ca_crt_path[560] = {0}, ca_key_path[560] = {0};
  char srv_crt_path[560] = {0}, srv_key_path[560] = {0};
  if (persist) {
    snprintf(ca_crt_path, sizeof(ca_crt_path), "%s/ca.crt", tls_dir);
    snprintf(ca_key_path, sizeof(ca_key_path), "%s/ca.key", tls_dir);
    snprintf(srv_crt_path, sizeof(srv_crt_path), "%s/server.crt", tls_dir);
    snprintf(srv_key_path, sizeof(srv_key_path), "%s/server.key", tls_dir);
  }

  mbedtls_x509_crt ca_crt;
  mbedtls_pk_context ca_key;
  mbedtls_x509_crt_init(&ca_crt);
  mbedtls_pk_init(&ca_key);

  char *ca_pem = NULL;
  size_t ca_pem_len = 0;
  int have_ca = 0;

  /* 1. Try to load existing persistent Local Root CA. */
  if (persist) {
    size_t ck_len = 0;
    char *c_pem = read_file_text(ca_crt_path, &ca_pem_len);
    char *k_pem = read_file_text(ca_key_path, &ck_len);
    if (c_pem && k_pem) {
      if (mbedtls_x509_crt_parse(&ca_crt, (const unsigned char *)c_pem,
                                 ca_pem_len + 1) == 0 &&
          mbedtls_pk_parse_key(&ca_key, (const unsigned char *)k_pem,
                               ck_len + 1, NULL, 0, prov_rng_cb, NULL) == 0 &&
          mbedtls_pk_check_pair(&ca_crt.pk, &ca_key, prov_rng_cb, NULL) == 0) {
        time_t ca_exp = x509_time_to_epoch(&ca_crt.valid_to);
        if (!rtc_valid || ca_exp > now + (time_t)RENEW_MARGIN_DAYS * 86400) {
          ca_pem = c_pem;
          c_pem = NULL;
          have_ca = 1;
        }
      }
      if (!have_ca) {
        mbedtls_x509_crt_free(&ca_crt);
        mbedtls_pk_free(&ca_key);
        mbedtls_x509_crt_init(&ca_crt);
        mbedtls_pk_init(&ca_key);
      }
    }
    free(c_pem);
    free(k_pem);
  }

  /* 2. Generate Local Root CA if missing/expired. */
  if (!have_ca) {
    if (generate_ec_p256_key(&ca_key) != 0) {
      fprintf(stderr, "[hbrdpd:tls] failed to generate CA ECDSA P-256 key\n");
      goto fail;
    }
    char pem_buf[4096];
    char key_buf[2048];
    if (issue_x509_pem(&ca_key, &ca_key, CA_SUBJECT_DN, CA_SUBJECT_DN, 1,
                       now - 86400, now + (time_t)CA_VALID_DAYS * 86400,
                       NULL, pem_buf, sizeof(pem_buf)) != 0 ||
        mbedtls_pk_write_key_pem(&ca_key, (unsigned char *)key_buf,
                                 sizeof(key_buf)) != 0) {
      fprintf(stderr, "[hbrdpd:tls] failed to generate Local Root CA cert\n");
      goto fail;
    }
    ca_pem_len = strlen(pem_buf);
    ca_pem = malloc(ca_pem_len + 1);
    if (!ca_pem) goto fail;
    memcpy(ca_pem, pem_buf, ca_pem_len + 1);
    if (mbedtls_x509_crt_parse(&ca_crt, (const unsigned char *)ca_pem,
                               ca_pem_len + 1) != 0) {
      goto fail;
    }
    if (persist) {
      if (write_file_atomic(ca_key_path, key_buf, strlen(key_buf), 0600) != 0 ||
          write_file_atomic(ca_crt_path, ca_pem, ca_pem_len, 0644) != 0) {
        fprintf(stderr, "[hbrdpd:tls] WARN: failed persisting CA to %s (%s)\n",
                tls_dir, strerror(errno));
        persist = 0;
      } else {
        printf("[hbrdpd:tls] provisioned persistent Local Root CA in %s\n", tls_dir);
      }
    }
    memset(key_buf, 0, sizeof(key_buf));
  }

  /* 3. Try to reuse existing server leaf cert if signed by CA, fresh, EKU ok,
   *    and covers all currently detected SANs. */
  char *leaf_pem = NULL;
  size_t leaf_pem_len = 0;
  int have_leaf = 0;
  if (persist) {
    size_t sk_len = 0;
    char *s_pem = read_file_text(srv_crt_path, &leaf_pem_len);
    char *k_pem = read_file_text(srv_key_path, &sk_len);
    if (s_pem && k_pem) {
      mbedtls_x509_crt tmp_leaf;
      mbedtls_x509_crt_init(&tmp_leaf);
      if (mbedtls_x509_crt_parse(&tmp_leaf, (const unsigned char *)s_pem,
                                 leaf_pem_len + 1) == 0 &&
          mbedtls_pk_parse_key(&out->leaf_key, (const unsigned char *)k_pem,
                               sk_len + 1, NULL, 0, prov_rng_cb, NULL) == 0 &&
          mbedtls_pk_check_pair(&tmp_leaf.pk, &out->leaf_key,
                                prov_rng_cb, NULL) == 0) {
        uint32_t vflags = 0;
        (void)mbedtls_x509_crt_verify(&tmp_leaf, &ca_crt, NULL, NULL,
                                      &vflags, NULL, NULL);
        if (!rtc_valid)
          vflags &= ~(MBEDTLS_X509_BADCERT_FUTURE | MBEDTLS_X509_BADCERT_EXPIRED);
        time_t leaf_exp = x509_time_to_epoch(&tmp_leaf.valid_to);
        int fresh = !rtc_valid || (leaf_exp > now + (time_t)RENEW_MARGIN_DAYS * 86400);
        if (vflags == 0 && fresh &&
            crt_has_server_auth_eku(&tmp_leaf) &&
            crt_covers_sans(&tmp_leaf, &want_sans)) {
          leaf_pem = s_pem;
          s_pem = NULL;
          have_leaf = 1;
        }
      }
      mbedtls_x509_crt_free(&tmp_leaf);
      if (!have_leaf) {
        mbedtls_pk_free(&out->leaf_key);
        mbedtls_pk_init(&out->leaf_key);
      }
    }
    free(s_pem);
    free(k_pem);
  }

  /* 4. Issue/re-issue server leaf signed by the persistent CA when needed. */
  if (!have_leaf) {
    if (generate_ec_p256_key(&out->leaf_key) != 0) {
      fprintf(stderr, "[hbrdpd:tls] failed to generate leaf ECDSA P-256 key\n");
      goto fail;
    }
    char pem_buf[8192];
    char key_buf[2048];
    if (issue_x509_pem(&out->leaf_key, &ca_key, LEAF_SUBJECT_DN, CA_SUBJECT_DN, 0,
                       now - 86400, now + (time_t)LEAF_VALID_DAYS * 86400,
                       &want_sans, pem_buf, sizeof(pem_buf)) != 0 ||
        mbedtls_pk_write_key_pem(&out->leaf_key, (unsigned char *)key_buf,
                                 sizeof(key_buf)) != 0) {
      fprintf(stderr, "[hbrdpd:tls] failed to issue CA-signed leaf cert\n");
      goto fail;
    }
    leaf_pem_len = strlen(pem_buf);
    leaf_pem = malloc(leaf_pem_len + 1);
    if (!leaf_pem) goto fail;
    memcpy(leaf_pem, pem_buf, leaf_pem_len + 1);

    if (persist) {
      if (write_file_atomic(srv_key_path, key_buf, strlen(key_buf), 0600) != 0 ||
          write_file_atomic(srv_crt_path, leaf_pem, leaf_pem_len, 0644) != 0) {
        fprintf(stderr, "[hbrdpd:tls] WARN: failed persisting leaf to %s (%s)\n",
                tls_dir, strerror(errno));
      } else {
        printf("[hbrdpd:tls] issued leaf cert with %d SAN(s) in %s\n",
               want_sans.count, tls_dir);
      }
    }
    memset(key_buf, 0, sizeof(key_buf));
  }

  /* 5. Build TLS certificate chain: leaf -> CA. */
  if (mbedtls_x509_crt_parse(&out->cert_chain, (const unsigned char *)leaf_pem,
                             leaf_pem_len + 1) != 0 ||
      mbedtls_x509_crt_parse(&out->cert_chain, (const unsigned char *)ca_pem,
                             ca_pem_len + 1) != 0) {
    fprintf(stderr, "[hbrdpd:tls] failed parsing provisioned cert chain\n");
    free(leaf_pem);
    goto fail;
  }
  free(leaf_pem);

  out->ca_pem = ca_pem;
  out->ca_pem_len = ca_pem_len;
  snprintf(out->mode, sizeof(out->mode), "%s", persist ? "auto-ca" : "ephemeral");
  format_crt_sha256(&ca_crt, out->ca_sha256);
  format_crt_sha256(&out->cert_chain, out->leaf_sha256);
  format_iso_time(&out->cert_chain.valid_from, out->leaf_not_before);
  format_iso_time(&out->cert_chain.valid_to, out->leaf_not_after);
  build_info_json(out, cfg ? cfg->https_port : HBRDP_DEFAULT_HTTPS_PORT);
  out->loaded = 1;

  mbedtls_x509_crt_free(&ca_crt);
  mbedtls_pk_free(&ca_key);
  return 0;

fail:
  free(ca_pem);
  mbedtls_x509_crt_free(&ca_crt);
  mbedtls_pk_free(&ca_key);
  hbrdp_tls_material_free(out);
  return -1;
}

void hbrdp_tls_material_free(struct hbrdp_tls_material *mat) {
  if (!mat) return;
  mbedtls_x509_crt_free(&mat->cert_chain);
  mbedtls_pk_free(&mat->leaf_key);
  free(mat->ca_pem);
  memset(mat, 0, sizeof(*mat));
}
