#ifndef EPOLL_ET_H
#define EPOLL_ET_H

#include <stdint.h>

/* Exact Linux ABI epoll event bits (x86_64 and AArch64). */
#ifndef L_EPOLLIN
#define L_EPOLLIN      0x00000001u
#endif
#ifndef L_EPOLLPRI
#define L_EPOLLPRI     0x00000002u
#endif
#ifndef L_EPOLLOUT
#define L_EPOLLOUT     0x00000004u
#endif
#ifndef L_EPOLLERR
#define L_EPOLLERR     0x00000008u
#endif
#ifndef L_EPOLLHUP
#define L_EPOLLHUP     0x00000010u
#endif
#ifndef L_EPOLLRDHUP
#define L_EPOLLRDHUP   0x00002000u
#endif
#ifndef L_EPOLLONESHOT
#define L_EPOLLONESHOT 0x40000000u
#endif
#ifndef L_EPOLLET
#define L_EPOLLET      0x80000000u
#endif

/* Per-entry edge-trigger and one-shot tracking state (16 bytes). */
struct epoll_et_state {
  uint8_t  armed;        /* 1 = active; 0 = disarmed by EPOLLONESHOT */
  uint8_t  edge_pending; /* 1 after ADD/MOD: first ready state triggers */
  int16_t  tag;          /* global file slot (g_fd) owning this entry, or -1 */
  uint32_t last_rev;     /* last reported/observed readiness bits (ET) */
  uint32_t last_rx_gen;  /* RX/state generation snapshot at last delivery */
  uint32_t last_tx_gen;  /* TX space-freed generation snapshot at last delivery */
};
_Static_assert(sizeof(struct epoll_et_state) == 16, "epoll_et_state is 16B");

/* Arm (or re-arm on EPOLL_CTL_ADD / EPOLL_CTL_MOD). */
static inline void epoll_et_arm(struct epoll_et_state *st) {
  st->armed = 1;
  st->edge_pending = 1;
  st->tag = -1;
  st->last_rev = 0;
  st->last_rx_gen = 0;
  st->last_tx_gen = 0;
}

/*
 * Evaluate whether an epoll entry should fire given its current probed
 * readiness `cur_rev` and object edge generations `(rx_gen, tx_gen)`.
 *
 * Returns the event mask to report (>0) or 0 if suppressed/not ready.
 * Does NOT consume `edge_pending` or disarm `EPOLLONESHOT` — call
 * epoll_et_commit() ONLY after the event is successfully delivered to user
 * space (so -EFAULT or maxevents truncation never loses an edge).
 *
 * When suppressed in ET mode, narrows `st->last_rev &= rev` so any bit that
 * dropped to 0 since last delivery will trigger on its next 0->1 rising edge.
 */
static inline uint32_t epoll_et_peek(uint32_t req_events,
                                     struct epoll_et_state *st,
                                     uint32_t cur_rev, uint32_t rx_gen,
                                     uint32_t tx_gen) {
  if (!st->armed) return 0;

  uint32_t want_mask =
      (req_events & (L_EPOLLIN | L_EPOLLPRI | L_EPOLLOUT | L_EPOLLRDHUP)) |
      L_EPOLLERR | L_EPOLLHUP;
  uint32_t rev = cur_rev & want_mask;

  if (!(req_events & L_EPOLLET)) {
    /* Level-triggered: fire whenever any requested or ERR/HUP bit is set. */
    return rev;
  }

  /* Edge-triggered: */
  if (rev == 0) {
    /* All monitored bits are currently clear: reset baseline so next 0->1
     * transition triggers a rising edge. */
    st->last_rev = 0;
    st->edge_pending = 0;
    st->last_rx_gen = rx_gen;
    st->last_tx_gen = tx_gen;
    return 0;
  }

  /* Any bit that dropped to 0 since last report leaves last_rev so its next
   * rising transition triggers an edge (without falsely triggering bits that
   * stayed continuously 1, such as EPOLLOUT!). */
  st->last_rev &= rev;

  int rising = (rev & ~st->last_rev) != 0;
  int rx_edge =
      ((rev & (L_EPOLLIN | L_EPOLLPRI | L_EPOLLRDHUP | L_EPOLLHUP |
               L_EPOLLERR)) != 0) &&
      (rx_gen != st->last_rx_gen);
  int tx_edge = ((rev & L_EPOLLOUT) != 0) && (tx_gen != st->last_tx_gen);

  if (st->edge_pending || rising || rx_edge || tx_edge) return rev;
  return 0;
}

/* Commit delivery of `delivered_rev` to user space. */
static inline void epoll_et_commit(uint32_t req_events,
                                   struct epoll_et_state *st,
                                   uint32_t delivered_rev, uint32_t rx_gen,
                                   uint32_t tx_gen) {
  if (req_events & L_EPOLLONESHOT) {
    st->armed = 0;
  }
  if (req_events & L_EPOLLET) {
    st->edge_pending = 0;
    st->last_rev = delivered_rev;
    st->last_rx_gen = rx_gen;
    st->last_tx_gen = tx_gen;
  }
}

#endif /* EPOLL_ET_H */
