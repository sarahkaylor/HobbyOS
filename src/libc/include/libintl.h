/*
 * libintl.h — HobbyOS sysroot gettext surface.
 *
 * HobbyOS ships exactly one locale ("C"), so message translation is the
 * identity: the *gettext family returns the message unchanged and the
 * domain/binding calls are accepted no-ops.  GLib links gettext
 * unconditionally (HAVE_GETTEXT=1) even with NLS disabled, and ported
 * GTK-era programs call these; providing the standard entry points in
 * the libc keeps translation-dependent code linked and harmless.
 */
#ifndef HOBBYOS_LIBINTL_H
#define HOBBYOS_LIBINTL_H

#ifdef __cplusplus
extern "C" {
#endif

char *gettext(const char *msgid);
char *dgettext(const char *domainname, const char *msgid);
char *dcgettext(const char *domainname, const char *msgid, int category);
char *ngettext(const char *msgid1, const char *msgid2, unsigned long int n);
char *dngettext(const char *domainname, const char *msgid1,
                const char *msgid2, unsigned long int n);
char *dcngettext(const char *domainname, const char *msgid1,
                 const char *msgid2, unsigned long int n, int category);
char *textdomain(const char *domainname);
char *bindtextdomain(const char *domainname, const char *dirname);
char *bind_textdomain_codeset(const char *domainname, const char *codeset);

#ifndef _
#define _(String) gettext(String)
#endif
#ifndef N_
#define N_(String) String
#endif

#ifdef __cplusplus
}
#endif

#endif /* HOBBYOS_LIBINTL_H */
