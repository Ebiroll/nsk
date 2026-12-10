/* NSK C library: the thread calls, thin wrappers over ThreadCreate,
 * ThreadJoin and ThreadDestroy, as in QNX. Mutexes and condition variables
 * are in sync.h (shared with kernel threads). */
#pragma once
#include "neutrino.h"
#include "sync.h"
#include <time.h>

typedef int pthread_t;
typedef struct _thread_attr pthread_attr_t;         /* as in QNX */

int  pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                    void *(*start)(void *), void *arg);
int  pthread_join(pthread_t thread, void **value);
void pthread_exit(void *value) __attribute__((noreturn));
pthread_t pthread_self(void);
int  pthread_equal(pthread_t a, pthread_t b);
/* A zeroed mutex, condition variable or semaphore is ready to use; these
 * are here for programs that call them. */
int  pthread_mutex_init(pthread_mutex_t *m, const void *attr);
int  pthread_mutex_destroy(pthread_mutex_t *m);
int  pthread_cond_init(pthread_cond_t *c, const void *attr);
int  pthread_cond_destroy(pthread_cond_t *c);

/* Waits that give up (ETIMEDOUT) at a time on CLOCK_REALTIME; over
 * TimerTimeout(). pthread_cond_timedwait() returns holding the mutex. */
int  pthread_mutex_timedlock(pthread_mutex_t *m, const struct timespec *abstime);
int  pthread_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *abstime);
