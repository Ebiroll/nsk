#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

void __nsk_thread_dtors(void);          /* atexit.c: C++ thread_local objects */
static void key_dtors(void);

/* A thread ends by returning from its function or in pthread_exit(): its
 * thread_local objects are destroyed, then its thread-specific data. */
static void thread_end(void *value) __attribute__((noreturn));
static void thread_end(void *value)
{
    __nsk_thread_dtors();
    key_dtors();
    ThreadDestroy(0, -1, value);
}

/* A thread function that returns lands here, with its result in x0. */
static void thread_return(void *value)
{
    thread_end(value);
}

int pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                   void *(*start)(void *), void *arg)
{
    struct _thread_attr a = { 0 };
    if (attr)
        a = *attr;
    if (!a.__exitfunc)
        a.__exitfunc = thread_return;
    int tid = ThreadCreate(0, start, arg, &a);
    if (tid < 0)
        return -tid;
    if (thread)
        *thread = tid;
    return 0;
}

/* Works whether the thread is still running or has already ended. An ended
 * thread keeps its kernel slot until it is joined or detached, or the
 * process exits. */
int pthread_join(pthread_t thread, void **value)
{
    return -ThreadJoin(thread, value);
}

int pthread_detach(pthread_t thread)
{
    return -ThreadDetach(thread);
}

void pthread_exit(void *value)
{
    thread_end(value);
}

pthread_t pthread_self(void)
{
    return __tls()->__tid;
}

/* ---- attributes -------------------------------------------------------------------- */

int pthread_attr_init(pthread_attr_t *a)        { memset(a, 0, sizeof(*a)); return 0; }
int pthread_attr_destroy(pthread_attr_t *a)     { (void)a; return 0; }

int pthread_attr_setstacksize(pthread_attr_t *a, size_t size)
{
    if (size < 4096)
        return EINVAL;
    a->__stacksize = size;
    return 0;
}

int pthread_attr_getstacksize(const pthread_attr_t *a, size_t *size)
{
    *size = a->__stacksize ? a->__stacksize : 64 * 1024;
    return 0;
}

int pthread_attr_setdetachstate(pthread_attr_t *a, int state)
{
    if (state != PTHREAD_CREATE_JOINABLE && state != PTHREAD_CREATE_DETACHED)
        return EINVAL;
    a->__flags = (a->__flags & ~PTHREAD_CREATE_DETACHED) | state;
    return 0;
}

int pthread_attr_getdetachstate(const pthread_attr_t *a, int *state)
{
    *state = a->__flags & PTHREAD_CREATE_DETACHED;
    return 0;
}

/* ---- mutexes and condition variables: see sync.h ------------------------------------- */

int pthread_mutexattr_init(pthread_mutexattr_t *a)      { a->__type = PTHREAD_MUTEX_DEFAULT; return 0; }
int pthread_mutexattr_destroy(pthread_mutexattr_t *a)   { (void)a; return 0; }

int pthread_mutexattr_settype(pthread_mutexattr_t *a, int type)
{
    if (type < PTHREAD_MUTEX_NORMAL || type > PTHREAD_MUTEX_RECURSIVE)
        return EINVAL;
    a->__type = type;
    return 0;
}

int pthread_mutexattr_gettype(const pthread_mutexattr_t *a, int *type)
{
    *type = a->__type;
    return 0;
}

int pthread_mutex_init(pthread_mutex_t *m, const pthread_mutexattr_t *attr)
{
    m->__owner = 0;
    m->__count = attr && attr->__type == PTHREAD_MUTEX_RECURSIVE ? (int)_NTO_SYNC_RECURSIVE : 0;
    return 0;
}

int pthread_mutex_destroy(pthread_mutex_t *m)
{
    return m->__owner ? EBUSY : 0;
}

int pthread_condattr_init(pthread_condattr_t *a)        { a->__clock = CLOCK_REALTIME; return 0; }
int pthread_condattr_destroy(pthread_condattr_t *a)     { (void)a; return 0; }

int pthread_condattr_setclock(pthread_condattr_t *a, clockid_t clock)
{
    if (clock != CLOCK_REALTIME && clock != CLOCK_MONOTONIC)
        return EINVAL;
    a->__clock = clock;
    return 0;
}

int pthread_condattr_getclock(const pthread_condattr_t *a, clockid_t *clock)
{
    *clock = a->__clock;
    return 0;
}

/* The kernel knows a condition variable by its address only, so its two
 * words are free: __count holds the clock of pthread_cond_timedwait(). */
int pthread_cond_init(pthread_cond_t *c, const pthread_condattr_t *attr)
{
    c->__owner = 0;
    c->__count = attr ? attr->__clock : CLOCK_REALTIME;
    return 0;
}

