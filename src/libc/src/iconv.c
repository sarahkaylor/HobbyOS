/*
 * iconv.c — the HobbyOS built-in character-set converter (see iconv.h).
 *
 * Deliberately small: decode the input charset to Unicode scalar values,
 * encode them into the output charset, one at a time.  The charsets are
 * the ones a C-locale HobbyOS process can plausibly name; anything else
 * is rejected at iconv_open() rather than silently mangled.
 *
 * Error protocol is POSIX: invalid input -> EILSEQ, incomplete multibyte
 * sequence -> EINVAL, not enough output room -> E2BIG; the caller's
 * pointers and counts are advanced past what was converted.  A call with
 * inbuf == NULL resets the descriptor and returns 0.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <iconv.h>

#ifdef HOST_TEST
#define HB_NAME(name) hb_##name
#else
#define HB_NAME(name) name
#endif

enum hb_cs {
  HB_CS_INVALID = 0,
  HB_CS_UTF8,
  HB_CS_ASCII,
  HB_CS_LATIN1,
  HB_CS_UTF16,      /* BOM-aware */
  HB_CS_UTF16LE,
  HB_CS_UTF16BE,
  HB_CS_UCS4,       /* native endianness */
  HB_CS_UCS4LE,
  HB_CS_UCS4BE,
  HB_CS_WCHAR
};

struct hb_iconv {
  enum hb_cs to, from;
  int started;          /* a conversion has begun (BOM state) */
  int be;               /* effective byte order for UTF-16/UCS-4 */
};

static void hb_cs_name(const char *name, char *out, size_t cap) {
  size_t j = 0;
  if (!name) { out[0] = 0; return; }
  while (*name == ' ' || *name == '\t') name++;
  while (*name && *name != '/' && j + 1 < cap) {
    char c = *name++;
    if (c == '-' || c == '_' || c == ' ') continue;
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    out[j++] = c;
  }
  out[j] = 0;
}

static enum hb_cs hb_cs_parse(const char *name) {
  char n[32];
  hb_cs_name(name, n, sizeof n);
  if (!strcmp(n, "UTF8")) return HB_CS_UTF8;
  if (!strcmp(n, "ASCII") || !strcmp(n, "ANSIX3.4-1968") ||
      !strcmp(n, "ANSIX3.41968") || !strcmp(n, "USASCII") ||
      !strcmp(n, "ISO646US") || !strcmp(n, "646"))
    return HB_CS_ASCII;
  if (!strcmp(n, "ISO8859-1") || !strcmp(n, "ISO88591") ||
      !strcmp(n, "LATIN1") || !strcmp(n, "L1") || !strcmp(n, "ISOIR100"))
    return HB_CS_LATIN1;
  if (!strcmp(n, "UTF16")) return HB_CS_UTF16;
  if (!strcmp(n, "UTF16LE")) return HB_CS_UTF16LE;
  if (!strcmp(n, "UTF16BE")) return HB_CS_UTF16BE;
  if (!strcmp(n, "UCS4") || !strcmp(n, "UTF32") || !strcmp(n, "UCS4NATIVE"))
    return HB_CS_UCS4;
  if (!strcmp(n, "UCS4LE") || !strcmp(n, "UTF32LE")) return HB_CS_UCS4LE;
  if (!strcmp(n, "UCS4BE") || !strcmp(n, "UTF32BE")) return HB_CS_UCS4BE;
  if (!strcmp(n, "WCHART")) return HB_CS_WCHAR;
  return HB_CS_INVALID;
}

static int hb_host_is_le(void) {
  unsigned int x = 1;
  return *(unsigned char *)&x == 1;
}

HB_NAME(iconv_t) HB_NAME(iconv_open)(const char *tocode, const char *fromcode) {
  struct hb_iconv *cd;
  enum hb_cs to = hb_cs_parse(tocode);
  enum hb_cs from = hb_cs_parse(fromcode);
  if (to == HB_CS_INVALID || from == HB_CS_INVALID) {
    errno = EINVAL;
    return (HB_NAME(iconv_t))-1;
  }
  cd = (struct hb_iconv *)malloc(sizeof *cd);
  if (!cd) {
    errno = ENOMEM;
    return (HB_NAME(iconv_t))-1;
  }
  cd->to = to;
  cd->from = from;
  cd->started = 0;
  cd->be = !hb_host_is_le();
  return (HB_NAME(iconv_t))cd;
}

