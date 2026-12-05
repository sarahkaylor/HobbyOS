/*
 * libintl.c — identity gettext for the single-locale HobbyOS sysroot.
 *
 * See libintl.h.  Every lookup returns its msgid (or msgid2 when n != 1,
 * matching the English plural rule), and the domain/codeset setters keep
 * a per-process string for the pipe but change nothing else.  This is the
 * behaviour a C-locale glibc build has with no catalogs installed.
 */
#include <stddef.h>
#include <libintl.h>

#ifdef HOST_TEST
#define HB_NAME(name) hb_##name
#else
#define HB_NAME(name) name
#endif

static char hb_textdomain_buf[] = "messages";

char *HB_NAME(gettext)(const char *msgid) { return (char *)msgid; }

char *HB_NAME(dgettext)(const char *domainname, const char *msgid) {
  (void)domainname;
  return (char *)msgid;
}

char *HB_NAME(dcgettext)(const char *domainname, const char *msgid,
                         int category) {
  (void)domainname;
  (void)category;
  return (char *)msgid;
}

char *HB_NAME(ngettext)(const char *msgid1, const char *msgid2,
                        unsigned long int n) {
  return (char *)(n == 1 ? msgid1 : msgid2);
}

char *HB_NAME(dngettext)(const char *domainname, const char *msgid1,
                         const char *msgid2, unsigned long int n) {
  (void)domainname;
  return (char *)(n == 1 ? msgid1 : msgid2);
}

char *HB_NAME(dcngettext)(const char *domainname, const char *msgid1,
                          const char *msgid2, unsigned long int n,
                          int category) {
  (void)domainname;
  (void)category;
  return (char *)(n == 1 ? msgid1 : msgid2);
}

char *HB_NAME(textdomain)(const char *domainname) {
  (void)domainname;
  return hb_textdomain_buf;
}

char *HB_NAME(bindtextdomain)(const char *domainname, const char *dirname) {
  (void)domainname;
  (void)dirname;
  return hb_textdomain_buf;
}

char *HB_NAME(bind_textdomain_codeset)(const char *domainname,
                                       const char *codeset) {
  (void)domainname;
  (void)codeset;
  return (char *)"UTF-8";
}
