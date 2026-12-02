/*
 * epoll_et_test.c - Portable host unit test for Gate C2 EPOLLET /
 * EPOLLONESHOT / EPOLLRDHUP state machine (src/include/epoll_et.h).
 */

#include <stdint.h>
#include <stdio.h>
#include "epoll_et.h"

static int g_checks = 0, g_fails = 0;

#define CHK(cond, msg)                                                   \
  do {                                                                   \
    g_checks++;                                                          \
    if (!(cond)) {                                                       \
      fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));  \
      g_fails++;                                                         \
    }                                                                    \
  } while (0)

static void test_epollout_non_spin(void) {
  struct epoll_et_state st;
  epoll_et_arm(&st);
  uint32_t req = L_EPOLLOUT | L_EPOLLET;

  /* 1st wait reports initial writable edge. */
  uint32_t ev = epoll_et_peek(req, &st, L_EPOLLOUT, 0, 0);
  CHK(ev == L_EPOLLOUT, "initial EPOLLOUT fires once");
  epoll_et_commit(req, &st, ev, 0, 0);

  /* Subsequent waits while continuously writable MUST return 0 (no spin!). */
  for (int i = 0; i < 1000; i++) {
    ev = epoll_et_peek(req, &st, L_EPOLLOUT, 0, 0);
    CHK(ev == 0, "idle writable ET fd does not spin");
  }

  /* Buffer fills (rev drops to 0), then re-opens (rev -> EPOLLOUT, tx_gen=1). */
  CHK(epoll_et_peek(req, &st, 0, 0, 0) == 0, "full buffer silent");
  ev = epoll_et_peek(req, &st, L_EPOLLOUT, 0, 1);
  CHK(ev == L_EPOLLOUT, "full->writable edge fires");
  epoll_et_commit(req, &st, ev, 0, 1);
  CHK(epoll_et_peek(req, &st, L_EPOLLOUT, 0, 1) == 0, "silent after commit");

  /* Fast fill+drain between waits (never observed rev==0, tx_gen bumped 1->2). */
  ev = epoll_et_peek(req, &st, L_EPOLLOUT, 0, 2);
  CHK(ev == L_EPOLLOUT, "tx_gen bump triggers EPOLLOUT even without 0 observation");
  epoll_et_commit(req, &st, ev, 0, 2);
  CHK(epoll_et_peek(req, &st, L_EPOLLOUT, 0, 2) == 0, "silent again");
}

static void test_epollin_partial_read_and_new_data(void) {
  struct epoll_et_state st;
  epoll_et_arm(&st);
  uint32_t req = L_EPOLLIN | L_EPOLLET;

  /* Initially empty. */
  CHK(epoll_et_peek(req, &st, 0, 0, 0) == 0, "empty fd silent");

  /* Data arrives: rx_gen 0 -> 1. */
  uint32_t ev = epoll_et_peek(req, &st, L_EPOLLIN, 1, 0);
  CHK(ev == L_EPOLLIN, "arrival triggers EPOLLIN");
  epoll_et_commit(req, &st, ev, 1, 0);

  /* Partial read: buffer STILL non-empty (rev == EPOLLIN), rx_gen still 1. */
  CHK(epoll_et_peek(req, &st, L_EPOLLIN, 1, 0) == 0,
      "partial read stays silent in ET");

  /* More data arrives while still non-empty: rx_gen 1 -> 2. */
  ev = epoll_et_peek(req, &st, L_EPOLLIN, 2, 0);
  CHK(ev == L_EPOLLIN, "new data triggers ET even without draining first");
  epoll_et_commit(req, &st, ev, 2, 0);
  CHK(epoll_et_peek(req, &st, L_EPOLLIN, 2, 0) == 0, "silent after commit");

  /* Uncommitted peek (e.g. maxevents truncation or -EFAULT) preserves edge! */
  ev = epoll_et_peek(req, &st, L_EPOLLIN, 3, 0);
  CHK(ev == L_EPOLLIN, "peek sees edge");
  ev = epoll_et_peek(req, &st, L_EPOLLIN, 3, 0);
  CHK(ev == L_EPOLLIN, "uncommitted edge still fires on retry");
  epoll_et_commit(req, &st, ev, 3, 0);
  CHK(epoll_et_peek(req, &st, L_EPOLLIN, 3, 0) == 0, "silent once committed");
}

