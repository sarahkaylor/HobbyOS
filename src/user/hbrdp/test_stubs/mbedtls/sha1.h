/* Minimal mbedTLS SHA-1 stub for standalone host tests of http_ws.c. */
#ifndef TEST_STUB_MBEDTLS_SHA1_H
#define TEST_STUB_MBEDTLS_SHA1_H
#include <stddef.h>
#include <stdint.h>

static inline int mbedtls_sha1(const unsigned char *in, size_t len,
                               unsigned char out[20]) {
  uint32_t h = 0x811c9dc5u;
  for (size_t i = 0; i < len; i++)
    h = (h ^ in[i]) * 0x01000193u;
  for (int i = 0; i < 20; i++)
    out[i] = (unsigned char)((h >> ((i & 3) * 8)) ^ (unsigned)i);
  return 0;
}
#endif
