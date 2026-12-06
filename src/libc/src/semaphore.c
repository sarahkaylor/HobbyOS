/*
 * semaphore.c — POSIX unnamed semaphores over pthread mutex + condvar.
 *
 * HobbyOS has no kernel semaphore object; the pthread pair is enough and
 * keeps the wait path interruptible by signals (the condvar re-checks the
 * value on every wake, so a spurious wake cannot lose a post).  pshared is
 * ignored: HobbyOS processes do not share anonymous memory mappings today.
 */
#include <errno.h>
#include <semaphore.h>
#include <time.h>

int sem_init(sem_t *sem, int pshared, unsigned int value) {
  (void)pshared;
  if (!sem) {
    errno = EINVAL;
    return -1;
  }
  if (pthread_mutex_init(&sem->lock, 0) != 0) return -1;
  if (pthread_cond_init(&sem->cond, 0) != 0) {
    pthread_mutex_destroy(&sem->lock);
    return -1;
  }
  sem->value = value;
  sem->initialized = 1;
  return 0;
}

int sem_destroy(sem_t *sem) {
  if (!sem || !sem->initialized) {
    errno = EINVAL;
    return -1;
  }
  sem->initialized = 0;
  pthread_cond_destroy(&sem->cond);
  pthread_mutex_destroy(&sem->lock);
  return 0;
}

int sem_wait(sem_t *sem) {
  if (!sem) {
    errno = EINVAL;
    return -1;
  }
  pthread_mutex_lock(&sem->lock);
  while (sem->value == 0)
    pthread_cond_wait(&sem->cond, &sem->lock);
  sem->value--;
  pthread_mutex_unlock(&sem->lock);
  return 0;
}

int sem_trywait(sem_t *sem) {
  int rc = 0;
  if (!sem) {
    errno = EINVAL;
    return -1;
  }
  pthread_mutex_lock(&sem->lock);
  if (sem->value == 0) {
    errno = EAGAIN;
    rc = -1;
  } else {
    sem->value--;
  }
  pthread_mutex_unlock(&sem->lock);
  return rc;
}

int sem_timedwait(sem_t *sem, const struct timespec *abs_timeout) {
  int rc = 0;
  if (!sem || !abs_timeout) {
    errno = EINVAL;
    return -1;
  }
  pthread_mutex_lock(&sem->lock);
  while (sem->value == 0) {
    int w = pthread_cond_timedwait(&sem->cond, &sem->lock, abs_timeout);
    if (w == ETIMEDOUT) {
      errno = ETIMEDOUT;
      rc = -1;
      break;
    }
    if (w != 0) {
      errno = w;
      rc = -1;
      break;
    }
  }
  if (rc == 0) sem->value--;
  pthread_mutex_unlock(&sem->lock);
  return rc;
}

int sem_post(sem_t *sem) {
  if (!sem) {
    errno = EINVAL;
    return -1;
  }
  pthread_mutex_lock(&sem->lock);
  sem->value++;
  pthread_cond_signal(&sem->cond);
  pthread_mutex_unlock(&sem->lock);
  return 0;
}

int sem_getvalue(sem_t *sem, int *sval) {
  if (!sem || !sval) {
    errno = EINVAL;
    return -1;
  }
  pthread_mutex_lock(&sem->lock);
  *sval = (int)sem->value;
  pthread_mutex_unlock(&sem->lock);
  return 0;
}