static void test_oneshot_disarm_and_rearm(void) {
  struct epoll_et_state st;
  epoll_et_arm(&st);
  uint32_t req = L_EPOLLIN | L_EPOLLONESHOT;

  uint32_t ev = epoll_et_peek(req, &st, L_EPOLLIN, 1, 0);
  CHK(ev == L_EPOLLIN, "oneshot fires first time");
  epoll_et_commit(req, &st, ev, 1, 0);

  /* Disarmed even on fresh writes / HUP / ERR! */
  CHK(epoll_et_peek(req, &st, L_EPOLLIN, 2, 0) == 0, "disarmed ignores EPOLLIN");
  CHK(epoll_et_peek(req, &st, L_EPOLLIN | L_EPOLLHUP | L_EPOLLERR, 3, 0) == 0,
      "disarmed ignores HUP/ERR until MOD");

  /* EPOLL_CTL_MOD rearms. */
  epoll_et_arm(&st);
  ev = epoll_et_peek(req, &st, L_EPOLLIN, 3, 0);
  CHK(ev == L_EPOLLIN, "MOD rearms oneshot");
  epoll_et_commit(req, &st, ev, 3, 0);
  CHK(epoll_et_peek(req, &st, L_EPOLLIN, 4, 0) == 0, "disarmed again");

  /* Combined EPOLLET | EPOLLONESHOT. */
  req = L_EPOLLIN | L_EPOLLET | L_EPOLLONESHOT;
  epoll_et_arm(&st);
  ev = epoll_et_peek(req, &st, L_EPOLLIN, 4, 0);
  CHK(ev == L_EPOLLIN, "ET|ONESHOT fires once");
  epoll_et_commit(req, &st, ev, 4, 0);
  CHK(epoll_et_peek(req, &st, L_EPOLLIN, 5, 0) == 0, "ET|ONESHOT disarmed");
}

static void test_rdhup_and_combined_in_out(void) {
  struct epoll_et_state st;
  epoll_et_arm(&st);
  uint32_t req = L_EPOLLIN | L_EPOLLOUT | L_EPOLLRDHUP | L_EPOLLET;

  /* Socket starts writable. */
  uint32_t ev = epoll_et_peek(req, &st, L_EPOLLOUT, 0, 0);
  CHK(ev == L_EPOLLOUT, "initial EPOLLOUT");
  epoll_et_commit(req, &st, ev, 0, 0);
  CHK(epoll_et_peek(req, &st, L_EPOLLOUT, 0, 0) == 0, "no EPOLLOUT spin");

  /* Data arrives. */
  ev = epoll_et_peek(req, &st, L_EPOLLIN | L_EPOLLOUT, 1, 0);
  CHK(ev == (L_EPOLLIN | L_EPOLLOUT), "RX arrival reports IN|OUT");
  epoll_et_commit(req, &st, ev, 1, 0);

  /* Drain RX completely: rev drops back to EPOLLOUT only. Must NOT fire OUT! */
  CHK(epoll_et_peek(req, &st, L_EPOLLOUT, 1, 0) == 0,
      "draining RX does not spuriously fire EPOLLOUT");

  /* Peer calls shutdown(SHUT_WR): EPOLLIN | EPOLLRDHUP rises! */
  ev = epoll_et_peek(req, &st, L_EPOLLIN | L_EPOLLOUT | L_EPOLLRDHUP, 2, 0);
  CHK(ev == (L_EPOLLIN | L_EPOLLOUT | L_EPOLLRDHUP), "SHUT_WR fires RDHUP");
  epoll_et_commit(req, &st, ev, 2, 0);
  CHK(epoll_et_peek(req, &st, L_EPOLLIN | L_EPOLLOUT | L_EPOLLRDHUP, 2, 0) == 0,
      "RDHUP silent after commit");

  /* If EPOLLRDHUP was NOT requested, it is filtered out. */
  epoll_et_arm(&st);
  ev = epoll_et_peek(L_EPOLLIN, &st, L_EPOLLIN | L_EPOLLRDHUP, 2, 0);
  CHK(ev == L_EPOLLIN, "unrequested EPOLLRDHUP filtered out");
  /* EPOLLERR and EPOLLHUP are ALWAYS delivered even if not requested. */
  epoll_et_arm(&st);
  ev = epoll_et_peek(L_EPOLLIN, &st, L_EPOLLHUP | L_EPOLLERR, 3, 0);
  CHK(ev == (L_EPOLLHUP | L_EPOLLERR), "ERR/HUP always delivered");
}

int main(void) {
  test_epollout_non_spin();
  test_epollin_partial_read_and_new_data();
  test_oneshot_disarm_and_rearm();
  test_rdhup_and_combined_in_out();
  printf("epoll_et_test: %d checks, %d failed\n", g_checks, g_fails);
  return g_fails ? 1 : 0;
}
