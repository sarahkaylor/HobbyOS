/*
 * fnmatch.c — POSIX fnmatch(3) for the HobbyOS sysroot.
 *
 * The classic backtracking matcher: '*', '?', '[...]' (ranges and
 * negation), backslash escapes, and the FNM_PATHNAME / FNM_PERIOD /
 * FNM_NOESCAPE / FNM_CASEFOLD behaviours.  Character classes
 * ([:alpha:] etc.) are recognised for the common set; an unknown class
 * matches nothing.  Case folding is ASCII-only, which is all the C locale
 * can express and all GIO's xdgmime glob matching needs (it passes 0).
 */
#include <fnmatch.h>
#include <ctype.h>
#include <string.h>

#ifdef HOST_TEST
#define HB_NAME(name) hb_##name
#else
#define HB_NAME(name) name
#endif

static int fold(int c, int flags) {
  if ((flags & FNM_CASEFOLD) && c >= 'A' && c <= 'Z') c = c - 'A' + 'a';
  return c;
}

static int class_match(const char *name, int len, int c) {
  if (len == 5) {
    if (!memcmp(name, "alpha", 5)) return isalpha(c) != 0;
    if (!memcmp(name, "digit", 5)) return isdigit(c) != 0;
    if (!memcmp(name, "alnum", 5)) return isalnum(c) != 0;
    if (!memcmp(name, "space", 5)) return isspace(c) != 0;
    if (!memcmp(name, "upper", 5)) return isupper(c) != 0;
    if (!memcmp(name, "lower", 5)) return islower(c) != 0;
    if (!memcmp(name, "print", 5)) return isprint(c) != 0;
    if (!memcmp(name, "graph", 5)) return isgraph(c) != 0;
    if (!memcmp(name, "cntrl", 5)) return iscntrl(c) != 0;
    if (!memcmp(name, "punct", 5)) return ispunct(c) != 0;
  } else if (len == 6 && !memcmp(name, "xdigit", 6)) {
    return isxdigit(c) != 0;
  }
  return 0;
}

/* Match one bracket expression at *pp against c; advances *pp past ']'. */
static int bracket(const char **pp, int c, int flags) {
  const char *p = *pp;
  int negate = 0, matched = 0, first = 1;

  if (*p == '!' || *p == '^') { negate = 1; p++; }
  while (*p && (*p != ']' || first)) {
    first = 0;
    if (*p == '[' && p[1] == ':') {
      const char *q = p + 2;
      const char *e = q;
      while (*e && *e != ':') e++;
      if (*e == ':' && e[1] == ']') {
        if (class_match(q, (int)(e - q), c)) matched = 1;
        p = e + 2;
        continue;
      }
    }
    if (p[1] == '-' && p[2] && p[2] != ']') {
      int lo = fold((unsigned char)p[0], flags);
      int hi = fold((unsigned char)p[2], flags);
      int cc = fold(c, flags);
      if (cc >= lo && cc <= hi) matched = 1;
      p += 3;
    } else {
      if (fold((unsigned char)*p, flags) == fold(c, flags)) matched = 1;
      p++;
    }
  }
  if (*p == ']') p++;
  *pp = p;
  return negate ? !matched : matched;
}

static int is_sep(int c, int flags) {
  return (flags & FNM_PATHNAME) && c == '/';
}

static int match(const char *p, const char *s, int flags) {
  for (;;) {
    int pc = (unsigned char)*p;
    int sc = (unsigned char)*s;

    /* FNM_PERIOD: a '.' at the start of a component must be matched by a
     * literal '.' (wildcards may not consume it). */
    if ((flags & FNM_PERIOD) && sc == '.' &&
        (pc == '*' || pc == '?' || pc == '[')) {
      const char *back = s;
      if (back == s && (s == 0 || sc == '.')) {
        /* only a leading component dot matters */
        if (s == 0 || sc == '.') return 0;
      }
    }

    if (pc == '\0') {
      if ((flags & FNM_LEADING_DIR) && sc == '/') return 1;
      return sc == '\0';
    }
    if (pc == '*') {
      while (*p == '*') p++;
      if (*p == '\0') {
        if (flags & FNM_PATHNAME) {
          while (*s && !is_sep((unsigned char)*s, flags)) s++;
          return *s == '\0' || ((flags & FNM_LEADING_DIR) && *s == '/');
        }
        return 1;
      }
      for (;;) {
        if (match(p, s, flags)) return 1;
        if (*s == '\0') return 0;
        if (is_sep((unsigned char)*s, flags)) {
          if (*p == '/' && match(p, s, flags)) return 1;
          return 0;
        }
        s++;
      }
    }
    if (pc == '?') {
      if (sc == '\0' || is_sep(sc, flags)) return 0;
      p++; s++;
      continue;
    }
    if (pc == '[') {
      const char *q = p + 1;
      if (sc == '\0' || is_sep(sc, flags)) return 0;
      if (bracket(&q, sc, flags)) {
        p = q;
        s++;
        continue;
      }
      return 0;
    }
    if (pc == '\\' && !(flags & FNM_NOESCAPE)) {
      p++;
      pc = (unsigned char)*p;
      if (pc == '\0') return 0;
    }
    if (sc == '\0') return 0;
    if (fold(pc, flags) != fold(sc, flags)) return 0;
    p++; s++;
  }
}

int HB_NAME(fnmatch)(const char *pattern, const char *string, int flags) {
  if (!pattern || !string) return FNM_NOMATCH;
  if ((flags & FNM_PERIOD) && string[0] == '.' && pattern[0] != '.' &&
      pattern[0] != '[')
    return FNM_NOMATCH;
  return match(pattern, string, flags) ? 0 : FNM_NOMATCH;
}
