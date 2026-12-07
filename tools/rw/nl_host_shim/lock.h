#ifndef NL_HOST_SHIM_LOCK_H
#define NL_HOST_SHIM_LOCK_H
#include <stdint.h>
typedef struct { int v; } spinlock_t;
static inline uint64_t spinlock_acquire_irqsave(spinlock_t *l) { (void)l; return 0; }
static inline void spinlock_release_irqrestore(spinlock_t *l, uint64_t f) { (void)l; (void)f; }
#endif
