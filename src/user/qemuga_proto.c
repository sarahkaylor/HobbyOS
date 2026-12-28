/* qemuga_proto.c — JSON parser, base64 and response builder for qemuga. */
#include "qemuga_proto.h"

#include <string.h>

#define JA_SIZE (192 * 1024)
#define JT_POOL 1024
#define JT_MAX_ITEMS 64
#define JT_MAX_DEPTH 16

static char ja[JA_SIZE];
static int ja_pos;
static struct jval jt_pool[JT_POOL];
static int jt_n;

static void *ja_alloc(int n) {
  ja_pos = (ja_pos + 7) & ~7;
  n = (n + 7) & ~7;
  if (n < 0 || ja_pos + n > JA_SIZE) return 0;
  void *p = &ja[ja_pos];
  ja_pos += n;
  return p;
}

struct jp {
  const char *s;
  int pos;
  int depth;
};

static void jp_ws(struct jp *p) {
  while (p->s[p->pos] == ' ' || p->s[p->pos] == '\t' ||
         p->s[p->pos] == '\n' || p->s[p->pos] == '\r')
    p->pos++;
}

static struct jval *jv_new(int type) {
  if (jt_n >= JT_POOL) return 0;
  struct jval *v = &jt_pool[jt_n++];
  memset(v, 0, sizeof *v);
  v->type = type;
  return v;
}

static int hex4(const char *s, unsigned *out) {
  unsigned v = 0;
  for (int i = 0; i < 4; i++) {
    char c = s[i];
    v <<= 4;
    if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
    else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
    else return 0;
  }
  *out = v;
  return 1;
}

