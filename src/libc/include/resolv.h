/*
 * resolv.h — the glibc-style resolver entry points GLib's GResolver calls.
 *
 * HobbyOS has a small UDP DNS client in the sysroot (res_query below, in
 * src/libc/src/nameser.c): it asks the kernel-reported DNS server
 * (sysinfo(4) -> netinfo.dns, the QEMU slirp resolver or a DHCP-assigned
 * one) for the requested record type and returns the raw reply, which the
 * arpa/nameser.h parser then walks.  There is no /etc/resolv.conf and no
 * search-list handling; a name is sent exactly as given (RD=1).
 */
#ifndef HOBBYOS_RESOLV_H
#define HOBBYOS_RESOLV_H

#ifdef __cplusplus
extern "C" {
#endif

/* h_errno values (netdb.h's classic set) */
#define HOST_NOT_FOUND 1
#define TRY_AGAIN      2
#define NO_RECOVERY    3
#define NO_DATA        4

/* The process-wide resolver error (glibc keeps this in libc). */
extern int h_errno;

/* Send one standard query.  Returns the reply length in bytes, or -1 with
 * h_errno/errno set.  `answer` receives the DNS message verbatim. */
int res_query(const char *dname, int rr_class, int rrtype,
              unsigned char *answer, int anslen);

int res_init(void);
int res_mkquery(int op, const char *dname, int rr_class, int rrtype,
                const unsigned char *data, int datalen,
                const unsigned char *newrr, unsigned char *buf, int buflen);

#ifdef __cplusplus
}
#endif

#endif /* HOBBYOS_RESOLV_H */
