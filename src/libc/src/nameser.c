/*
 * nameser.c — the BIND-style DNS message parser (arpa/nameser.h) and the
 * UDP resolver entry point (resolv.h) that GLib's GResolver needs.
 *
 * The parser is the classic ns_parse shape: ns_initparse records where each
 * section starts, ns_parserr walks one section, and ns_name_uncompress
 * expands compressed names.  The resolver sends one standard query (RD=1)
 * to the DNS server the kernel reports through sysinfo(4) — the QEMU slirp
 * resolver or a DHCP-assigned server — and returns the raw reply for the
 * parser.  There is no search list, no EDNS and no TCP fallback: GResolver
 * asks for one name at a time and handles a failure itself.
 */
#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/nameser.h>
#include <resolv.h>

#include "libc.h"        /* sysinfo(), connect_fd(), be16(), struct sys_netinfo */

#define DNS_PORT 53
#define NS_QUERY_MAX 1500

static uint16_t be16(uint16_t v) { return (uint16_t)((v >> 8) | (v << 8)); }

static unsigned rd16(const unsigned char *p) {
  return ((unsigned)p[0] << 8) | p[1];
}

static unsigned long rd32(const unsigned char *p) {
  return ((unsigned long)p[0] << 24) | ((unsigned long)p[1] << 16) |
         ((unsigned long)p[2] << 8) | p[3];
}

/* Bytes occupied by the (possibly compressed) name at p.  A compression
 * pointer ends the name and costs two bytes.  -1 on malformed input. */
int dn_skipname(const unsigned char *ptr, const unsigned char *eom) {
  const unsigned char *p = ptr;
  while (p < eom) {
    unsigned c = *p;
    if (c == 0) return (int)(p - ptr) + 1;
    if ((c & 0xC0) == 0xC0) {
      if (p + 1 >= eom) return -1;
      return (int)(p - ptr) + 2;
    }
    if (c > NS_MAXLABEL) return -1;
    p += 1 + c;
  }
  return -1;
}

/* Expand the name at src into dst.  Returns the bytes consumed at src
 * (2 for a compression pointer), or -1. */
int dn_expand(const unsigned char *msg, const unsigned char *eom,
              const unsigned char *src, char *dst, int dstsiz) {
  const unsigned char *p = src;
  int out = 0;
  int used = -1;
  int jumps = 0;
  int first = 1;

  if (!msg || !eom || !src || !dst || dstsiz <= 0) return -1;
  for (;;) {
    unsigned c;
    if (p < msg || p >= eom) return -1;
    c = *p;
    if ((c & 0xC0) == 0xC0) {
      unsigned off;
      if (p + 1 >= eom) return -1;
      off = ((c & 0x3F) << 8) | p[1];
      if (first) used = (int)(p - src) + 2;
      first = 0;
      if (++jumps > 64) return -1;
      p = msg + off;
      continue;
    }
    if (c == 0) {
      if (first) used = (int)(p - src) + 1;
      break;
    }
    if (c > NS_MAXLABEL) return -1;
    if (p + 1 + c > eom) return -1;
    if (out != 0) {
      if (out + 1 >= dstsiz) return -1;
      dst[out++] = '.';
    }
    if (out + (int)c >= dstsiz) return -1;
    memcpy(dst + out, p + 1, c);
    out += (int)c;
    first = 0;
    p += 1 + c;
  }
  if (out >= dstsiz) return -1;
  dst[out] = '\0';
  return used;
}

int ns_name_uncompress(const unsigned char *msg, const unsigned char *eom,
                       const unsigned char *src, char *dst, size_t dstsiz) {
  int r = dn_expand(msg, eom, src, dst, (int)dstsiz);
  return r < 0 ? -1 : 0;
}

/* Skip `count` records of `section` starting at ptr; returns the new
 * pointer or NULL on a malformed record. */
int ns_skiprr(const unsigned char *ptr, const unsigned char *eom,
              ns_sect section, int count) {
  const unsigned char *p = ptr;
  while (count-- > 0) {
    int n = dn_skipname(p, eom);
    if (n < 0) return -1;
    p += n;
    if (section == ns_s_qd) {
      if (p + 4 > eom) return -1;
      p += 4;
    } else {
      unsigned rdlen;
      if (p + 10 > eom) return -1;
      rdlen = rd16(p + 8);
      p += 10;
      if (p + rdlen > eom) return -1;
      p += rdlen;
    }
  }
  return (int)(p - ptr);
}

int ns_initparse(const unsigned char *msg, int msglen, ns_msg *handle) {
  const unsigned char *p;
  const unsigned char *eom;
  int i;

  if (!msg || !handle || msglen < 12) return -1;
  memset(handle, 0, sizeof *handle);
  handle->_msg = msg;
  handle->_eom = msg + msglen;
  handle->_id = (uint16_t)rd16(msg);
  handle->_flags = (uint16_t)rd16(msg + 2);
  for (i = 0; i < 4; i++) handle->_counts[i] = (uint16_t)rd16(msg + 4 + 2 * i);

  p = msg + 12;
  eom = msg + msglen;
  for (i = 0; i < 4; i++) {
    int n;
    handle->_sections[i] = p;
    n = ns_skiprr(p, eom, (ns_sect)i, handle->_counts[i]);
    if (n < 0) return -1;
    p += n;
  }
  return 0;
}

