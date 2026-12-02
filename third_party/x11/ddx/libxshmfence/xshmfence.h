/*
 * X11/xshmfence.h -- HobbyOS binary-compatible libxshmfence header for
 * X.Org DRI3 + Present sync fences.
 *
 * Shared-memory layout matches Linux / Debian 13 libxshmfence.so.1 verbatim:
 *   struct xshmfence { int32_t v; };
 *   0 = untriggered, 1 = triggered, -1 = untriggered with waiter(s).
 */
#ifndef _XSHMFENCE_H_
#define _XSHMFENCE_H_

#ifdef __cplusplus
extern "C" {
#endif

struct xshmfence;

int xshmfence_trigger(struct xshmfence *f);
int xshmfence_await(struct xshmfence *f);
int xshmfence_query(struct xshmfence *f);
void xshmfence_reset(struct xshmfence *f);
int xshmfence_alloc_shm(void);
struct xshmfence *xshmfence_map_shm(int fd);
void xshmfence_unmap_shm(struct xshmfence *f);

#ifdef __cplusplus
}
#endif

#endif /* _XSHMFENCE_H_ */
