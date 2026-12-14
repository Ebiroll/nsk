/*
 * diskbench: how fast a disk's file system writes and reads one big file.
 * It writes <MiB> of a known pattern in 64 KiB write() calls, ends with
 * fsync(), then reads the file back and checks every byte. Nothing is
 * cached between the two (NSK has no page cache), so both numbers are the
 * disk's and the drivers'. Only the time inside write(), fsync(), close()
 * and read() counts, not making and checking the pattern.
 */
#ifdef __USAGE
%C - write and read back one big file, and report MB/s

  diskbench [<MiB> [<disk>]]   default 100 MiB; disk 0: /usb (default), 1: /sd
The file is <mount>/diskbench.tmp; it is removed afterwards.
#endif
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/trace.h>
#include "nsk.h"

#define CHUNK   65536
#define EV_PHASE 20                     /* trace marks: 1 write, 2 sync, 3 read; second value 0 start, 1 end */

static uint64_t buf[CHUNK / 8], want[CHUNK / 8];

static uint64_t now(void)                       /* microseconds */
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
}

/* MB/s (millions of bytes) with one decimal, as two numbers to print */
static unsigned rate10(unsigned mib, uint64_t us)
{
    const uint64_t ms = us / 1000;
    return ms ? (unsigned)((uint64_t)mib * 1048576 * 10 / 1000 / ms) : 0;
}

static void fill(uint64_t *b, unsigned chunk)
{
    uint64_t x = 0x9e3779b97f4a7c15ull * (chunk + 1);
    for (unsigned i = 0; i < CHUNK / 8; i++) {
        x ^= x << 13, x ^= x >> 7, x ^= x << 17;
        b[i] = x;
    }
}

int main(void)
{
    const unsigned mib = __nsk_arg[0] > 0 && __nsk_arg[0] <= 4096 ? (unsigned)__nsk_arg[0] : 100;
    const char *path = __nsk_arg[1] == 1 ? "/sd/diskbench.tmp" : "/usb/diskbench.tmp";
    const unsigned chunks = mib * (1048576 / CHUNK);

    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        printf("diskbench: cannot create %s\n", path);
        return 1;
    }
    printf("diskbench: %u MiB to %s, %d KiB a call\n", mib, path, CHUNK / 1024);
    trace_logi(EV_PHASE, 1, 0);
    uint64_t wr = 0, t;
    for (unsigned c = 0; c < chunks; c++) {
        fill(buf, c);
        for (size_t done = 0; done < CHUNK; ) {
            t = now();
            long n = write(fd, (char *)buf + done, CHUNK - done);
            wr += now() - t;
            if (n <= 0) {
                printf("diskbench: write failed after %u KiB\n", c * (CHUNK / 1024));
                close(fd);
                unlink(path);
                return 1;
            }
            done += (size_t)n;
        }
    }
    trace_logi(EV_PHASE, 2, 0);
    t = now();
    fsync(fd);
    close(fd);
    const uint64_t sync = now() - t;
    trace_logi(EV_PHASE, 2, 1);
    printf("  write: %u ms + %u ms to sync = %u.%u MB/s\n", (unsigned)(wr / 1000), (unsigned)(sync / 1000),
           rate10(mib, wr + sync) / 10, rate10(mib, wr + sync) % 10);

    fd = open(path, O_RDONLY);
    if (fd < 0) {
        printf("diskbench: cannot open it again\n");
        return 1;
    }
    unsigned bad = 0;
    trace_logi(EV_PHASE, 3, 0);
    uint64_t rd = 0;
    for (unsigned c = 0; c < chunks && !bad; c++) {
        for (size_t done = 0; done < CHUNK; ) {
            t = now();
            long n = read(fd, (char *)buf + done, CHUNK - done);
            rd += now() - t;
            if (n <= 0) {
                printf("diskbench: read failed after %u KiB\n", c * (CHUNK / 1024));
                bad = 1;
                break;
            }
            done += (size_t)n;
        }
        fill(want, c);
        if (!bad && memcmp(buf, want, CHUNK)) {
            printf("diskbench: WRONG DATA in the 64 KiB at %u KiB\n", c * (CHUNK / 1024));
            bad = 1;
        }
    }
    trace_logi(EV_PHASE, 3, 1);
    close(fd);
    if (!bad)
        printf("  read:  %u ms = %u.%u MB/s, every byte as written\n", (unsigned)(rd / 1000), rate10(mib, rd) / 10,
               rate10(mib, rd) % 10);
    unlink(path);
    return bad;
}