int HB_NAME(iconv_close)(HB_NAME(iconv_t) cdv) {
  if (cdv == (HB_NAME(iconv_t))-1) {
    errno = EBADF;
    return -1;
  }
  free((struct hb_iconv *)cdv);
  return 0;
}

/* ---- decoders: one Unicode scalar from the input ---------------------- */

static int hb_dec_utf8(const unsigned char *s, size_t n, unsigned int *cp,
                       size_t *used) {
  unsigned int c = s[0];
  if (c < 0x80) { *cp = c; *used = 1; return 0; }
  if (c >= 0xC2 && c <= 0xDF) {
    if (n < 2) return EINVAL;
    if ((s[1] & 0xC0) != 0x80) return EILSEQ;
    *cp = ((c & 0x1F) << 6) | (s[1] & 0x3F);
    *used = 2;
    return 0;
  }
  if (c >= 0xE0 && c <= 0xEF) {
    if (n < 3) return EINVAL;
    if ((s[1] & 0xC0) != 0x80 || (s[2] & 0xC0) != 0x80) return EILSEQ;
    if (c == 0xE0 && s[1] < 0xA0) return EILSEQ;           /* overlong */
    if (c == 0xED && s[1] >= 0xA0) return EILSEQ;          /* surrogates */
    *cp = ((c & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F);
    *used = 3;
    return 0;
  }
  if (c >= 0xF0 && c <= 0xF4) {
    if (n < 4) return EINVAL;
    if ((s[1] & 0xC0) != 0x80 || (s[2] & 0xC0) != 0x80 ||
        (s[3] & 0xC0) != 0x80)
      return EILSEQ;
    if (c == 0xF0 && s[1] < 0x90) return EILSEQ;
    if (c == 0xF4 && s[1] >= 0x90) return EILSEQ;
    *cp = ((c & 0x07) << 18) | ((s[1] & 0x3F) << 12) |
          ((s[2] & 0x3F) << 6) | (s[3] & 0x3F);
    *used = 4;
    return 0;
  }
  return EILSEQ;
}

static unsigned int hb_rd16(const unsigned char *s, int be) {
  return be ? ((unsigned int)s[0] << 8) | s[1]
            : ((unsigned int)s[1] << 8) | s[0];
}

static int hb_dec_utf16(const unsigned char *s, size_t n, int be,
                        unsigned int *cp, size_t *used) {
  unsigned int u;
  if (n < 2) return EINVAL;
  u = hb_rd16(s, be);
  if (u >= 0xD800 && u <= 0xDBFF) {
    unsigned int lo;
    if (n < 4) return EINVAL;
    lo = hb_rd16(s + 2, be);
    if (lo < 0xDC00 || lo > 0xDFFF) return EILSEQ;
    *cp = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
    *used = 4;
    return 0;
  }
  if (u >= 0xDC00 && u <= 0xDFFF) return EILSEQ;
  *cp = u;
  *used = 2;
  return 0;
}

static int hb_dec_ucs4(const unsigned char *s, size_t n, int be,
                       unsigned int *cp, size_t *used) {
  unsigned int v;
  if (n < 4) return EINVAL;
  if (be)
    v = ((unsigned int)s[0] << 24) | ((unsigned int)s[1] << 16) |
        ((unsigned int)s[2] << 8) | s[3];
  else
    v = ((unsigned int)s[3] << 24) | ((unsigned int)s[2] << 16) |
        ((unsigned int)s[1] << 8) | s[0];
  if (v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) return EILSEQ;
  *cp = v;
  *used = 4;
  return 0;
}

/* ---- encoders: append one scalar ------------------------------------- */

static int hb_enc_utf8(unsigned int cp, unsigned char *d, size_t avail,
                       size_t *used) {
  if (cp < 0x80) {
    if (avail < 1) return E2BIG;
    d[0] = (unsigned char)cp;
    *used = 1;
  } else if (cp < 0x800) {
    if (avail < 2) return E2BIG;
    d[0] = (unsigned char)(0xC0 | (cp >> 6));
    d[1] = (unsigned char)(0x80 | (cp & 0x3F));
    *used = 2;
  } else if (cp < 0x10000) {
    if (avail < 3) return E2BIG;
    d[0] = (unsigned char)(0xE0 | (cp >> 12));
    d[1] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
    d[2] = (unsigned char)(0x80 | (cp & 0x3F));
    *used = 3;
  } else {
    if (avail < 4) return E2BIG;
    d[0] = (unsigned char)(0xF0 | (cp >> 18));
    d[1] = (unsigned char)(0x80 | ((cp >> 12) & 0x3F));
    d[2] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
    d[3] = (unsigned char)(0x80 | (cp & 0x3F));
    *used = 4;
  }
  return 0;
}

static int hb_enc_utf16(unsigned int cp, unsigned char *d, size_t avail,
                        int be, size_t *used) {
  unsigned int u;
  if (cp >= 0x10000) {
    unsigned int v = cp - 0x10000;
    if (avail < 4) return E2BIG;
    u = 0xD800 + (v >> 10);
    if (be) { d[0] = (unsigned char)(u >> 8); d[1] = (unsigned char)u; }
    else    { d[1] = (unsigned char)(u >> 8); d[0] = (unsigned char)u; }
    u = 0xDC00 + (v & 0x3FF);
    if (be) { d[2] = (unsigned char)(u >> 8); d[3] = (unsigned char)u; }
    else    { d[3] = (unsigned char)(u >> 8); d[2] = (unsigned char)u; }
    *used = 4;
    return 0;
  }
  if (avail < 2) return E2BIG;
  if (be) { d[0] = (unsigned char)(cp >> 8); d[1] = (unsigned char)cp; }
  else    { d[1] = (unsigned char)(cp >> 8); d[0] = (unsigned char)cp; }
  *used = 2;
  return 0;
}

static int hb_enc_ucs4(unsigned int cp, unsigned char *d, size_t avail,
                       int be, size_t *used) {
  if (avail < 4) return E2BIG;
  if (be) {
    d[0] = (unsigned char)(cp >> 24); d[1] = (unsigned char)(cp >> 16);
    d[2] = (unsigned char)(cp >> 8);  d[3] = (unsigned char)cp;
  } else {
    d[3] = (unsigned char)(cp >> 24); d[2] = (unsigned char)(cp >> 16);
    d[1] = (unsigned char)(cp >> 8);  d[0] = (unsigned char)cp;
  }
  *used = 4;
  return 0;
}

/* Encode one scalar into *outp / *outleftp; handles the UTF-16 BOM. */
static int hb_encode_one(struct hb_iconv *cd, unsigned int cp,
                         unsigned char **outp, size_t *outleftp) {
  unsigned char *out = *outp;
  size_t outleft = *outleftp;
  size_t put = 0;
  int rc;

  if (cd->to == HB_CS_UTF16 && !cd->started) {
    if (outleft < 2) return E2BIG;
    out[0] = 0xFF;
    out[1] = 0xFE;                 /* little-endian BOM */
    out += 2; outleft -= 2; put += 2;
    cd->be = 0;
  }
  cd->started = 1;

  switch (cd->to) {
  case HB_CS_UTF8:
    rc = hb_enc_utf8(cp, out, outleft, &put);
    break;
  case HB_CS_ASCII:
    if (cp > 0x7F) return EILSEQ;
    if (outleft < 1) return E2BIG;
    out[0] = (unsigned char)cp; put = 1; rc = 0;
    break;
  case HB_CS_LATIN1:
    if (cp > 0xFF) return EILSEQ;
    if (outleft < 1) return E2BIG;
    out[0] = (unsigned char)cp; put = 1; rc = 0;
    break;
  case HB_CS_UTF16:
  case HB_CS_UTF16LE:
  case HB_CS_UTF16BE:
    rc = hb_enc_utf16(cp, out, outleft,
                      cd->to == HB_CS_UTF16BE ? 1
                        : cd->to == HB_CS_UTF16LE ? 0 : cd->be, &put);
    break;
  case HB_CS_UCS4:
  case HB_CS_UCS4LE:
  case HB_CS_UCS4BE:
    rc = hb_enc_ucs4(cp, out, outleft,
                     cd->to == HB_CS_UCS4BE ? 1
                       : cd->to == HB_CS_UCS4LE ? 0 : !hb_host_is_le(), &put);
    break;
  case HB_CS_WCHAR:
    if (outleft < sizeof(wchar_t)) return E2BIG;
    ((wchar_t *)out)[0] = (wchar_t)cp;
    put = sizeof(wchar_t);
    rc = 0;
    break;
  default:
    return EINVAL;
  }
  if (rc != 0) return rc;
  *outp = out + put;
  *outleftp = outleft - put;
  return 0;
}

size_t HB_NAME(iconv)(HB_NAME(iconv_t) cdv, char **inbuf, size_t *inbytesleft,
                      char **outbuf, size_t *outbytesleft) {
  struct hb_iconv *cd = (struct hb_iconv *)cdv;
  const unsigned char *in;
  unsigned char *out;
  size_t inleft, outleft;
  int err = 0;

  if (cdv == (HB_NAME(iconv_t))-1) {
    errno = EBADF;
    return (size_t)-1;
  }
  if (!inbuf || !*inbuf) {
    cd->started = 0;
    return 0;
  }
  in = (const unsigned char *)*inbuf;
  out = (unsigned char *)*outbuf;
  inleft = *inbytesleft;
  outleft = *outbytesleft;

  /* UTF-16 input: honor a leading BOM and settle the byte order once. */
  if (!cd->started &&
      (cd->from == HB_CS_UTF16 || cd->from == HB_CS_UTF16LE ||
       cd->from == HB_CS_UTF16BE)) {
    if (cd->from == HB_CS_UTF16LE) cd->be = 0;
    else if (cd->from == HB_CS_UTF16BE) cd->be = 1;
    else cd->be = !hb_host_is_le();
    if (cd->from == HB_CS_UTF16 && inleft >= 2) {
      if (in[0] == 0xFF && in[1] == 0xFE) {
        cd->be = 0; in += 2; inleft -= 2;
      } else if (in[0] == 0xFE && in[1] == 0xFF) {
        cd->be = 1; in += 2; inleft -= 2;
      }
    }
  }

  while (inleft > 0) {
    unsigned int cp = 0;
    size_t used = 0;
    int rc;

    switch (cd->from) {
    case HB_CS_UTF8:
      rc = hb_dec_utf8(in, inleft, &cp, &used);
      break;
    case HB_CS_ASCII:
      cp = in[0]; used = 1;
      rc = (cp > 0x7F) ? EILSEQ : 0;
      break;
    case HB_CS_LATIN1:
      cp = in[0]; used = 1; rc = 0;
      break;
    case HB_CS_UTF16:
    case HB_CS_UTF16LE:
    case HB_CS_UTF16BE:
      rc = hb_dec_utf16(in, inleft, cd->be, &cp, &used);
      break;
    case HB_CS_UCS4:
    case HB_CS_UCS4LE:
    case HB_CS_UCS4BE:
      rc = hb_dec_ucs4(in, inleft,
                       cd->from == HB_CS_UCS4BE ? 1
                         : cd->from == HB_CS_UCS4LE ? 0 : !hb_host_is_le(),
                       &cp, &used);
      break;
    case HB_CS_WCHAR:
      cp = (unsigned int)((const wchar_t *)in)[0];
      used = sizeof(wchar_t);
      rc = 0;
      break;
    default:
      rc = EINVAL;
      break;
    }
    if (rc != 0) { err = rc; break; }

    rc = hb_encode_one(cd, cp, &out, &outleft);
    if (rc != 0) { err = rc; break; }

    in += used;
    inleft -= used;
  }

  *inbuf = (char *)in;
  *inbytesleft = inleft;
  if (outbuf && *outbuf) {
    *outbuf = (char *)out;
    *outbytesleft = outleft;
  }
  if (err != 0) {
    errno = err;
    return (size_t)-1;
  }
  return 0;
}
