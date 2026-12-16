#ifdef KERNEL_MODE_UNIT_TEST

#include "unit_test.h"
#include "pipe.h"
#include "fs.h"
#include "errno.h"
#include "frame.h"
#include "process.h"

// Defined in fs.c but we can include it from fs.h since struct file is what we need
static void test_pipe_alloc(void) {
  uart_puts("  Running test_pipe_alloc...\n");
  tests_run++;

  struct file f0_obj, f1_obj;
  struct file *f0 = &f0_obj;
  struct file *f1 = &f1_obj;
  int res = pipe_alloc(&f0, &f1);
  EXPECT_EQ(res, 0);
  EXPECT_EQ(f0->type, FILE_TYPE_PIPE);
  EXPECT_EQ(f1->type, FILE_TYPE_PIPE);
  EXPECT_EQ(f0->pipe.end, 0); // read end
  EXPECT_EQ(f1->pipe.end, 1); // write end
  ASSERT(f0->pipe.ptr == f1->pipe.ptr);

  struct pipe *p = f0->pipe.ptr;
  EXPECT_EQ(p->reader_count, 1);
  EXPECT_EQ(p->writer_count, 1);
  EXPECT_EQ(p->count, 0);

  // Cleanup by simulating close to avoid leaking in unit tests
  // For now we don't strictly enforce memory leak checks in these simple tests
  pipe_close(p, 0);
  pipe_close(p, 1);
}

static void test_pipe_read_write(void) {
  uart_puts("  Running test_pipe_read_write...\n");
  tests_run++;

  struct file f0_obj, f1_obj;
  struct file *f0 = &f0_obj;
  struct file *f1 = &f1_obj;
  pipe_alloc(&f0, &f1);
  struct pipe *p = f0->pipe.ptr;

  char msg[] = "hello";
  int bytes_written = pipe_write(p, msg, 5, 0);
  EXPECT_EQ(bytes_written, 5);
  EXPECT_EQ(p->count, 5);

  char buf[10] = {0};
  int bytes_read = pipe_read(p, buf, 5, 0);
  EXPECT_EQ(bytes_read, 5);
  EXPECT_EQ(p->count, 0);

  int match = 1;
  for (int i = 0; i < 5; i++) {
    if (buf[i] != msg[i]) match = 0;
  }
  EXPECT_EQ(match, 1);

  pipe_close(p, 0);
  pipe_close(p, 1);
}

static void test_pipe_reopen_and_close(void) {
  uart_puts("  Running test_pipe_reopen_and_close...\n");
  tests_run++;

  struct file f0_obj, f1_obj;
  struct file *f0 = &f0_obj;
  struct file *f1 = &f1_obj;
  pipe_alloc(&f0, &f1);
  struct pipe *p = f0->pipe.ptr;

  // Test reopen
  pipe_reopen(p, 0); // reopen read end
  EXPECT_EQ(p->reader_count, 2);
  pipe_reopen(p, 1); // reopen write end
  EXPECT_EQ(p->writer_count, 2);

  // Test close
  pipe_close(p, 0);
  EXPECT_EQ(p->reader_count, 1);
  pipe_close(p, 1);
  EXPECT_EQ(p->writer_count, 1);

  // Cleanup remaining
  pipe_close(p, 0);
  EXPECT_EQ(p->reader_count, 0);
  pipe_close(p, 1);
  EXPECT_EQ(p->writer_count, 0);
}

static void test_pipe_available(void) {
  uart_puts("  Running test_pipe_available...\n");
  tests_run++;

  struct file f0_obj, f1_obj;
  struct file *f0 = &f0_obj;
  struct file *f1 = &f1_obj;
  pipe_alloc(&f0, &f1);
  struct pipe *p = f0->pipe.ptr;

  EXPECT_EQ(pipe_available(p), 0);

  char msg[] = "abc";
  pipe_write(p, msg, 3, 0);

  EXPECT_EQ(pipe_available(p), 3);

  // Close writer, pipe still has data
  pipe_close(p, 1);
  EXPECT_EQ(pipe_available(p), 3);

  // Read data
  char buf[10];
  pipe_read(p, buf, 3, 0);

  // Now pipe is empty and writer is closed -> EOF (-1)
  EXPECT_EQ(pipe_available(p), -1);

  pipe_close(p, 0);
}

