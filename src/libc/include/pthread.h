#ifndef HOBBYOS_PTHREAD_H
#define HOBBYOS_PTHREAD_H

/* P1 (docs/browser/p1-threads-design.md section 6): the pthread surface.
 * musl model: pthread_t is a pointer to the thread's TCB; create/exit go
 * through the kernel thread syscalls (72-75) and join/detach are pure user
 * space on top of futex-lite.  Implementation: src/libc/src/pthread.c.
 *
 * Supported: create/join/detach/exit/self/equal; mutex (normal, recursive,
 * static initializers); cond (signal/broadcast/timedwait — P3.2 added
 * timedwait for libc++'s condition_variable::wait_for);
 * once; rwlock; barrier; keys (with destructors run at thread exit);
 * attr (detachstate + stacksize; everything else reports ENOTSUP).
 *
 * POSIX thread functions return the error number (not -1/errno). */

#include <stddef.h>
#include <time.h>
#include <sched.h>   /* cpu_set_t for the _np affinity pair (M4/L5) */

#ifdef __cplusplus
extern "C" {
#endif

  struct __ho_tcb;
  typedef struct __ho_tcb *pthread_t;

  /* ---- detachstate ------------------------------------------------------- */
#define PTHREAD_CREATE_JOINABLE 0
#define PTHREAD_CREATE_DETACHED 1

  /* ---- attributes --------------------------------------------------------- */
  typedef struct {
    int detachstate;
    size_t stacksize;
    /* L8 ABI ext: explicit stack region (base + size, NULL = kernel/libc
     * allocated).  Backs pthread_attr_setstack/getstack and
     * pthread_getattr_np() (WebKit StackBounds UNIX branch). */
    void *stackaddr;
  } pthread_attr_t;

  /* ---- mutex -------------------------------------------------------------- */
  /* __word is the futex word: 0 free, 1 locked, 2 locked + waiters.  For
   * recursive mutexes it packs ((tid + 1) << 8) | count instead. */
  typedef struct {
    volatile int __word;
    volatile int __type;
  } pthread_mutex_t;

  /* ---- cancellation ------------------------------------------------------ */
#define PTHREAD_CANCEL_ENABLE 0
#define PTHREAD_CANCEL_DISABLE 1
#define PTHREAD_CANCEL_DEFERRED 0
#define PTHREAD_CANCEL_ASYNCHRONOUS 1
#define PTHREAD_CANCELED ((void *)-1)
  int pthread_cancel(pthread_t thread);
  int pthread_setcancelstate(int state, int *oldstate);
  int pthread_setcanceltype(int type, int *oldtype);
  void pthread_testcancel(void);
  int pthread_atfork(void (*prepare)(void), void (*parent)(void), void (*child)(void));
  int pthread_kill(pthread_t thread, int sig);

#define PTHREAD_MUTEX_NORMAL 0
#define PTHREAD_MUTEX_RECURSIVE 1
#define PTHREAD_MUTEX_ERRORCHECK 2
#define PTHREAD_MUTEX_DEFAULT PTHREAD_MUTEX_NORMAL

  /* scheduling attributes (attr setters accept them; the scheduler does
   * not implement policies yet) */
#define PTHREAD_INHERIT_SCHED 0
#define PTHREAD_EXPLICIT_SCHED 1

#define PTHREAD_MUTEX_INITIALIZER {0, 0}
#define PTHREAD_RECURSIVE_MUTEX_INITIALIZER {0, PTHREAD_MUTEX_RECURSIVE}

  typedef struct {
    int type;
  } pthread_mutexattr_t;

  /* ---- cond --------------------------------------------------------------- */
  /* Sequence counter + futex: wait snapshots __seq, unlocks, parks while the
   * counter is unchanged; signal/broadcast bump it and wake.  Lost signals
   * cannot happen (snapshot happens before the park) and a broadcast wakes
   * every waiter. */
  typedef struct {
    volatile int __seq;
  } pthread_cond_t;

#define PTHREAD_COND_INITIALIZER {0}

  typedef struct {
    int __dummy;
  } pthread_condattr_t;

  /* ---- once --------------------------------------------------------------- */
  typedef struct {
    volatile int __state; /* 0 untried, 1 running, 2 done */
  } pthread_once_t;

#define PTHREAD_ONCE_INIT {0}

  /* ---- rwlock ------------------------------------------------------------- */
  /* One word: bit 30 = writer held, low bits = reader count.  Read-mostly
   * correctness over fairness (a writer can be overtaken by late readers —
   * documented). */
  typedef struct {
    volatile int __word;
  } pthread_rwlock_t;

#define PTHREAD_RWLOCK_INITIALIZER {0}

  typedef struct {
    int __dummy;
  } pthread_rwlockattr_t;

  /* ---- barrier ------------------------------------------------------------ */
  typedef struct {
    volatile int __count;
    volatile int __gen;
    int __total;
  } pthread_barrier_t;

  typedef struct {
    int __dummy;
  } pthread_barrierattr_t;

#define PTHREAD_BARRIER_SERIAL_THREAD (-1)

  /* ---- keys --------------------------------------------------------------- */
  typedef unsigned int pthread_key_t;

  /* ---- attr --------------------------------------------------------------- */
  int pthread_attr_init(pthread_attr_t *attr);
  int pthread_attr_destroy(pthread_attr_t *attr);
  int pthread_attr_setdetachstate(pthread_attr_t *attr, int detachstate);
  int pthread_attr_getdetachstate(const pthread_attr_t *attr, int *detachstate);
  int pthread_attr_setstacksize(pthread_attr_t *attr, size_t stacksize);
  int pthread_attr_getstacksize(const pthread_attr_t *attr, size_t *stacksize);
  int pthread_attr_setstack(pthread_attr_t *attr, void *stackaddr,
                            size_t stacksize);
  int pthread_attr_getstack(const pthread_attr_t *attr, void **stackaddr,
                            size_t *stacksize);
  int pthread_attr_setinheritsched(pthread_attr_t *attr, int inheritsched);
  int pthread_attr_setschedpolicy(pthread_attr_t *attr, int policy);
  int pthread_attr_setguardsize(pthread_attr_t *attr, size_t guardsize);
  /* L8 ABI ext: snapshot a thread's attrs (detachstate + its stack region)
   * — the glibc pthread_getattr_np() WebKit's StackBounds UNIX branch
   * calls.  For the main thread the stack region is the kernel-created one
   * (SYS_GETSTACK, row 88); for created threads the TCB's region. */
  int pthread_getattr_np(pthread_t thread, pthread_attr_t *attr);

  /* ---- threads ------------------------------------------------------------ */
  int pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                     void *(*start_routine)(void *), void *arg);
  int pthread_join(pthread_t thread, void **retval);
  int pthread_detach(pthread_t thread);
  void pthread_exit(void *retval);
  /* ---- cancellation cleanup handlers (glibc macros) --------------------
   * Push/pop are macros by POSIX; the buffer lives in the caller's block.
   * pthread.c runs the remaining handlers on pthread_exit(). */
  struct _pthread_cleanup_buffer {
    void (*routine)(void *);
    void *arg;
    struct _pthread_cleanup_buffer *prev;
  };
  void __pthread_cleanup_push(struct _pthread_cleanup_buffer *buf,
                              void (*routine)(void *), void *arg);
  void __pthread_cleanup_pop(struct _pthread_cleanup_buffer *buf, int execute);
