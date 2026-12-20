/*
 * demo: something to run and to debug on the ESP32-S31.
 *     run demo            sums squares in two threads
 *     run demo crash      follows a null pointer
 *     run demo spin       runs until Ctrl-C or kill
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "neutrino.h"

struct job { int first, last, sum; };

volatile int turns;

__attribute__((noinline)) int square(int n)
{
    return n * n;
}

static void *work(void *arg)
{
    struct job *job = arg;
    for (int i = job->first; i <= job->last; i++)
        job->sum += square(i);
    return job;
}

__attribute__((noinline)) int follow(const int *p)
{
    return *p;
}

int main(void)
{
    char line[224] = "";
    nsk_cmdline(line, sizeof(line));
    const char *mode = strchr(line, ' ');
    mode = mode ? mode + 1 : "";

    if (!strcmp(mode, "crash"))
        return follow((const int *)0);
    if (!strcmp(mode, "spin"))
        for (;;)
            turns++;

    struct job *jobs = calloc(2, sizeof(*jobs));
    pthread_t other;
    jobs[0] = (struct job){ 1, 5, 0 };
    jobs[1] = (struct job){ 6, 10, 0 };
    pthread_create(&other, 0, work, &jobs[1]);
    work(&jobs[0]);
    pthread_join(other, 0);
    int total = jobs[0].sum + jobs[1].sum;
    printf("demo: pid %d, main at %p, sum of squares %d\n", getpid(), (void *)main, total);
    free(jobs);
    return total == 385 ? 0 : 1;
}
