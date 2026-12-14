/*
 * hello_tracemark: timing operations that depend on the hardware, with
 * marks of your own in the kernel trace (<sys/trace.h>, QNX's calls).
 *
 *     trace run hello_tracemark
 *     trace list                        the marks among the kernel's records
 *     trace dump /sd/ht.trc             for tools/nsktrace.py and Perfetto
 *
 * It measures two things:
 *
 *   - reading 64 KiB from a file on the USB disk (/usb), or on the SD card
 *     if there is none, three times. Between the marks the trace shows the
 *     message to the file server, what its driver does, the interrupts
 *     and the reply;
 *   - sleeping 1 ms: how late after the millisecond the timer wakes us.
 *
 * Each mark costs a kernel call, about 2 us on a Pi 4, so marks belong
 * around operations, not inside the tightest loop.
 */
#ifdef __USAGE
%C - time disk reads (USB disk, else SD card) and a sleep, with user events in the kernel trace

  hello_tracemark [<reads>]     default 3, at most 20
Run it with "trace run hello_tracemark", then "trace list".
#endif
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/trace.h>
#include <unistd.h>
#include "nsk.h"

/* Our event codes: any number from 0 to 1023 */
#define EV_INFO    1                    /* a text */
#define EV_READ    10                   /* d1: which read, d2: 0 start, else bytes read */
#define EV_SLEEP   11                   /* d1: microseconds asked for, d2: 0 start, 1 end */

#define CHUNK      (64 * 1024)
static char buf[CHUNK];

/* The first file on that disk big enough for one chunk. */
static int pick_file(const char *disk, char *path, size_t size)
{
    DIR *d = opendir(disk);
    if (!d)
        return -1;
    struct dirent *e;
    int found = -1;
    while ((e = readdir(d)))
        if (e->d_size >= CHUNK && e->d_name[0] != '.') {
            snprintf(path, size, "%s/%s", disk, e->d_name);
            found = 0;
            break;
        }
    closedir(d);
    return found;
}

int main(void)
{
    const int reads = __nsk_arg[0] > 0 && __nsk_arg[0] <= 20 ? (int)__nsk_arg[0] : 3;
    char path[96];

    /* A USB disk if one is there (devb-umass serves it as /usb), else the SD card. */
    if (pick_file("/usb", path, sizeof(path)) < 0 && pick_file("/sd", path, sizeof(path)) < 0) {
        printf("hello_tracemark: no file of %d KiB or more on /usb or /sd\n", CHUNK / 1024);
        return 1;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        printf("hello_tracemark: cannot open %s\n", path);
        return 1;
    }
    trace_logf(EV_INFO, "reading %s", path);

    for (int i = 0; i < reads; i++) {
        lseek(fd, 0, SEEK_SET);                         /* the same 64 KiB each time */
        trace_logi(EV_READ, (unsigned)i, 0);            /* start */
        long n = read(fd, buf, sizeof(buf));
        trace_logi(EV_READ, (unsigned)i, n > 0 ? (unsigned)n : 0);     /* end: how much came */
    }
    close(fd);

    trace_logi(EV_SLEEP, 1000, 0);
    usleep(1000);
    trace_logi(EV_SLEEP, 1000, 1);

    trace_logs(EV_INFO, "done");
    printf("hello_tracemark: %d reads of %d KiB from %s and a 1 ms sleep; see \"trace list\"\n", reads,
           CHUNK / 1024, path);
    return 0;
}
