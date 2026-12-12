/* What runs when a program or a thread ends: the functions given to
 * atexit(), the destructors of C++ objects (the compiler registers each
 * with __cxa_atexit() or, for a thread_local object, __cxa_thread_atexit()),
 * and the program's .fini_array. See also crt0.c, which runs .init_array.
 *
 * exit() runs, in this order:
 *   1. the calling thread's thread_local destructors,
 *   2. the atexit() and __cxa_atexit() functions, last registered first,
 *   3. .fini_array, last entry first,
 * and then ends every thread. Other threads are not told and keep running
 * until then; their thread_local objects are not destroyed. _Exit(),
 * abort() and a fault run none of this.
 */
#include <stdlib.h>
#include <pthread.h>
#include <unistd.h>

struct handler {
    struct handler *next;
    void (*fn)(void *);
    void *arg;
};

static struct handler *at_exit;                 /* newest first */
static struct handler first_handlers[8];        /* enough for most programs, and no malloc() */
static unsigned first_used;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static __thread struct handler *at_thread_exit;

void *__dso_handle;                             /* the "shared object" of a static program */

int __cxa_atexit(void (*fn)(void *), void *arg, void *dso)
{
    (void)dso;
    struct handler *h;
    pthread_mutex_lock(&lock);
    if (first_used < sizeof(first_handlers) / sizeof(first_handlers[0])) {
        h = &first_handlers[first_used++];
    } else {
        pthread_mutex_unlock(&lock);
        h = malloc(sizeof(*h));
        if (!h)
            return -1;
        pthread_mutex_lock(&lock);
    }
    h->fn = fn;
    h->arg = arg;
    h->next = at_exit;
    at_exit = h;
    pthread_mutex_unlock(&lock);
    return 0;
}

static void call_plain(void *fn)
{
    ((void (*)(void))fn)();
}

int atexit(void (*fn)(void))
{
    return __cxa_atexit(call_plain, (void *)fn, 0);
}

/* A thread_local object with a destructor was constructed in this thread.
 * (The name is glibc's; libc++abi's __cxa_thread_atexit() calls it.) */
int __cxa_thread_atexit_impl(void (*fn)(void *), void *arg, void *dso)
{
    (void)dso;
    struct handler *h = malloc(sizeof(*h));
    if (!h)
        return -1;
    h->fn = fn;
    h->arg = arg;
    h->next = at_thread_exit;
    at_thread_exit = h;
    return 0;
}

/* The calling thread ends: destroy its thread_local objects, newest first.
 * A destructor may construct another one, which is destroyed as well. */
void __nsk_thread_dtors(void)
{
    struct handler *h;
    while ((h = at_thread_exit) != 0) {
        at_thread_exit = h->next;
        h->fn(h->arg);
        free(h);
    }
}

extern void (*__fini_array_start[])(void), (*__fini_array_end[])(void);

void exit(int status)
{
    static pthread_mutex_t once = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;
    static int exiting;
    pthread_mutex_lock(&once);                  /* a second thread calling exit() waits here for the end */
    if (!exiting++) {                           /* and exit() from a handler ends the process at once */
        __nsk_thread_dtors();
        for (;;) {                              /* a handler may register another one */
            pthread_mutex_lock(&lock);
            struct handler *h = at_exit;
            if (h)
                at_exit = h->next;
            pthread_mutex_unlock(&lock);
            if (!h)
                break;
            h->fn(h->arg);
        }
        for (long i = __fini_array_end - __fini_array_start; i > 0; i--)
            __fini_array_start[i - 1]();
    }
    _Exit(status);
}

void _Exit(int status)
{
    ThreadDestroy(-1, -1, (void *)(long)status);
}

void _exit(int status)
{
    _Exit(status);
}
