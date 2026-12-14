/*
 * tracemark: marks of your own in the kernel trace, with QNX's calls
 * from <sys/trace.h>. Run it under the trace:
 *     trace run tracemark
 *     trace list
 * It times a small piece of work a few times and marks the start and end
 * of each round, so the trace shows how long each took and what else ran
 * in between.
 */
#ifdef __USAGE
%C - put user events in the kernel trace (an example of <sys/trace.h>)

  tracemark [<rounds>]     default 3, at most 100
Run it with "trace run tracemark", then "trace list".
#endif
#include <stdio.h>
#include <sys/trace.h>
#include "nsk.h"

#define EV_START   1                    /* our event codes, 0-1023 */
#define EV_ROUND   2
#define EV_DONE    3

int main(void)
{
    int rounds = __nsk_arg[0] > 0 && __nsk_arg[0] <= 100 ? (int)__nsk_arg[0] : 3;   /* the shell's first number */
    volatile unsigned sum = 0;

    trace_logs(EV_START, "tracemark starts");
    for (int r = 0; r < rounds; r++) {
        trace_logi(EV_ROUND, (unsigned)r, 0);           /* round r begins */
        for (unsigned i = 0; i < 20000; i++)
            sum += i * (unsigned)(r + 1);
        trace_logi(EV_ROUND, (unsigned)r, 1);           /* and ends */
    }
    if (trace_logf(EV_DONE, "%d rounds, sum %u", rounds, sum) < 0)
        printf("tracemark: trace_logf failed\n");
    printf("tracemark: %d rounds done; see \"trace list\"\n", rounds);
    return 0;
}
