/*
 * semaphore.h — POSIX unnamed semaphores (glibc shape) for the HobbyOS
 * sysroot.  Implemented over the pthread mutex/condvar pair; VLC's POSIX
 * thread backend uses them for interrupt signalling.
 */
#ifndef HOBBYOS_SEMAPHORE_H
#define HOBBYOS_SEMAPHORE_H

#include <pthread.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  pthread_mutex_t lock;
  pthread_cond_t cond;
  unsigned int value;
  int initialized;
} sem_t;

int sem_init(sem_t *sem, int pshared, unsigned int value);
int sem_destroy(sem_t *sem);
int sem_wait(sem_t *sem);
int sem_trywait(sem_t *sem);
int sem_timedwait(sem_t *sem, const struct timespec *abs_timeout);
int sem_post(sem_t *sem);
int sem_getvalue(sem_t *sem, int *sval);

#ifdef __cplusplus
}
#endif

#endif /* HOBBYOS_SEMAPHORE_H */
