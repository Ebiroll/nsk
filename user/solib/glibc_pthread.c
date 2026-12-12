/* glibc on NSK: threads. See glibc.h.
 *
 * glibc's objects are larger than NSK's and, like NSK's, ready to use when
 * they are all zero (PTHREAD_MUTEX_INITIALIZER), which is how most of them
 * in a library start. NSK's object lives inside glibc's:
 *
 *   pthread_mutex_t   48 bytes  int lock, count, owner, nusers, kind; ...
 *                               kind is read (a static initialiser may say
 *                               "recursive"); the NSK mutex is at offset 24
 *   pthread_cond_t    48 bytes  the NSK condition variable at offset 0
 *   pthread_rwlock_t  56 bytes  an NSK mutex and condition variable, counts
 *   pthread_once_t    int       NSK's is an int too, 0 at first
 *   pthread_key_t     unsigned  the same
 *   pthread_t         unsigned long; the NSK thread id
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>
#include "glibc.h"
#include "solib.h"

struct g_mutex {
    int         lock;
    unsigned    count;              /* how often its owner locked a recursive one */
    int         owner;              /* tid */
    unsigned    nusers;
    int         kind;               /* 0 normal, 1 recursive, 2 error checking, 3 adaptive */
    int         spins;
    pthread_mutex_t nsk;            /* offset 24 */
    char        pad[16];
};
struct g_cond {
    pthread_cond_t nsk;
    char        pad[40];
};
struct g_rwlock {
    pthread_mutex_t m;
    pthread_cond_t  c;
    int         readers;            /* that hold it */
    int         writer;             /* tid of the one that holds it */
    int         writers_waiting;
    char        pad[28];
};
_Static_assert(sizeof(struct g_mutex) == 48 && sizeof(struct g_cond) == 48 && sizeof(struct g_rwlock) == 56,
               "glibc's aarch64 sizes");

/* A library thread's stack. glibc's default is 8 MiB of address space that
 * is filled on use; NSK's stacks are real memory from the start and at most
 * 960 KiB. */
size_t glibc_thread_stack = 512 * 1024;

static int ret(int nsk_error)
{
    return g_errno_from_nsk(nsk_error);
}

/* ---- threads ----------------------------------------------------------------------- */

struct start {
    void *(*fn)(void *);
    void *arg;
};

static void *trampoline(void *p)
{
    struct start s = *(struct start *)p;
    free(p);
    solib_thread_attach();                      /* the libraries' thread-local variables */
    return s.fn(s.arg);
}

int g_pthread_create(unsigned long *thread, const void *attr, void *(*fn)(void *), void *arg)
{
    pthread_attr_t a;
    pthread_t tid;
    struct start *s = malloc(sizeof(*s));
    if (!s)
        return 11;                              /* EAGAIN */
    if (attr)
        STUB("attributes %p are not looked at (stack: %lu KiB)", attr, (unsigned long)glibc_thread_stack >> 10);
    s->fn = fn;
    s->arg = arg;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, glibc_thread_stack);
    a.__flags |= NSK_THREAD_FPU;
    int r = pthread_create(&tid, &a, trampoline, s);
    if (r) {
        free(s);
        return ret(r);
    }
    glibc_trace("pthread_create(%p) = thread %d", (void *)fn, tid);
    *thread = (unsigned long)tid;
    return 0;
}

int g_pthread_join(unsigned long thread, void **value)
{
    return ret(pthread_join((pthread_t)thread, value));
}

int g_pthread_detach(unsigned long thread)
{
    return ret(pthread_detach((pthread_t)thread));
}

unsigned long g_pthread_self(void)
{
    return (unsigned long)pthread_self();
}

int g_pthread_once(int *once, void (*init)(void))
{
    return ret(pthread_once((pthread_once_t *)once, init));
}

/* ---- mutexes ------------------------------------------------------------------------- */

int g_pthread_mutex_init(struct g_mutex *m, const int *attr)
{
    memset(m, 0, sizeof(*m));
    if (attr)
        m->kind = *attr & 3;                    /* glibc keeps the kind in the attribute's low bits */
    return 0;
}

int g_pthread_mutex_destroy(struct g_mutex *m)
{
    (void)m;
    return 0;
}

