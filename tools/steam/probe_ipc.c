/* tools/steam/probe_ipc.c — SysV semaphore semantics on the compat track.
 *
 * The Steam client is what forced semget/semop/semctl into the kernel
 * (linux_compat_shm.c), and a client that only *starts* is not proof the
 * semantics are right: a semaphore that never blocks, never wakes, or lets a
 * counter go negative would show up later as a wedged thread pool.  This probe
 * pins the behaviours with assertions and a machine-checkable summary line, and
 * runs as the guest's only wave member so nothing can mask it.
 *
 * Rows are [IPC] ... ; the verdict is the final "[IPC] done failures=N".
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/sem.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

static int fails;

static void check(const char *what, long got, long want) {
  int ok = (got == want);
  if (!ok) fails++;
  printf("[IPC] %-46s got=%ld want=%ld %s\n", what, got, want, ok ? "ok" : "FAIL");
}

static long now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void *release_after(void *arg) {
  struct {
    int id;
    long delay_ms;
    short op;
  } *r = arg;
  usleep((useconds_t)r->delay_ms * 1000);
  struct sembuf b = {0, r->op, 0};
  semop(r->id, &b, 1);
  return 0;
}

int main(void) {
  printf("[IPC] start\n");

  int id = semget(IPC_PRIVATE, 1, 0666 | IPC_CREAT);
  printf("[IPC] semget id=%d errno=%d\n", id, errno);
  if (id < 0) {
    printf("[IPC] done failures=%d (cannot continue without a set)\n", fails + 1);
    return 1;
  }

  union semun {
    int val;
    struct semid_ds *buf;
    unsigned short *array;
  } u;
  u.val = 0;
  check("GETVAL initial", semctl(id, 0, GETVAL, u), 0);
  u.val = 5;
  check("SETVAL 5", semctl(id, 0, SETVAL, u), 0);
  check("GETVAL after SETVAL", semctl(id, 0, GETVAL, u), 5);

  /* Take all five without blocking, then a sixth must answer EAGAIN. */
  struct sembuf take5 = {0, -5, 0};
  check("semop(-5)", semop(id, &take5, 1), 0);
  struct sembuf take1_nw = {0, -1, IPC_NOWAIT};
  errno = 0;
  int r_nw = semop(id, &take1_nw, 1);
  int e_nw = errno;
  check("semop(-1, IPC_NOWAIT) on empty", r_nw, -1);
  check("  ...errno", e_nw, EAGAIN);

  /* Blocking take: the helper adds one after 150 ms, so the wait must both
   * BLOCK (elapsed > 100 ms) and WAKE (return 0). */
  pthread_t th;
  struct {
    int id;
    long delay_ms;
    short op;
  } rel = {id, 150, 1};
  pthread_create(&th, 0, release_after, &rel);
  struct sembuf take1 = {0, -1, 0};
  long t0 = now_ms();
  int r = semop(id, &take1, 1);
  long dt = now_ms() - t0;
  pthread_join(th, 0);
  check("blocking semop(-1) return", r, 0);
  printf("[IPC] %-46s got=%ldms %s\n", "blocking semop waited >100 ms", dt,
         dt > 100 ? "ok" : "FAIL");
  if (dt <= 100) fails++;
  check("GETVAL after block", semctl(id, 0, GETVAL, u), 0);

  /* "Wait for zero": a counter already at zero must return at once; a non-zero
   * counter must block until the helper drops it. */
  struct sembuf wait0 = {0, 0, 0};
  check("semop(op=0) on zero", semop(id, &wait0, 1), 0);

  u.val = 2;
  semctl(id, 0, SETVAL, u);
  struct {
    int id;
    long delay_ms;
    short op;
  } rel2 = {id, 150, -2};
  pthread_create(&th, 0, release_after, &rel2);
  t0 = now_ms();
  r = semop(id, &wait0, 1);
  dt = now_ms() - t0;
  pthread_join(th, 0);
  check("semop(op=0) waited for zero (return)", r, 0);
  printf("[IPC] %-46s got=%ldms before=2 %s\n", "semop(op=0) blocked", dt,
         dt > 100 ? "ok" : "FAIL");
  if (dt <= 100) fails++;

  /* ERANGE: raising past SEMVMX must fail and leave the value alone. */
  u.val = 32000;
  semctl(id, 0, SETVAL, u);
  struct sembuf big = {0, 1000, 0};
  int r_big = semop(id, &big, 1);
  int e_big = errno;
  check("semop(+1000) past SEMVMX", r_big, -1);
  check("  ...errno", e_big, ERANGE);
  check("value unchanged after ERANGE", semctl(id, 0, GETVAL, u), 32000);

  /* SETALL/GETALL round trip. */
  unsigned short vals[1];
  vals[0] = 7;
  u.array = vals;
  check("SETALL", semctl(id, 0, SETALL, u), 0);
  unsigned short got = 0;
  u.array = &got;
  check("GETALL", semctl(id, 0, GETALL, u), 0);
  check("GETALL value", got, 7);

  /* A second process must share the set by key (IPC_PRIVATE is per-caller). */
  int keyed = semget(0x5EA0001, 1, 0666 | IPC_CREAT);
  int keyed2 = semget(0x5EA0001, 1, 0666 | IPC_CREAT);
  printf("[IPC] keyed semget %d then %d\n", keyed, keyed2);
  check("keyed semget is stable", keyed2, keyed);
  semctl(keyed, 0, IPC_RMID, u);
  errno = 0;
  struct sembuf noop = {0, 0, 0};
  int r_rm = semop(keyed, &noop, 1);
  int e_rm = errno;
  check("semop after IPC_RMID", r_rm, -1);
  check("  ...errno", e_rm, EINVAL);

  check("IPC_RMID on the private set", semctl(id, 0, IPC_RMID, u), 0);

  printf("[IPC] done failures=%d\n", fails);
  return fails ? 1 : 0;
}