static void test_pipe_direct_packets(void) {
  uart_puts("  Running test_pipe_direct_packets...\n");
  tests_run++;

  uint64_t frames_before = frame_free_count();
  struct file f0_obj, f1_obj;
  struct file *f0 = &f0_obj;
  struct file *f1 = &f1_obj;
  EXPECT_EQ(pipe_alloc_ex(&f0, &f1, 1), 0);
  struct pipe *p = f0->pipe.ptr;

  /* 0-byte direct write is a no-op (no empty packet, no pkt_ring leak). */
  char zx[2] = {'x', 0};
  struct pipe_seg zsg = {(const uint8_t *)zx, 0};
  EXPECT_EQ(pipe_writev_ex(p, &zsg, 1, PIPE_RW_NONBLOCK | PIPE_RW_DIRECT, 0, 0), 0);
  EXPECT_EQ(pipe_available(p), 0);
  char buf[32];
  EXPECT_EQ(pipe_read_ex(p, buf, sizeof(buf), PIPE_RW_NONBLOCK), -EAGAIN);

  /* Two discrete packets: short read discards remainder of first packet.
     The payloads are local char arrays, not pointer-initialised string
     literals: on the flat ARM64 image the kernel runs at a Limine slide
     without relocations, so a const struct in .rodata holds a stale
     absolute pointer (reads as zero). */
  char hello[6] = {'H', 'E', 'L', 'L', 'O', 0};
  char world[8] = {'W', 'O', 'R', 'L', 'D', '!', '!', 0};
  struct pipe_seg s1 = {(const uint8_t *)hello, 5};
  struct pipe_seg s2 = {(const uint8_t *)world, 7};
  EXPECT_EQ(pipe_writev_ex(p, &s1, 1, PIPE_RW_NONBLOCK | PIPE_RW_DIRECT, 0, 0), 5);
  EXPECT_EQ(pipe_writev_ex(p, &s2, 1, PIPE_RW_NONBLOCK | PIPE_RW_DIRECT, 0, 0), 7);
  EXPECT_EQ(pipe_available(p), 12);

  for (int i = 0; i < (int)sizeof(buf); i++) buf[i] = 0;
  EXPECT_EQ(pipe_read_ex(p, buf, 2, PIPE_RW_NONBLOCK), 2);
  EXPECT_EQ(buf[0], 'H');
  EXPECT_EQ(buf[1], 'E');
  EXPECT_EQ(pipe_available(p), 7);

  for (int i = 0; i < (int)sizeof(buf); i++) buf[i] = 0;
  EXPECT_EQ(pipe_read_ex(p, buf, sizeof(buf), PIPE_RW_NONBLOCK), 7);
  EXPECT_EQ(buf[0], 'W');
  EXPECT_EQ(buf[6], '!');
  EXPECT_EQ(pipe_available(p), 0);
  EXPECT_EQ(pipe_read_ex(p, buf, sizeof(buf), PIPE_RW_NONBLOCK), -EAGAIN);

  /* Mixed stream + packet transitions never coalesce across packet boundaries. */
  char ab[3] = {'A', 'B', 0};
  char cd[3] = {'C', 'D', 0};
  char ef[3] = {'E', 'F', 0};
  struct pipe_seg m1 = {(const uint8_t *)ab, 2};
  struct pipe_seg m2 = {(const uint8_t *)cd, 2};
  struct pipe_seg m3 = {(const uint8_t *)ef, 2};
  EXPECT_EQ(pipe_writev_ex(p, &m1, 1, PIPE_RW_NONBLOCK, 0, 0), 2);
  EXPECT_EQ(pipe_writev_ex(p, &m2, 1, PIPE_RW_NONBLOCK | PIPE_RW_DIRECT, 0, 0), 2);
  EXPECT_EQ(pipe_writev_ex(p, &m3, 1, PIPE_RW_NONBLOCK, 0, 0), 2);
  EXPECT_EQ(pipe_read_ex(p, buf, 16, PIPE_RW_NONBLOCK), 2);
  EXPECT_EQ(buf[0], 'A');
  EXPECT_EQ(buf[1], 'B');
  EXPECT_EQ(pipe_read_ex(p, buf, 16, PIPE_RW_NONBLOCK), 2);
  EXPECT_EQ(buf[0], 'C');
  EXPECT_EQ(buf[1], 'D');
  EXPECT_EQ(pipe_read_ex(p, buf, 16, PIPE_RW_NONBLOCK), 2);
  EXPECT_EQ(buf[0], 'E');
  EXPECT_EQ(buf[1], 'F');

  /* Large >PIPE_BUF_ATOMIC write caps each packet at PIPE_BUF_ATOMIC (4096). */
  if (p->cap >= 8192U) {
    static uint8_t big_w[4100];
    static uint8_t big_r[4100];
    for (int i = 0; i < 4100; i++) big_w[i] = (uint8_t)(i & 0xFF);
    struct pipe_seg bsg1 = {big_w, 4100};
    struct pipe_seg bsg2 = {big_w + 4096, 4};
    EXPECT_EQ(pipe_writev_ex(p, &bsg1, 1, PIPE_RW_DIRECT, 0, 0), 4096);
    EXPECT_EQ(pipe_writev_ex(p, &bsg2, 1, PIPE_RW_DIRECT, 0, 0), 4);
    EXPECT_EQ(pipe_read_ex(p, big_r, sizeof(big_r), PIPE_RW_NONBLOCK), 4096);
    EXPECT_EQ(pipe_read_ex(p, big_r, sizeof(big_r), PIPE_RW_NONBLOCK), 4);
    EXPECT_EQ(big_r[0], (uint8_t)(4096 & 0xFF));
    EXPECT_EQ(big_r[3], (uint8_t)(4099 & 0xFF));
  }

  /* Packet ring capacity (PIPE_PKT_CAP=2048): full -> -EAGAIN, drain -> writable. */
  if (p->cap >= (uint32_t)PIPE_PKT_CAP * 2U) {
    uint8_t one = 0x5A;
    struct pipe_seg osg = {&one, 1};
    for (int k = 0; k < PIPE_PKT_CAP; k++)
      EXPECT_EQ(pipe_writev_ex(p, &osg, 1, PIPE_RW_NONBLOCK | PIPE_RW_DIRECT, 0, 0), 1);
    EXPECT_EQ(pipe_writable(p), 0);
    EXPECT_EQ(pipe_writev_ex(p, &osg, 1, PIPE_RW_NONBLOCK | PIPE_RW_DIRECT, 0, 0), -EAGAIN);
    EXPECT_EQ(pipe_read_ex(p, buf, 1, PIPE_RW_NONBLOCK), 1);
    EXPECT_EQ(pipe_writable(p), 1);
    for (int k = 1; k < PIPE_PKT_CAP; k++)
      EXPECT_EQ(pipe_read_ex(p, buf, 1, PIPE_RW_NONBLOCK), 1);
    EXPECT_EQ(pipe_available(p), 0);
  }

  pipe_close(p, 0);
  pipe_close(p, 1);
  EXPECT_EQ((uint64_t)p->pkt_ring, 0ULL);
  EXPECT_EQ(p->pkt_ring_phys, 0ULL);
  EXPECT_EQ(frame_free_count(), frames_before);
}

void pipe_test_suite(void) {
  uart_puts("pipe_test_suite:\n");
  test_pipe_alloc();
  test_pipe_read_write();
  test_pipe_reopen_and_close();
  test_pipe_available();
  test_pipe_direct_packets();
}

#endif // KERNEL_MODE_UNIT_TEST
