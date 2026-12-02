/*
 * inotify_test.c - Portable host unit test for Gate C2 inotify(7).
 *
 * Compiles src/kernel/linux_compat_inotify.c with -DINOTIFY_HOST_TEST and
 * verifies the production wire encoder, 4-byte alignment, NUL-padding,
 * short-buffer -EINVAL non-destruction, FIONREAD byte accounting, duplicate
 * coalescing, IN_Q_OVERFLOW, watch path normalization, parent vs direct
 * matching, IN_ISDIR, rename matching non-zero cookies, IN_DELETE_SELF +
 * IN_IGNORED, IN_ONESHOT, IN_MASK_ADD / IN_MASK_CREATE, and cleanup.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "linux_compat_inotify.h"

extern int l_inotify_host_read(int slot, void *buf, int size);
extern int l_inotify_host_notify_count(int slot);
extern int l_inotify_host_watch_count(void);
extern void vfs_notify_event(const char *abs_path, uint32_t events, int is_dir);
extern void vfs_notify_rename(const char *old_abs, const char *new_abs, int is_dir);

#define VFS_EV_MODIFY      0x00000002u
#define VFS_EV_ATTRIB      0x00000004u
#define VFS_EV_CLOSE_WRITE 0x00000008u
#define VFS_EV_CREATE      0x00000100u
#define VFS_EV_DELETE      0x00000200u

static int g_checks = 0, g_fails = 0;

#define CHK(cond, msg)                                                   \
  do {                                                                   \
    g_checks++;                                                          \
    if (!(cond)) {                                                       \
      fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));  \
      g_fails++;                                                         \
    }                                                                    \
  } while (0)

static uint32_t get32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static void test_flags_and_errors(void) {
  CHK(l_inotify_new(0x1234) < 0, "bad init1 flags rejected");
  int s = l_inotify_new(L_IN_NONBLOCK | L_IN_CLOEXEC);
  CHK(s >= 0, "valid init1 succeeds");
  CHK(l_inotify_avail(s) == 0, "empty FIONREAD == 0");
  CHK(l_inotify_ready(s) == 0, "empty ready == 0");

  uint8_t buf[64];
  CHK(l_inotify_host_read(s, buf, 12) == -22, "read <16 returns -EINVAL");
  CHK(l_inotify_host_read(s, buf, sizeof buf) == -11, "empty read returns -EAGAIN");

  CHK(l_inotify_add_watch(s, "/tmp", 0, 1) == -22, "zero mask -> -EINVAL");
  CHK(l_inotify_add_watch(s, "/tmp", L_IN_CREATE | L_IN_MASK_ADD | L_IN_MASK_CREATE, 1) == -22,
      "MASK_ADD|MASK_CREATE -> -EINVAL");
  CHK(l_inotify_add_watch(s, "/tmp/f", L_IN_CREATE | L_IN_ONLYDIR, 0) == -20,
      "IN_ONLYDIR on non-dir -> -ENOTDIR");
  CHK(l_inotify_rm_watch(s, 999) == -22, "rm_watch unknown wd -> -EINVAL");

  l_inotify_release(s);
  CHK(l_inotify_host_watch_count() == 0, "watch count 0 after release");
}

static void test_wire_alignment_and_events(void) {
  int s = l_inotify_new(L_IN_NONBLOCK);
  CHK(s >= 0, "init");

  /* Trailing slashes normalized! */
  int wd = l_inotify_add_watch(
      s, "/tmp/work///",
      L_IN_CREATE | L_IN_DELETE | L_IN_MODIFY | L_IN_CLOSE_WRITE |
          L_IN_ATTRIB | L_IN_MOVED_FROM | L_IN_MOVED_TO,
      1);
  CHK(wd == 1, "first wd == 1");
  CHK(l_inotify_add_watch(s, "/tmp/work", L_IN_CREATE | L_IN_MASK_CREATE, 1) == -17,
      "MASK_CREATE on existing -> -EEXIST");
  CHK(l_inotify_add_watch(s, "/tmp/work", L_IN_ATTRIB | L_IN_MASK_ADD, 1) == wd,
      "MASK_ADD returns same wd");

  /* Name lengths 1 ("a"), 3 ("abc"), 4 ("abcd") -> aligned len 4, 4, 8. */
  vfs_notify_event("/tmp/work/a", VFS_EV_CREATE, 0);
  vfs_notify_event("/tmp/work/abc", VFS_EV_MODIFY, 0);
  vfs_notify_event("/tmp/work/abc", VFS_EV_MODIFY, 0); /* coalesced! */
  vfs_notify_event("/tmp/work/abcd", VFS_EV_CLOSE_WRITE, 0);
  vfs_notify_event("/tmp/work/sub", VFS_EV_CREATE, 1);

  int expect_bytes = (16 + 4) + (16 + 4) + (16 + 8) + (16 + 4);
  CHK(l_inotify_avail(s) == expect_bytes, "FIONREAD matches exact coalesced bytes");
  CHK(l_inotify_ready(s) == 1, "ready == 1 when queued");

  uint8_t buf[256];
  memset(buf, 0xAA, sizeof buf);
  /* Short buffer smaller than first record (20 bytes) -> -EINVAL, non-destructive! */
  CHK(l_inotify_host_read(s, buf, 18) == -22, "short buf -> -EINVAL");
  CHK(l_inotify_avail(s) == expect_bytes, "short buf did not consume queue");

  int got = l_inotify_host_read(s, buf, sizeof buf);
  CHK(got == expect_bytes, "read returned all 4 records");
  CHK(l_inotify_avail(s) == 0, "FIONREAD 0 after drain");

  /* Verify record 1: "a\0\0\0" (len 4, NUL-padded). */
  CHK((int32_t)get32(buf + 0) == wd, "rec1 wd");
  CHK(get32(buf + 4) == L_IN_CREATE, "rec1 mask IN_CREATE");
  CHK(get32(buf + 8) == 0, "rec1 cookie 0");
  CHK(get32(buf + 12) == 4, "rec1 len 4");
  CHK(buf[16] == 'a' && buf[17] == 0 && buf[18] == 0 && buf[19] == 0, "rec1 NUL pad");

  /* Record 2: "abc\0" (len 4). */
  int o = 20;
  CHK(get32(buf + o + 4) == L_IN_MODIFY, "rec2 mask IN_MODIFY");
  CHK(get32(buf + o + 12) == 4, "rec2 len 4");
  CHK(strcmp((const char *)(buf + o + 16), "abc") == 0, "rec2 name");

  /* Record 3: "abcd\0\0\0\0" (len 8, since 4+1=5 -> rounded to 8!). */
  o += 20;
  CHK(get32(buf + o + 4) == L_IN_CLOSE_WRITE, "rec3 mask IN_CLOSE_WRITE");
  CHK(get32(buf + o + 12) == 8, "rec3 len 8");
  CHK(strcmp((const char *)(buf + o + 16), "abcd") == 0, "rec3 name");
  CHK(buf[o + 20] == 0 && buf[o + 21] == 0 && buf[o + 22] == 0 && buf[o + 23] == 0,
      "rec3 NUL pad");

  /* Record 4: dir "sub\0" with IN_ISDIR. */
  o += 24;
  CHK(get32(buf + o + 4) == (L_IN_CREATE | L_IN_ISDIR), "rec4 IN_CREATE|IN_ISDIR");
  CHK(get32(buf + o + 12) == 4, "rec4 len 4");
  CHK(strcmp((const char *)(buf + o + 16), "sub") == 0, "rec4 name");

  /* Rename: IN_MOVED_FROM + IN_MOVED_TO with matching non-zero cookie. */
  vfs_notify_rename("/tmp/work/abcd", "/tmp/work/efgh", 0);
  got = l_inotify_host_read(s, buf, sizeof buf);
  CHK(got == 48, "rename emitted 2x24B events");
  uint32_t c1 = get32(buf + 8);
  uint32_t c2 = get32(buf + 24 + 8);
  CHK(get32(buf + 4) == L_IN_MOVED_FROM, "MOVED_FROM");
  CHK(get32(buf + 24 + 4) == L_IN_MOVED_TO, "MOVED_TO");
  CHK(c1 != 0 && c1 == c2, "matching non-zero rename cookie");
  CHK(strcmp((const char *)(buf + 16), "abcd") == 0, "old name");
  CHK(strcmp((const char *)(buf + 24 + 16), "efgh") == 0, "new name");

  /* Direct watch: IN_MOVE_SELF updates path; IN_DELETE_SELF auto-ignores. */
  int wf = l_inotify_add_watch(s, "/tmp/work/efgh",
                               L_IN_MOVE_SELF | L_IN_DELETE_SELF, 0);
  CHK(wf == 2, "direct watch wd == 2");
  vfs_notify_rename("/tmp/work/efgh", "/tmp/work/ijkl", 0);
  got = l_inotify_host_read(s, buf, sizeof buf);
  int saw_mself = 0;
  for (int p = 0; p < got; ) {
    int32_t w = (int32_t)get32(buf + p);
    uint32_t m = get32(buf + p + 4);
    uint32_t l = get32(buf + p + 12);
    if (w == wf && m == L_IN_MOVE_SELF && l == 0) saw_mself = 1;
    p += (int)(16u + l);
  }
  CHK(saw_mself == 1, "IN_MOVE_SELF received on direct watch");

  /* Deleting the moved path must still match direct watch & auto-ignore! */
  vfs_notify_event("/tmp/work/ijkl", VFS_EV_DELETE, 0);
  got = l_inotify_host_read(s, buf, sizeof buf);
  int saw_dself = 0, saw_ign = 0, saw_pdel = 0;
  for (int p = 0; p < got; ) {
    int32_t w = (int32_t)get32(buf + p);
    uint32_t m = get32(buf + p + 4);
    uint32_t l = get32(buf + p + 12);
    if (w == wd && m == L_IN_DELETE) saw_pdel = 1;
    if (w == wf && m == L_IN_DELETE_SELF && l == 0) saw_dself = 1;
    if (w == wf && m == L_IN_IGNORED && l == 0) saw_ign = 1;
    p += (int)(16u + l);
  }
  CHK(saw_pdel && saw_dself && saw_ign, "DELETE + DELETE_SELF + IN_IGNORED");
  CHK(l_inotify_rm_watch(s, wf) == -22, "deleted direct watch already removed");

  /* IN_ONESHOT fires once then emits IN_IGNORED. */
  int w1 = l_inotify_add_watch(s, "/tmp/once", L_IN_CREATE | L_IN_ONESHOT, 1);
  CHK(w1 == 3, "oneshot wd == 3");
  vfs_notify_event("/tmp/once/x", VFS_EV_CREATE, 0);
  vfs_notify_event("/tmp/once/y", VFS_EV_CREATE, 0); /* watch already gone */
  got = l_inotify_host_read(s, buf, sizeof buf);
  CHK(got == (16 + 4) + 16, "oneshot: 1 event + IN_IGNORED");
  CHK(get32(buf + 4) == L_IN_CREATE, "oneshot event");
  CHK(get32(buf + 20 + 4) == L_IN_IGNORED, "oneshot IN_IGNORED");

  /* rm_watch emits IN_IGNORED. */
  CHK(l_inotify_rm_watch(s, wd) == 0, "rm_watch succeeds");
  got = l_inotify_host_read(s, buf, sizeof buf);
  CHK(got == 16 && (int32_t)get32(buf) == wd && get32(buf + 4) == L_IN_IGNORED,
      "rm_watch emits IN_IGNORED");

  l_inotify_release(s);
  CHK(l_inotify_host_watch_count() == 0, "clean watch count");
}