int pthread_cond_destroy(pthread_cond_t *c)             { (void)c; return 0; }

/* ---- pthread_once ------------------------------------------------------------------ */

enum { ONCE_NEW, ONCE_RUNNING, ONCE_DONE };
static pthread_mutex_t once_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t once_done = PTHREAD_COND_INITIALIZER;

int pthread_once(pthread_once_t *once, void (*init)(void))
{
    if (__atomic_load_n(&once->__state, __ATOMIC_ACQUIRE) == ONCE_DONE)
        return 0;
    pthread_mutex_lock(&once_lock);
    while (once->__state == ONCE_RUNNING)
        pthread_cond_wait(&once_done, &once_lock);
    if (once->__state == ONCE_NEW) {
        once->__state = ONCE_RUNNING;
        pthread_mutex_unlock(&once_lock);       /* init may itself use pthread_once() */
        init();
        pthread_mutex_lock(&once_lock);
        __atomic_store_n(&once->__state, ONCE_DONE, __ATOMIC_RELEASE);
        pthread_cond_broadcast(&once_done);
    }
    pthread_mutex_unlock(&once_lock);
    return 0;
}

/* ---- thread-specific data -------------------------------------------------------------
 * A table of keys for the process, and for each thread that sets a value an
 * array of pointers, made on first use and hung on the thread's TLS block
 * (__keydata, as in QNX). A key's generation number tells a value set for
 * an earlier key of the same number from one set for this key. */

static struct key {
    void (*dtor)(void *);
    unsigned gen;                       /* odd: in use */
} keys[PTHREAD_KEYS_MAX];
static pthread_mutex_t key_lock = PTHREAD_MUTEX_INITIALIZER;

struct key_value { void *value; unsigned gen; };

int pthread_key_create(pthread_key_t *key, void (*destructor)(void *))
{
    int r = EAGAIN;
    pthread_mutex_lock(&key_lock);
    for (unsigned i = 0; i < PTHREAD_KEYS_MAX; i++)
        if (!(keys[i].gen & 1)) {
            keys[i].gen++;
            keys[i].dtor = destructor;
            *key = i;
            r = 0;
            break;
        }
    pthread_mutex_unlock(&key_lock);
    return r;
}

int pthread_key_delete(pthread_key_t key)
{
    int r = EINVAL;
    pthread_mutex_lock(&key_lock);
    if (key < PTHREAD_KEYS_MAX && (keys[key].gen & 1)) {
        keys[key].gen++;                /* values left in threads are now stale */
        keys[key].dtor = 0;
        r = 0;
    }
    pthread_mutex_unlock(&key_lock);
    return r;
}

void *pthread_getspecific(pthread_key_t key)
{
    struct key_value *v = (struct key_value *)__tls()->__keydata;
    if (!v || key >= PTHREAD_KEYS_MAX ||
        v[key].gen != __atomic_load_n(&keys[key].gen, __ATOMIC_RELAXED))
        return 0;
    return v[key].value;
}

int pthread_setspecific(pthread_key_t key, const void *value)
{
    struct _thread_local_storage *tls = __tls();
    struct key_value *v = (struct key_value *)tls->__keydata;
    if (key >= PTHREAD_KEYS_MAX || !(__atomic_load_n(&keys[key].gen, __ATOMIC_RELAXED) & 1))
        return EINVAL;
    if (!v) {
        if (!value)
            return 0;
        v = calloc(PTHREAD_KEYS_MAX, sizeof(*v));
        if (!v)
            return ENOMEM;
        tls->__keydata = (void **)v;
        tls->__numkeys = PTHREAD_KEYS_MAX;
    }
    v[key].value = (void *)value;
    v[key].gen = __atomic_load_n(&keys[key].gen, __ATOMIC_RELAXED);
    return 0;
}

/* The calling thread ends. A destructor may set values again, so go round
 * until there are none left, a few times at most. */
static void key_dtors(void)
{
    struct _thread_local_storage *tls = __tls();
    struct key_value *v = (struct key_value *)tls->__keydata;
    if (!v)
        return;
    for (int round = 0, again = 1; again && round < PTHREAD_DESTRUCTOR_ITERATIONS; round++) {
        again = 0;
        for (unsigned i = 0; i < PTHREAD_KEYS_MAX; i++) {
            pthread_mutex_lock(&key_lock);
            void (*dtor)(void *) = v[i].gen == keys[i].gen ? keys[i].dtor : 0;
            pthread_mutex_unlock(&key_lock);
            void *value = v[i].value;
            v[i].value = 0;
            if (dtor && value) {
                dtor(value);
                again = 1;
            }
        }
    }
    tls->__keydata = 0;
    tls->__numkeys = 0;
    free(v);
}