static int utf8_put(char *out, int *n, int cap, unsigned cp) {
  if (cp < 0x80) {
    if (*n + 1 >= cap) return 0;
    out[(*n)++] = (char)cp;
  } else if (cp < 0x800) {
    if (*n + 2 >= cap) return 0;
    out[(*n)++] = (char)(0xC0 | (cp >> 6));
    out[(*n)++] = (char)(0x80 | (cp & 0x3F));
  } else {
    if (*n + 3 >= cap) return 0;
    out[(*n)++] = (char)(0xE0 | (cp >> 12));
    out[(*n)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[(*n)++] = (char)(0x80 | (cp & 0x3F));
  }
  return 1;
}

/* Parse a string starting at the opening quote; copies + unescapes into the
 * arena.  Returns the NUL-terminated string or NULL. */
static const char *jp_string(struct jp *p) {
  if (p->s[p->pos] != '"') return 0;
  p->pos++;
  int start = ja_pos;
  int outn = 0;
  int cap = JA_SIZE - start;
  if (cap < 2) return 0;
  char *out = &ja[start];
  while (p->s[p->pos] && p->s[p->pos] != '"') {
    unsigned char c = (unsigned char)p->s[p->pos++];
    if (c == '\\') {
      char e = p->s[p->pos++];
      if (!e) return 0;
      char lit = 0;
      if (e == '"' || e == '\\' || e == '/') lit = e;
      else if (e == 'b') lit = '\b';
      else if (e == 'f') lit = '\f';
      else if (e == 'n') lit = '\n';
      else if (e == 'r') lit = '\r';
      else if (e == 't') lit = '\t';
      else if (e == 'u') {
        unsigned cp = 0;
        if (!hex4(p->s + p->pos, &cp)) return 0;
        p->pos += 4;
        if (!utf8_put(out, &outn, cap, cp)) return 0;
        continue;
      } else {
        return 0;
      }
      if (outn + 1 >= cap) return 0;
      out[outn++] = lit;
    } else {
      if (outn + 1 >= cap) return 0;
      out[outn++] = (char)c;
    }
  }
  if (p->s[p->pos] != '"') return 0;
  p->pos++;
  out[outn] = '\0';
  ja_pos = start + outn + 1;
  return out;
}

static struct jval *jp_value(struct jp *p);

static struct jval *jp_number(struct jp *p) {
  int neg = 0;
  if (p->s[p->pos] == '-') {
    neg = 1;
    p->pos++;
  }
  if (p->s[p->pos] < '0' || p->s[p->pos] > '9') return 0;
  long long v = 0;
  while (p->s[p->pos] >= '0' && p->s[p->pos] <= '9') {
    int d = p->s[p->pos++] - '0';
    if (v > (9223372036854775807LL - d) / 10) return 0;
    v = v * 10 + d;
  }
  /* Ignore any fractional/exponent part for the integer fields QGA uses. */
  if (p->s[p->pos] == '.') {
    p->pos++;
    while (p->s[p->pos] >= '0' && p->s[p->pos] <= '9') p->pos++;
  }
  if (p->s[p->pos] == 'e' || p->s[p->pos] == 'E') {
    p->pos++;
    if (p->s[p->pos] == '+' || p->s[p->pos] == '-') p->pos++;
    while (p->s[p->pos] >= '0' && p->s[p->pos] <= '9') p->pos++;
  }
  struct jval *vj = jv_new(J_NUM);
  if (!vj) return 0;
  vj->num = neg ? -v : v;
  return vj;
}

static struct jval *jp_value(struct jp *p) {
  if (p->depth >= JT_MAX_DEPTH) return 0;
  jp_ws(p);
  char c = p->s[p->pos];
  if (c == '"') {
    const char *s = jp_string(p);
    if (!s) return 0;
    struct jval *v = jv_new(J_STR);
    if (!v) return 0;
    v->str = s;
    return v;
  }
  if (c == '{' || c == '[') {
    int isobj = (c == '{');
    char close = isobj ? '}' : ']';
    p->pos++;
    p->depth++;
    struct jval *v = jv_new(isobj ? J_OBJ : J_ARR);
    if (!v) return 0;
    struct jval *tmp_items[JT_MAX_ITEMS];
    const char *tmp_keys[JT_MAX_ITEMS];
    int n = 0;
    jp_ws(p);
    if (p->s[p->pos] == close) {
      p->pos++;
      p->depth--;
      return v;
    }
    for (;;) {
      const char *key = 0;
      if (isobj) {
        jp_ws(p);
        key = jp_string(p);
        if (!key) return 0;
        jp_ws(p);
        if (p->s[p->pos] != ':') return 0;
        p->pos++;
      }
      struct jval *child = jp_value(p);
      if (!child) return 0;
      if (n >= JT_MAX_ITEMS) return 0;
      tmp_items[n] = child;
      if (isobj) tmp_keys[n] = key;
      n++;
      jp_ws(p);
      if (p->s[p->pos] == ',') {
        p->pos++;
        continue;
      }
      if (p->s[p->pos] == close) {
        p->pos++;
        break;
      }
      return 0;
    }
    p->depth--;
    v->n = n;
    if (n > 0) {
      v->items = (struct jval **)ja_alloc((int)(sizeof(struct jval *) * (size_t)n));
      if (!v->items) return 0;
      for (int i = 0; i < n; i++) v->items[i] = tmp_items[i];
      if (isobj) {
        v->keys = (const char **)ja_alloc((int)(sizeof(const char *) * (size_t)n));
        if (!v->keys) return 0;
        for (int i = 0; i < n; i++) v->keys[i] = tmp_keys[i];
      }
    }
    return v;
  }
  if (c == 't' && !strncmp(p->s + p->pos, "true", 4)) {
    p->pos += 4;
    struct jval *v = jv_new(J_BOOL);
    if (v) v->boolean = 1;
    return v;
  }
  if (c == 'f' && !strncmp(p->s + p->pos, "false", 5)) {
    p->pos += 5;
    struct jval *v = jv_new(J_BOOL);
    if (v) v->boolean = 0;
    return v;
  }
  if (c == 'n' && !strncmp(p->s + p->pos, "null", 4)) {
    p->pos += 4;
    return jv_new(J_NULL);
  }
  if (c == '-' || (c >= '0' && c <= '9')) return jp_number(p);
  return 0;
}

int json_parse(const char *text, struct jval *out) {
  ja_pos = 0;
  jt_n = 0;
  if (!text || !out) return 0;
  struct jp p;
  p.s = text;
  p.pos = 0;
  p.depth = 0;
  struct jval *v = jp_value(&p);
  if (!v) return 0;
  jp_ws(&p);
  if (p.s[p.pos] != '\0') return 0;
  *out = *v;
  return 1;
}

struct jval *json_get(struct jval *obj, const char *key) {
  if (!obj || obj->type != J_OBJ || !key) return 0;
  for (int i = 0; i < obj->n; i++) {
    if (obj->keys[i] && strcmp(obj->keys[i], key) == 0) return obj->items[i];
  }
  return 0;
}

struct jval *json_at(struct jval *arr, int i) {
  if (!arr || arr->type != J_ARR || i < 0 || i >= arr->n) return 0;
  return arr->items[i];
}

/* ---- base64 ------------------------------------------------------------- */

static const char b64tab[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

int b64_encode(const unsigned char *in, int n, char *out, int cap) {
  int o = 0;
  for (int i = 0; i < n; i += 3) {
    unsigned v = (unsigned)in[i] << 16;
    int rem = n - i;
    if (rem > 1) v |= (unsigned)in[i + 1] << 8;
    if (rem > 2) v |= (unsigned)in[i + 2];
    if (o + 4 >= cap) return -1;
    out[o++] = b64tab[(v >> 18) & 63];
    out[o++] = b64tab[(v >> 12) & 63];
    out[o++] = rem > 1 ? b64tab[(v >> 6) & 63] : '=';
    out[o++] = rem > 2 ? b64tab[v & 63] : '=';
  }
  if (o < cap) out[o] = '\0';
  return o;
}

static int b64val(int c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

int b64_decode(const char *in, int n, unsigned char *out, int cap) {
  int o = 0;
  int quad[4], qn = 0;
  for (int i = 0; i < n; i++) {
    int c = (unsigned char)in[i];
    if (c == '\n' || c == '\r' || c == ' ' || c == '\t') continue;
    if (c == '=') {
      quad[qn++] = -2;
    } else {
      int v = b64val(c);
      if (v < 0) return -1;
      quad[qn++] = v;
    }
    if (qn == 4) {
      if (quad[0] < 0 || quad[1] < 0) return -1;
      if (o >= cap) return -1;
      out[o++] = (unsigned char)((quad[0] << 2) | (quad[1] >> 4));
      if (quad[2] != -2) {
        if (quad[2] < 0) return -1;
        if (o >= cap) return -1;
        out[o++] = (unsigned char)(((quad[1] & 15) << 4) | (quad[2] >> 2));
        if (quad[3] != -2) {
          if (quad[3] < 0) return -1;
          if (o >= cap) return -1;
          out[o++] = (unsigned char)(((quad[2] & 3) << 6) | quad[3]);
        }
      }
      qn = 0;
    }
  }
  if (qn != 0) return -1;
  return o;
}

/* ---- response builder --------------------------------------------------- */

void sb_reset(struct sbuf *b, char *buf, int cap) {
  b->p = buf;
  b->cap = cap;
  b->len = 0;
  b->ovf = 0;
  if (cap > 0) buf[0] = '\0';
}

void sb_putc(struct sbuf *b, char c) {
  if (b->len + 1 >= b->cap) {
    b->ovf = 1;
    return;
  }
  b->p[b->len++] = c;
  b->p[b->len] = '\0';
}

void sb_puts(struct sbuf *b, const char *s) {
  if (!s) s = "";
  while (*s) sb_putc(b, *s++);
}

void sb_putll(struct sbuf *b, long long v) {
  char tmp[32];
  int n = 0;
  unsigned long long u;
  if (v < 0) {
    sb_putc(b, '-');
    u = (unsigned long long)(-(v + 1)) + 1ull;
  } else {
    u = (unsigned long long)v;
  }
  if (u == 0) {
    sb_putc(b, '0');
    return;
  }
  while (u) {
    tmp[n++] = (char)('0' + (u % 10u));
    u /= 10u;
  }
  while (n > 0) sb_putc(b, tmp[--n]);
}

void sb_putbool(struct sbuf *b, int v) { sb_puts(b, v ? "true" : "false"); }

void sb_json_str(struct sbuf *b, const char *s) {
  if (!s) s = "";
  sb_putc(b, '"');
  for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
    unsigned char c = *p;
    if (c == '"') sb_puts(b, "\\\"");
    else if (c == '\\') sb_puts(b, "\\\\");
    else if (c == '\n') sb_puts(b, "\\n");
    else if (c == '\r') sb_puts(b, "\\r");
    else if (c == '\t') sb_puts(b, "\\t");
    else if (c == '\b') sb_puts(b, "\\b");
    else if (c == '\f') sb_puts(b, "\\f");
    else if (c < 0x20) {
      char hex[] = "0123456789abcdef";
      sb_puts(b, "\\u00");
      sb_putc(b, hex[(c >> 4) & 15]);
      sb_putc(b, hex[c & 15]);
    } else {
      sb_putc(b, (char)c);
    }
  }
  sb_putc(b, '"');
}

void sb_b64(struct sbuf *b, const unsigned char *data, int n) {
  static const char tab[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  for (int i = 0; i < n; i += 3) {
    unsigned v = (unsigned)data[i] << 16;
    int rem = n - i;
    if (rem > 1) v |= (unsigned)data[i + 1] << 8;
    if (rem > 2) v |= (unsigned)data[i + 2];
    sb_putc(b, tab[(v >> 18) & 63]);
    sb_putc(b, tab[(v >> 12) & 63]);
    sb_putc(b, rem > 1 ? tab[(v >> 6) & 63] : '=');
    sb_putc(b, rem > 2 ? tab[v & 63] : '=');
  }
}
