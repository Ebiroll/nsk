/* threads: several threads in one process. Each has its own stack, its
 * own __thread variables and its own errno; they share everything else. */
#ifdef __USAGE
%C - several threads in one process, each with its own stack, TLS and errno

%C
#endif
#include <stdio.h>
#include <errno.h>
#include <pthread.h>
#include <unistd.h>
#include <nsk.h>

#define NTHREADS 3
#define ROUNDS   200

static int shared;                                  /* one copy for the process */
static __thread int mine = 7;                       /* one copy per thread (.tdata) */
static __thread int zeroed;                         /* one copy per thread (.tbss) */

static void *worker(void *arg)
{
    long id = (long)arg;
    int ok = mine == 7 && zeroed == 0 && errno == 0;
    mine = (int)(100 + id);
    errno = (int)(200 + id);
    for (int i = 0; i < ROUNDS; i++) {
        __atomic_fetch_add(&shared, 1, __ATOMIC_SEQ_CST);
        zeroed++;
        if (i % 50 == 0)
            usleep(1000);                           /* let the others in */
    }
    ok = ok && mine == 100 + id && zeroed == ROUNDS && errno == 200 + id;
    printf("  worker %ld: thread %d, stack near %p, tls %s\n", id, pthread_self(),
           (void *)&id, ok ? "private" : "MIXED UP");
    return (void *)(ok ? id + 10 : -1);
}

int main(void)
{
    int note = (int)__nsk_arg[1];
    pthread_t t[NTHREADS];
    int ok = 1;

    MsgSendPulse(note, 10, 1, 0);
    printf("threads: pid %d starts %d threads\n", getpid(), NTHREADS);
    for (long i = 0; i < NTHREADS; i++)
        ok &= pthread_create(&t[i], 0, worker, (void *)i) == 0;
    for (long i = 0; i < NTHREADS; i++) {
        void *value = 0;
        ok &= pthread_join(t[i], &value) == 0 && (long)value == i + 10;
    }
    ok = ok && shared == NTHREADS * ROUNDS && mine == 7;
    printf("threads: counter %d of %d, joins %s\n", shared, NTHREADS * ROUNDS,
           ok ? "returned the right values" : "WRONG");
    MsgSendPulse(note, 10, ok ? 2 : 3, shared);
    return 0;
}
