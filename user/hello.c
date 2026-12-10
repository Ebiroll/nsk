/* hello: the first NSK program. Runs at EL0 in its own address space and
 * reaches the kernel only through kernel calls; printf is a message to the
 * console server. */
#ifdef __USAGE
%C - the first NSK program: prints a greeting

%C
#endif
#include <stdio.h>
#include <unistd.h>
#include <pthread.h>
#include <nsk.h>

static int counter;                                 /* .bss */

int main(void)
{
    int note = (int)__nsk_arg[1];
    MsgSendPulse(note, 10, 1, 0);                   /* 1: started */
    counter++;
    int n = printf("hello from EL0: pid %d, thread %d, main at %p, %s\n",
                   getpid(), pthread_self(), (void *)main, counter == 1 ? "bss ok" : "bss BAD");
    char buf[16];
    int ok = n > 40 && counter == 1 &&
             snprintf(buf, sizeof(buf), "%5d|%-4s|%04x", -42, "ab", 0xbeef) == 15;
    printf("printf check: [%s] %s\n", buf, ok ? "ok" : "WRONG");
    MsgSendPulse(note, 10, ok ? 2 : 3, n);          /* 2: all good */
    return 0;
}
