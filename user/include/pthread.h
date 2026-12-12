/* NSK C library: the thread calls, thin wrappers over ThreadCreate,
 * ThreadJoin and ThreadDestroy, as in QNX. Mutexes and condition variables
 * are in sync.h (shared with kernel threads). */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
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
typedef struct { int __type; }  pthread_mutexattr_t;
typedef struct { int __clock; } pthread_condattr_t;
int  pthread_mutex_init(pthread_mutex_t *m, const pthread_mutexattr_t *attr);
int  pthread_mutex_destroy(pthread_mutex_t *m);
int  pthread_cond_init(pthread_cond_t *c, const pthread_condattr_t *attr);
int  pthread_cond_destroy(pthread_cond_t *c);

/* Kinds of mutex. A recursive one may be locked again by its owner and is
 * free after as many unlocks; PTHREAD_RECURSIVE_MUTEX_INITIALIZER makes one
 * without a call. The others are the same here: locking a mutex twice
 * returns EDEADLK, unlocking one that is not yours EPERM. */
#define PTHREAD_MUTEX_NORMAL     0
#define PTHREAD_MUTEX_ERRORCHECK 1
#define PTHREAD_MUTEX_RECURSIVE  2
#define PTHREAD_MUTEX_DEFAULT    PTHREAD_MUTEX_NORMAL
int  pthread_mutexattr_init(pthread_mutexattr_t *a);
int  pthread_mutexattr_destroy(pthread_mutexattr_t *a);
int  pthread_mutexattr_settype(pthread_mutexattr_t *a, int type);
int  pthread_mutexattr_gettype(const pthread_mutexattr_t *a, int *type);

/* The clock pthread_cond_timedwait() measures on: CLOCK_REALTIME unless the
 * condition variable was made with CLOCK_MONOTONIC here. */
int  pthread_condattr_init(pthread_condattr_t *a);
int  pthread_condattr_destroy(pthread_condattr_t *a);
int  pthread_condattr_setclock(pthread_condattr_t *a, clockid_t clock);
int  pthread_condattr_getclock(const pthread_condattr_t *a, clockid_t *clock);

/* Waits that give up (ETIMEDOUT) at a time on CLOCK_REALTIME; over
 * TimerTimeout(). pthread_cond_timedwait() returns holding the mutex. */
int  pthread_mutex_timedlock(pthread_mutex_t *m, const struct timespec *abstime);
int  pthread_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *abstime);
/* The same with the clock named in the call (POSIX 2024): a wait on
 * CLOCK_MONOTONIC is not moved by someone setting the date. */
int  pthread_cond_clockwait(pthread_cond_t *c, pthread_mutex_t *m, clockid_t clock,
                            const struct timespec *abstime);
int  pthread_mutex_clocklock(pthread_mutex_t *m, clockid_t clock, const struct timespec *abstime);

/* Nobody will join the thread: it is forgotten when it ends. EINVAL if it
 * is detached already or being joined. */
int  pthread_detach(pthread_t thread);

/* Thread attributes: pthread_attr_t is the kernel's struct _thread_attr, and
 * zeroed means the defaults (64 KiB of stack, joinable, the creator's
 * priority). */
#define PTHREAD_CREATE_JOINABLE 0
int  pthread_attr_init(pthread_attr_t *a);
int  pthread_attr_destroy(pthread_attr_t *a);
int  pthread_attr_setstacksize(pthread_attr_t *a, size_t size);
int  pthread_attr_getstacksize(const pthread_attr_t *a, size_t *size);
int  pthread_attr_setdetachstate(pthread_attr_t *a, int state);
int  pthread_attr_getdetachstate(const pthread_attr_t *a, int *state);

/* Run `init` once, however many threads ask. The others wait for it. */
typedef struct { int __state; } pthread_once_t;
#define PTHREAD_ONCE_INIT { 0 }
int  pthread_once(pthread_once_t *once, void (*init)(void));

/* Thread-specific data: a key names one pointer per thread, NULL at first.
 * When a thread ends (it returns from its function or calls
 * pthread_exit(); for the thread that calls exit() nothing is run), the
 * key's destructor is called with each pointer that is not NULL. */
typedef unsigned pthread_key_t;
#define PTHREAD_KEYS_MAX 32
#define PTHREAD_DESTRUCTOR_ITERATIONS 4
int  pthread_key_create(pthread_key_t *key, void (*destructor)(void *));
int  pthread_key_delete(pthread_key_t key);
void *pthread_getspecific(pthread_key_t key);
int  pthread_setspecific(pthread_key_t key, const void *value);
#ifdef __cplusplus
}
#endif