int ns_parserr(ns_msg *handle, ns_sect section, int rrnum, ns_rr *rr) {
  const unsigned char *p;
  const unsigned char *eom;
  int n;

  if (!handle || !rr || section < 0 || section >= ns_s_max) return -1;
  if (rrnum < 0 || rrnum >= handle->_counts[section]) return -1;
  eom = handle->_eom;
  p = handle->_sections[section];
  if (rrnum > 0) {
    n = ns_skiprr(p, eom, section, rrnum);
    if (n < 0) return -1;
    p += n;
  }
  memset(rr, 0, sizeof *rr);
  n = dn_skipname(p, eom);
  if (n < 0) return -1;
  rr->name = p;
  p += n;
  if (section == ns_s_qd) {
    if (p + 4 > eom) return -1;
    rr->type = (uint16_t)rd16(p);
    rr->rr_class = (uint16_t)rd16(p + 2);
    rr->rdlength = 0;
    rr->rdata = NULL;
    return 0;
  }
  if (p + 10 > eom) return -1;
  rr->type = (uint16_t)rd16(p);
  rr->rr_class = (uint16_t)rd16(p + 2);
  rr->ttl = (uint32_t)rd32(p + 4);
  rr->rdlength = (uint16_t)rd16(p + 8);
  rr->rdata = p + 10;
  if (rr->rdata + rr->rdlength > eom) return -1;
  return 0;
}

/* ---- the query side ---------------------------------------------------- */

int res_mkquery(int op, const char *dname, int rr_class, int rrtype,
                const unsigned char *data, int datalen,
                const unsigned char *newrr, unsigned char *buf, int buflen) {
  int n = 12;
  int namelen = 0;
  const char *p = dname;

  (void)op; (void)data; (void)datalen; (void)newrr;
  if (!dname || !buf || buflen < 17) {
    errno = EINVAL;
    return -1;
  }
  memset(buf, 0, 12);
  buf[2] = 0x01;              /* RD */
  buf[5] = 0x01;              /* QDCOUNT = 1 */
  while (*p) {
    const char *dot = p;
    int lab;
    while (*dot && *dot != '.') dot++;
    lab = (int)(dot - p);
    if (lab == 0 || lab > NS_MAXLABEL) {
      errno = EINVAL;
      return -1;
    }
    namelen += 1 + lab;
    if (namelen + 1 > NS_MAXCDNAME) {
      errno = EINVAL;
      return -1;
    }
    if (n + 1 + lab + 5 > buflen) {
      errno = ENOSPC;
      return -1;
    }
    buf[n++] = (unsigned char)lab;
    memcpy(buf + n, p, (size_t)lab);
    n += lab;
    p = dot;
    if (*p == '.') {
      p++;
      if (*p == '\0') break;
    }
  }
  if (n + 5 > buflen) {
    errno = ENOSPC;
    return -1;
  }
  buf[n++] = 0;
  buf[n++] = (unsigned char)(rrtype >> 8);
  buf[n++] = (unsigned char)rrtype;
  buf[n++] = (unsigned char)(rr_class >> 8);
  buf[n++] = (unsigned char)rr_class;
  return n;
}

int res_init(void) { return 0; }

int res_query(const char *dname, int rr_class, int rrtype,
              unsigned char *answer, int anslen) {
  struct sys_netinfo net;
  unsigned char query[NS_QUERY_MAX];
  fd_set rd;
  int fd, qlen, rlen, ready;
  unsigned id;

  if (!dname || !answer || anslen < 12) {
    errno = EINVAL;
    h_errno = NO_RECOVERY;
    return -1;
  }
  memset(&net, 0, sizeof net);
  if (sysinfo(4, &net, (int)sizeof net) < 0 || net.dns == 0) {
    errno = ENETUNREACH;
    h_errno = NO_RECOVERY;
    return -1;
  }
  id = (unsigned)(sysinfo(1, 0, 0) & 0xFFFF);
  qlen = res_mkquery(0, dname, rr_class, rrtype, 0, 0, 0, query,
                     (int)sizeof query);
  if (qlen < 0) {
    h_errno = NO_RECOVERY;
    return -1;
  }
  query[0] = (unsigned char)(id >> 8);
  query[1] = (unsigned char)id;

  fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (fd < 0) {
    h_errno = TRY_AGAIN;
    return -1;
  }
  if (connect_fd(fd, net.dns, be16((uint16_t)DNS_PORT)) < 0) {
    close(fd);
    h_errno = TRY_AGAIN;
    return -1;
  }
  if (write(fd, query, (size_t)qlen) != qlen) {
    if (write(fd, query, (size_t)qlen) != qlen) {
      close(fd);
      h_errno = TRY_AGAIN;
      return -1;
    }
  }

  FD_ZERO(&rd);
  FD_SET(fd, &rd);
  ready = select(fd + 1, &rd, 0, 0, 3000);
  if (ready == 0) {
    close(fd);
    errno = ETIMEDOUT;
    h_errno = TRY_AGAIN;
    return -1;
  }
  if (ready < 0) {
    close(fd);
    h_errno = TRY_AGAIN;
    return -1;
  }
  rlen = (int)read(fd, answer, (size_t)anslen);
  close(fd);
  if (rlen < 12) {
    h_errno = TRY_AGAIN;
    return -1;
  }
  /* Match the transaction id and reject a truncated reply. */
  if (rd16(answer) != id) {
    h_errno = TRY_AGAIN;
    return -1;
  }
  if (rd16(answer + 2) & ns_f_tc) {
    h_errno = NO_RECOVERY;
    return -1;
  }
  if ((rd16(answer + 2) & ns_f_rcode) == 3) {   /* NXDOMAIN */
    h_errno = HOST_NOT_FOUND;
    return -1;
  }
  if ((rd16(answer + 2) & ns_f_rcode) != 0) {
    h_errno = NO_RECOVERY;
    return -1;
  }
  if (rd16(answer + 6) == 0) {                  /* ANCOUNT == 0 */
    h_errno = NO_DATA;
    return -1;
  }
  return rlen;
}
