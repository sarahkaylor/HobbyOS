/*
 * arpa/nameser.h — the DNS message-parsing surface GLib's threaded resolver
 * uses (ns_initparse / ns_parserr / ns_name_uncompress and the ns_msg /
 * ns_rr accessors).  The implementation is src/libc/src/nameser.c; it is
 * the classic BIND ns_parse ABI, written out here so ported code compiles
 * against the same shapes it expects on Linux.
 */
#ifndef HOBBYOS_ARPA_NAMESER_H
#define HOBBYOS_ARPA_NAMESER_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NS_MAXCDNAME 255
#define NS_MAXDNAME  1025
#define NS_MAXLABEL  63
#define NS_INT16SZ   2
#define NS_INT32SZ   4

/* class */
#define ns_c_in 1
#define C_IN    1

/* types */
typedef enum __ns_type {
  ns_t_invalid = 0,
  ns_t_a = 1,
  ns_t_ns = 2,
  ns_t_cname = 5,
  ns_t_soa = 6,
  ns_t_ptr = 12,
  ns_t_hinfo = 13,
  ns_t_mx = 15,
  ns_t_txt = 16,
  ns_t_aaaa = 28,
  ns_t_srv = 33,
  ns_t_naptr = 35,
  ns_t_caa = 257
} ns_type;
#define T_A    ns_t_a
#define T_NS   ns_t_ns
#define T_CNAME ns_t_cname
#define T_SOA  ns_t_soa
#define T_PTR  ns_t_ptr
#define T_MX   ns_t_mx
#define T_TXT  ns_t_txt
#define T_AAAA ns_t_aaaa

/* sections */
typedef enum __ns_sect {
  ns_s_qd = 0,
  ns_s_an = 1,
  ns_s_ns = 2,
  ns_s_ar = 3,
  ns_s_max = 4
} ns_sect;
#define QUERY   ns_s_qd
#define ANSWER  ns_s_an

/* header flags */
#define ns_f_qr     0x8000
#define ns_f_opcode 0x7800
#define ns_f_aa     0x0400
#define ns_f_tc     0x0200
#define ns_f_rd     0x0100
#define ns_f_ra     0x0080
#define ns_f_rcode  0x000f

typedef struct {
  unsigned id : 16;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
  unsigned qr : 1, opcode : 4, aa : 1, tc : 1, rd : 1;
  unsigned ra : 1, unused : 1, ad : 1, cd : 1, rcode : 4;
#else
  unsigned rd : 1, tc : 1, aa : 1, opcode : 4, qr : 1;
  unsigned rcode : 4, cd : 1, ad : 1, unused : 1, ra : 1;
#endif
  unsigned qdcount : 16;
  unsigned ancount : 16;
  unsigned nscount : 16;
  unsigned arcount : 16;
} HEADER;


/* Wire reads with a moving pointer (BIND's classic macros). */
#define NS_GET16(s, cp) do { \
  const unsigned char *t_cp = (const unsigned char *)(cp); \
  (s) = (uint16_t)(((uint16_t)t_cp[0] << 8) | t_cp[1]); \
  (cp) += NS_INT16SZ; \
} while (0)
#define NS_GET32(l, cp) do { \
  const unsigned char *t_cp = (const unsigned char *)(cp); \
  (l) = ((uint32_t)t_cp[0] << 24) | ((uint32_t)t_cp[1] << 16) | \
        ((uint32_t)t_cp[2] << 8) | (uint32_t)t_cp[3]; \
  (cp) += NS_INT32SZ; \
} while (0)
#define GETSHORT NS_GET16
#define GETLONG  NS_GET32

typedef struct __ns_msg {
  const unsigned char *_msg;
  const unsigned char *_eom;
  uint16_t _id;
  uint16_t _flags;
  uint16_t _counts[ns_s_max];
  const unsigned char *_sections[ns_s_max];
  int _sect;
} ns_msg;

typedef struct {
  const unsigned char *name;   /* wire-format name, inside the message */
  uint16_t type;
  uint16_t rr_class;
  uint32_t ttl;
  uint16_t rdlength;
  const unsigned char *rdata;
} ns_rr;

#define ns_msg_id(handle)          ((handle)._id)
#define ns_msg_base(handle)        ((handle)._msg)
#define ns_msg_end(handle)         ((handle)._eom)
#define ns_msg_getflag(handle, f)  (((handle)._flags & (f)) != 0)
#define ns_msg_count(handle, s)    ((handle)._counts[s])

#define ns_rr_name(rr)   ((rr).name)
#define ns_rr_type(rr)   ((rr).type)
#define ns_rr_class(rr)  ((rr).rr_class)
#define ns_rr_ttl(rr)    ((rr).ttl)
#define ns_rr_rdlen(rr)  ((rr).rdlength)
#define ns_rr_rdata(rr)  ((rr).rdata)

int ns_initparse(const unsigned char *msg, int msglen, ns_msg *handle);
int ns_parserr(ns_msg *handle, ns_sect section, int rrnum, ns_rr *rr);
int ns_skiprr(const unsigned char *ptr, const unsigned char *eom,
              ns_sect section, int count);
int ns_name_uncompress(const unsigned char *msg, const unsigned char *eom,
                       const unsigned char *src, char *dst, size_t dstsiz);
int dn_expand(const unsigned char *msg, const unsigned char *eom,
              const unsigned char *src, char *dst, int dstsiz);
int dn_skipname(const unsigned char *ptr, const unsigned char *eom);

#ifdef __cplusplus
}
#endif

#endif /* HOBBYOS_ARPA_NAMESER_H */
