/* qemuga_proto.h — small JSON/base64 helpers for the HobbyOS guest agent.
 * Pure C (no OS calls) so src/host/qemuga_test.c can exercise it natively. */
#ifndef QEMUGA_PROTO_H
#define QEMUGA_PROTO_H

#include <stddef.h>

enum {
  J_NULL = 0,
  J_BOOL,
  J_NUM,
  J_STR,
  J_ARR,
  J_OBJ
};

struct jval {
  int type;
  long long num;
  int boolean;
  const char *str;
  struct jval **items;
  const char **keys;
  int n;
};

/* Reset the (single-threaded) parse arena and parse one JSON value.
 * Returns 1 on success, 0 on malformed input/overflow. */
int json_parse(const char *text, struct jval *out);
struct jval *json_get(struct jval *obj, const char *key);
struct jval *json_at(struct jval *arr, int i);

/* Base64 (standard alphabet, '=' padding).  encode returns chars written or
 * -1 when cap is too small; decode returns bytes written or -1. */
int b64_encode(const unsigned char *in, int n, char *out, int cap);
int b64_decode(const char *in, int n, unsigned char *out, int cap);

/* Response builder. */
struct sbuf {
  char *p;
  int cap;
  int len;
  int ovf;
};
void sb_reset(struct sbuf *b, char *buf, int cap);
void sb_putc(struct sbuf *b, char c);
void sb_puts(struct sbuf *b, const char *s);
void sb_putll(struct sbuf *b, long long v);
void sb_putbool(struct sbuf *b, int v);
void sb_json_str(struct sbuf *b, const char *s);
void sb_b64(struct sbuf *b, const unsigned char *data, int n);

#endif /* QEMUGA_PROTO_H */
