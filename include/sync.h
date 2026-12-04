/*
 * Synchronisation objects, QNX style: a sync_t lives in the program's own
 * memory and the kernel keeps only the queue of threads waiting on it.
 *
 * Mutex: the owner's thread id is in __owner. Locking and unlocking an
 * uncontended mutex is one atomic compare-and-swap with no kernel call;
 * the kernel is entered only to wait (SyncMutexLock) or to hand the mutex
 * to a waiter (SyncMutexUnlock, needed once _NTO_SYNC_WAITING is set).
 * While threads wait, the owner runs at the highest waiter's priority.
 *
 * Usable from kernel threads and from programs at EL0 alike.
 */
#pragma once
#include "neutrino.h"

typedef struct _sync {
    int         __count;            /* semaphore value */
    unsigned    __owner;            /* mutex: owner tid, plus _NTO_SYNC_WAITING */
} sync_t;

#define _NTO_SYNC_WAITING   0x80000000u

static inline int SyncMutexLock(sync_t *m)
{ return (int)__kercall(__KER_SYNC_MUTEX_LOCK, (long)m, 0, 0, 0, 0); }
static inline int SyncMutexUnlock(sync_t *m)
{ return (int)__kercall(__KER_SYNC_MUTEX_UNLOCK, (long)m, 0, 0, 0, 0); }
/* Releases the mutex, waits, and returns with the mutex held again. */
static inline int SyncCondvarWait(sync_t *cv, sync_t *m)
{ return (int)__kercall(__KER_SYNC_CONDVAR_WAIT, (long)cv, (long)m, 0, 0, 0); }
static inline int SyncCondvarSignal(sync_t *cv, int all)
{ return (int)__kercall(__KER_SYNC_CONDVAR_SIGNAL, (long)cv, all, 0, 0, 0); }
static inline int SyncSemWait(sync_t *s)
{ return (int)__kercall(__KER_SYNC_SEM_WAIT, (long)s, 0, 0, 0, 0); }
static inline int SyncSemPost(sync_t *s)
{ return (int)__kercall(__KER_SYNC_SEM_POST, (long)s, 0, 0, 0, 0); }

/* --- the POSIX names. Functions return 0 or an errno value. ---------------- */

typedef sync_t pthread_mutex_t;
typedef sync_t pthread_cond_t;
typedef sync_t sem_t;
#define PTHREAD_MUTEX_INITIALIZER   { 0, 0 }
#define PTHREAD_COND_INITIALIZER    { 0, 0 }

static inline int pthread_mutex_lock(pthread_mutex_t *m)
{
    unsigned expect = 0;
    if (__atomic_compare_exchange_n(&m->__owner, &expect, (unsigned)__tls()->__tid, 0,
                                    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
        return 0;                               /* was free: no kernel call */
    return -SyncMutexLock(m);
}

static inline int pthread_mutex_trylock(pthread_mutex_t *m)
{
    unsigned expect = 0;
    return __atomic_compare_exchange_n(&m->__owner, &expect, (unsigned)__tls()->__tid, 0,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 0 : 16 /* EBUSY */;
}

static inline int pthread_mutex_unlock(pthread_mutex_t *m)
{
    unsigned expect = (unsigned)__tls()->__tid;
    if (__atomic_compare_exchange_n(&m->__owner, &expect, 0, 0,
                                    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
        return 0;                               /* nobody waiting: no kernel call */
    return -SyncMutexUnlock(m);
}

static inline int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m)
{ return -SyncCondvarWait(c, m); }
static inline int pthread_cond_signal(pthread_cond_t *c)
{ return -SyncCondvarSignal(c, 0); }
static inline int pthread_cond_broadcast(pthread_cond_t *c)
{ return -SyncCondvarSignal(c, 1); }

static inline int sem_init(sem_t *s, int pshared, unsigned value)
{ (void)pshared; s->__count = (int)value; s->__owner = 0; return 0; }
static inline int sem_wait(sem_t *s) { return -SyncSemWait(s); }
static inline int sem_post(sem_t *s) { return -SyncSemPost(s); }
