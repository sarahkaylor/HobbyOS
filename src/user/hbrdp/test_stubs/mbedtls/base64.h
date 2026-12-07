/* Minimal mbedTLS base64 stub for standalone host tests of http_ws.c. */
#ifndef TEST_STUB_MBEDTLS_BASE64_H
#define TEST_STUB_MBEDTLS_BASE64_H
#include <stddef.h>

static inline int mbedtls_base64_encode(unsigned char *dst, size_t dlen,
                                        size_t *olen, const unsigned char *src,
                                        size_t slen) {
  static const char tbl[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  size_t out_n = ((slen + 2u) / 3u) * 4u;
  if (olen)
    *olen = out_n;
  if (!dst || dlen <= out_n)
    return -1;
  size_t o = 0;
  for (size_t i = 0; i < slen; i += 3u) {
    unsigned v = ((unsigned)src[i]) << 16;
    if (i + 1u < slen)
      v |= ((unsigned)src[i + 1u]) << 8;
    if (i + 2u < slen)
      v |= (unsigned)src[i + 2u];
    dst[o++] = (unsigned char)tbl[(v >> 18) & 63u];
    dst[o++] = (unsigned char)tbl[(v >> 12) & 63u];
    dst[o++] = (i + 1u < slen) ? (unsigned char)tbl[(v >> 6) & 63u] : '=';
    dst[o++] = (i + 2u < slen) ? (unsigned char)tbl[v & 63u] : '=';
  }
  dst[o] = '\0';
  return 0;
}
#endif
