#ifdef KERNEL_MODE_UNIT_TEST

#include "unit_test.h"
#include "virtio_input.h"
#include "process.h"

extern int virtio_input_inject_events(const struct virtio_input_event *evs, int count);

static void test_virtio_input_get_events(void) {
  uart_puts("  Running test_virtio_input_get_events...\n");
  tests_run++;
  struct virtio_input_event buf[10];
  int count = virtio_input_get_events(buf, 10);
  // Should safely return 0 or events without crashing
  if (count < 0) {
    uart_puts("EXPECT_EQ FAILED: count >= 0\n");
    tests_failed++;
  }
}

static void test_virtio_input_poll_key_and_events(void) {
  uart_puts("  Running test_virtio_input_poll_key_and_events...\n");
  tests_run++;
  ASSERT(virtio_input_poll_key() != 0);
  int kb = poll_key_bit(virtio_input_poll_key());
  ASSERT(kb >= 0 && kb < 63);

  /* Drain any residual boot events. */
  struct virtio_input_event drain[32];
  while (virtio_input_get_events(drain, 32) > 0) {}
  EXPECT_EQ(virtio_input_has_events(), 0);

  uint32_t gen0 = virtio_input_rx_gen();
  uint64_t seq0 = poll_seq_snapshot();
  struct virtio_input_event pkt[2] = {
      { EV_KEY, 30, 1 },
      { EV_SYN, 0, 0 },
  };
  EXPECT_EQ(virtio_input_inject_events(pkt, 2), 0);
  EXPECT_EQ(virtio_input_has_events(), 1);
  ASSERT(virtio_input_rx_gen() > gen0);
  ASSERT(poll_seq_snapshot() > seq0);

  int got = virtio_input_get_events(drain, 4);
  EXPECT_EQ(got, 2);
  EXPECT_EQ(drain[0].type, EV_KEY);
  EXPECT_EQ(drain[0].code, 30);
  EXPECT_EQ(drain[1].type, EV_SYN);
  EXPECT_EQ(virtio_input_has_events(), 0);
}

void virtio_input_test_suite(void) {
  uart_puts("virtio_input_test_suite:\n");
  test_virtio_input_get_events();
  test_virtio_input_poll_key_and_events();
}

#endif // KERNEL_MODE_UNIT_TEST