static void test_overflow_and_ring_wrap(void) {
  int s = l_inotify_new(L_IN_NONBLOCK);
  CHK(s >= 0, "init overflow");
  int wd = l_inotify_add_watch(s, "/tmp/ov", L_IN_CREATE, 1);
  CHK(wd == 1, "wd");

  /* Flood > 4096 bytes of distinct filenames -> must trigger IN_Q_OVERFLOW. */
  char p[64];
  for (int i = 0; i < 300; i++) {
    snprintf(p, sizeof p, "/tmp/ov/file_%04d", i);
    vfs_notify_event(p, VFS_EV_CREATE, 0);
  }
  uint8_t buf[4096];
  int got = l_inotify_host_read(s, buf, sizeof buf);
  CHK(got > 0, "drained overflowed ring");
  int saw_ov = 0;
  for (int off = 0; off < got; ) {
    int32_t w = (int32_t)get32(buf + off);
    uint32_t m = get32(buf + off + 4);
    uint32_t l = get32(buf + off + 12);
    if (w == -1 && m == L_IN_Q_OVERFLOW && l == 0) saw_ov = 1;
    off += (int)(16u + l);
  }
  CHK(saw_ov == 1, "IN_Q_OVERFLOW appended with wd=-1");
  CHK(l_inotify_avail(s) == 0, "ring empty after full drain");

  /* Wrap-around test: push/drain repeatedly across 4096-byte boundary. */
  for (int round = 0; round < 50; round++) {
    snprintf(p, sizeof p, "/tmp/ov/wrap_%04d_longname", round);
    uint32_t g0 = l_inotify_rx_gen(s);
    vfs_notify_event(p, VFS_EV_CREATE, 0);
    CHK(l_inotify_rx_gen(s) == g0 + 1, "rx_gen bumped on enqueue");
    got = l_inotify_host_read(s, buf, sizeof buf);
    CHK(got > 16, "wrap read ok");
    CHK(strcmp((const char *)(buf + 16), p + 8) == 0, "wrap name intact");
  }

  l_inotify_release(s);
  CHK(l_inotify_host_watch_count() == 0, "clean watch count");
}

int main(void) {
  test_flags_and_errors();
  test_wire_alignment_and_events();
  test_overflow_and_ring_wrap();
  printf("inotify_test: %d checks, %d failed\n", g_checks, g_fails);
  return g_fails ? 1 : 0;
}
