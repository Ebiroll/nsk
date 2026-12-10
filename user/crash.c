/* crash: one thread reads kernel memory. As in QNX, a fault in any thread
 * ends the whole process, so main never gets to report that it survived. */
#ifdef __USAGE
%C - a thread reads kernel memory: the fault ends the whole process

%C
(the kernel's report is in dmesg; with an SD card, dumper writes /sd/core/crash.core)
#endif
#include <stdio.h>
#include <pthread.h>
#include <unistd.h>
#include <nsk.h>

static void *bad(void *arg)
{
    (void)arg;
    printf("crash: thread %d is about to read kernel memory\n", pthread_self());
    volatile long *kernel = (volatile long *)0xFFFFFF8000200000UL;
    long stolen = *kernel;
    printf("crash: READ KERNEL MEMORY: %lx\n", stolen);
    return 0;
}

int main(void)
{
    int note = (int)__nsk_arg[1];
    pthread_t t;
    MsgSendPulse(note, 10, 1, 0);
    pthread_create(&t, 0, bad, 0);
    usleep(30000);
    MsgSendPulse(note, 10, 4, 0);                   /* 4: must never arrive */
    printf("crash: the process SURVIVED\n");
    return 0;
}
