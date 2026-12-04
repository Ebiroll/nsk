/* myprog: a first program of your own for NSK. */
#include <stdio.h>
#include <unistd.h>
#include <nsk.h>

int main(void)
{
    printf("myprog: hello from the SD card, pid %d, on CPU %d, arguments %ld and %ld\n",
           getpid(), nsk_cpu(), __nsk_arg[0], __nsk_arg[1]);
    return 0;
}
