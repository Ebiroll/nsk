/* Start-up code: the kernel enters _start(arg0, arg1) at EL0 on a fresh
 * stack with TLS already set up. Returning from main ends the process. */
#include <stdlib.h>
#include <fcntl.h>
#include <nsk.h>
#include "neutrino.h"

long __nsk_arg[2];
int  __stdio_fd = -1;
int main(void);

void _start(long arg0, long arg1)
{
    __nsk_arg[0] = arg0;
    __nsk_arg[1] = arg1;
    char dev[32];
    if (nsk_stdio_path(dev, sizeof(dev)) == 0)  /* the terminal we were started on */
        __stdio_fd = open(dev, O_RDWR);         /* descriptors 0, 1 and 2 */
    exit(main());
}