int g_pthread_mutex_lock(struct g_mutex *m)
{
    int self = __tls()->__tid;
    if (m->kind == 1 && __atomic_load_n(&m->owner, __ATOMIC_RELAXED) == self) {
        m->count++;
        return 0;
    }
    int r = pthread_mutex_lock(&m->nsk);
    if (r)
        return ret(r);
    __atomic_store_n(&m->owner, self, __ATOMIC_RELAXED);
    m->count = 1;
    return 0;
}

int g_pthread_mutex_trylock(struct g_mutex *m)
{
    int self = __tls()->__tid;
    if (m->kind == 1 && __atomic_load_n(&m->owner, __ATOMIC_RELAXED) == self) {
        m->count++;
        return 0;
    }
    int r = pthread_mutex_trylock(&m->nsk);
    if (r)
        return ret(r);
    __atomic_store_n(&m->owner, self, __ATOMIC_RELAXED);
    m->count = 1;
    return 0;
}

int g_pthread_mutex_unlock(struct g_mutex *m)
{
    if (m->kind == 1 && m->count > 1) {
        m->count--;
        return 0;
    }
    m->count = 0;
    __atomic_store_n(&m->owner, 0, __ATOMIC_RELAXED);
    return ret(pthread_mutex_unlock(&m->nsk));
}

/* ---- condition variables ---------------------------------------------------------------- */

int g_pthread_cond_init(struct g_cond *c, const void *attr)
{
    (void)attr;
    memset(c, 0, sizeof(*c));
    return 0;
}

int g_pthread_cond_destroy(struct g_cond *c)
{
    (void)c;
    return 0;
}

int g_pthread_cond_wait(struct g_cond *c, struct g_mutex *m)
{
    unsigned count = m->count;
    __atomic_store_n(&m->owner, 0, __ATOMIC_RELAXED);
    int r = pthread_cond_wait(&c->nsk, &m->nsk);
    __atomic_store_n(&m->owner, __tls()->__tid, __ATOMIC_RELAXED);
    m->count = count;
    return ret(r);
}

/* The time is on CLOCK_REALTIME, as the default condition variable's is in
 * glibc and in NSK. */
int g_pthread_cond_timedwait(struct g_cond *c, struct g_mutex *m, const struct g_timespec *abstime)
{
    unsigned count = m->count;
    __atomic_store_n(&m->owner, 0, __ATOMIC_RELAXED);
    int r = pthread_cond_timedwait(&c->nsk, &m->nsk, (const struct timespec *)abstime);
    __atomic_store_n(&m->owner, __tls()->__tid, __ATOMIC_RELAXED);
    m->count = count;
    return ret(r);
}

int g_pthread_cond_signal(struct g_cond *c)
{
    return ret(pthread_cond_signal(&c->nsk));
}

int g_pthread_cond_broadcast(struct g_cond *c)
{
    return ret(pthread_cond_broadcast(&c->nsk));
}

/* ---- read/write locks: writers first ------------------------------------------------------ */

int g_pthread_rwlock_rdlock(struct g_rwlock *l)
{
    pthread_mutex_lock(&l->m);
    while (l->writer || l->writers_waiting)
        pthread_cond_wait(&l->c, &l->m);
    l->readers++;
    pthread_mutex_unlock(&l->m);
    return 0;
}

int g_pthread_rwlock_wrlock(struct g_rwlock *l)
{
    pthread_mutex_lock(&l->m);
    l->writers_waiting++;
    while (l->writer || l->readers)
        pthread_cond_wait(&l->c, &l->m);
    l->writers_waiting--;
    l->writer = __tls()->__tid;
    pthread_mutex_unlock(&l->m);
    return 0;
}

int g_pthread_rwlock_unlock(struct g_rwlock *l)
{
    pthread_mutex_lock(&l->m);
    if (l->writer)
        l->writer = 0;
    else if (l->readers)
        l->readers--;
    pthread_cond_broadcast(&l->c);
    pthread_mutex_unlock(&l->m);
    return 0;
}

/* ---- thread-specific data --------------------------------------------------------------------- */

int g_pthread_key_create(unsigned *key, void (*destructor)(void *))
{
    return ret(pthread_key_create(key, destructor));
}

int g_pthread_key_delete(unsigned key)
{
    return ret(pthread_key_delete(key));
}

void *g_pthread_getspecific(unsigned key)
{
    return pthread_getspecific(key);
}

int g_pthread_setspecific(unsigned key, const void *value)
{
    return ret(pthread_setspecific(key, value));
}
