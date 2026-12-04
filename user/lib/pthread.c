#include <pthread.h>

/* A thread function that returns lands here, with its result in x0. */
static void thread_return(void *value)
{
    ThreadDestroy(0, -1, value);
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

/* Works whether the thread is still running or has already ended. There
 * are no detached threads yet: an ended thread keeps its kernel slot until
 * it is joined or the process exits. */
int pthread_join(pthread_t thread, void **value)
{
    return -ThreadJoin(thread, value);
}

void pthread_exit(void *value)
{
    ThreadDestroy(0, -1, value);
}

pthread_t pthread_self(void)
{
    return __tls()->__tid;
}