#define pthread_cleanup_push(routine, arg) \
  do { \
    struct _pthread_cleanup_buffer _hb_cleanup_buf; \
    __pthread_cleanup_push(&_hb_cleanup_buf, (routine), (arg));
#define pthread_cleanup_pop(execute) \
    __pthread_cleanup_pop(&_hb_cleanup_buf, (execute)); \
  } while (0)


  pthread_t pthread_self(void);
  int pthread_equal(pthread_t t1, pthread_t t2);

  /* ---- mutex -------------------------------------------------------------- */
  int pthread_mutex_init(pthread_mutex_t *mutex, const pthread_mutexattr_t *attr);
  int pthread_mutex_destroy(pthread_mutex_t *mutex);
  int pthread_mutex_lock(pthread_mutex_t *mutex);
  int pthread_mutex_trylock(pthread_mutex_t *mutex);
  int pthread_mutex_unlock(pthread_mutex_t *mutex);
  int pthread_mutexattr_init(pthread_mutexattr_t *attr);
  int pthread_mutexattr_destroy(pthread_mutexattr_t *attr);
  int pthread_mutexattr_settype(pthread_mutexattr_t *attr, int type);
  int pthread_mutexattr_gettype(const pthread_mutexattr_t *attr, int *type);

  /* ---- cond --------------------------------------------------------------- */
  int pthread_cond_init(pthread_cond_t *cond, const pthread_condattr_t *attr);
  int pthread_cond_destroy(pthread_cond_t *cond);
  int pthread_cond_wait(pthread_cond_t *cond, pthread_mutex_t *mutex);
  /* P3.2: absolute CLOCK_REALTIME deadline (POSIX), ETIMEDOUT on expiry. */
  struct timespec;
  int pthread_cond_timedwait(pthread_cond_t *cond, pthread_mutex_t *mutex,
                             const struct timespec *abstime);
  int pthread_cond_signal(pthread_cond_t *cond);
  int pthread_cond_broadcast(pthread_cond_t *cond);
  int pthread_condattr_init(pthread_condattr_t *attr);
  /* M4/L5: two entry points Mesa's c11 shim and util/cnd_monotonic.c call.
   * Both are declared for compile-time completeness and implemented in
   * gl_stubs.c: mutex_timedlock ignores the timeout (single-threaded
   * softpipe) and condattr_setclock accepts CLOCK_MONOTONIC and returns 0,
   * because HobbyOS's condvar already times out on the monotonic clock. */
  int pthread_mutex_timedlock(pthread_mutex_t *mutex,
                              const struct timespec *abstime);
  int pthread_condattr_setclock(pthread_condattr_t *attr, clockid_t clock_id);
  int pthread_condattr_destroy(pthread_condattr_t *attr);
  /* M4/L5: glibc's pthread_setname_np (per-thread name, 16 bytes incl. NUL).
   * Mesa's util/u_thread.c names its worker threads for debuggers; HobbyOS
   * has no per-thread name yet, so gl_stubs.c records it in the TCB-less
   * "nowhere" and returns 0 (callers treat it as best-effort). */
  int pthread_setname_np(pthread_t thread, const char *name);
  /* M4/L5: per-thread CPU clock id.  HobbyOS has one CPU clock per process,
   * so gl_stubs.c returns CLOCK_PROCESS_CPUTIME_ID for any thread. */
  int pthread_getcpuclockid(pthread_t thread, clockid_t *clock_id);
  /* M4/L5: the _np affinity pair Mesa's util/u_thread.c calls when
   * util_cpu_detect reports >1 CPU.  HobbyOS's scheduler has no affinity,
   * so gl_stubs.c accepts the calls (mask copied, return 0). */
  int pthread_getaffinity_np(pthread_t thread, size_t cpusetsize,
                             cpu_set_t *cpuset);
  int pthread_setaffinity_np(pthread_t thread, size_t cpusetsize,
                             const cpu_set_t *cpuset);

  /* ---- once --------------------------------------------------------------- */
  int pthread_once(pthread_once_t *once_control, void (*init_routine)(void));

  /* ---- rwlock ------------------------------------------------------------- */
  int pthread_rwlock_init(pthread_rwlock_t *rwlock, const pthread_rwlockattr_t *attr);
  int pthread_rwlock_destroy(pthread_rwlock_t *rwlock);
  int pthread_rwlock_rdlock(pthread_rwlock_t *rwlock);
  int pthread_rwlock_tryrdlock(pthread_rwlock_t *rwlock);
  int pthread_rwlock_wrlock(pthread_rwlock_t *rwlock);
  int pthread_rwlock_trywrlock(pthread_rwlock_t *rwlock);
  int pthread_rwlock_unlock(pthread_rwlock_t *rwlock);
  int pthread_rwlockattr_init(pthread_rwlockattr_t *attr);
  int pthread_rwlockattr_destroy(pthread_rwlockattr_t *attr);

  /* ---- barrier ------------------------------------------------------------ */
  int pthread_barrier_init(pthread_barrier_t *barrier,
                           const pthread_barrierattr_t *attr, unsigned count);
  int pthread_barrier_destroy(pthread_barrier_t *barrier);
  int pthread_barrier_wait(pthread_barrier_t *barrier);
  int pthread_barrierattr_init(pthread_barrierattr_t *attr);
  int pthread_barrierattr_destroy(pthread_barrierattr_t *attr);

  /* ---- keys --------------------------------------------------------------- */
  int pthread_key_create(pthread_key_t *key, void (*destructor)(void *));
  int pthread_key_delete(pthread_key_t key);
  void *pthread_getspecific(pthread_key_t key);
  int pthread_setspecific(pthread_key_t key, const void *value);

  /* ---- signals (selfhost W2-7) ------------------------------------------- */
  /* pthread_sigmask = sigprocmask: both are 0-returning no-ops (no
   * per-thread masks in the P5 disposition model).  sigset_t comes from
   * <signal.h>; the declaration here mirrors glibc's <pthread.h>. */
  struct __hb_sigset;
  int pthread_sigmask(int how, const struct __hb_sigset *set,
                      struct __hb_sigset *oldset);

  /* ---- sched (POSIX puts this in <sched.h>; kept here for P1) ------------- */
  int sched_yield(void);

#ifdef __cplusplus
}
#endif

#endif /* HOBBYOS_PTHREAD_H */
