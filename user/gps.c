/*
 * gps: reads a GPS receiver's NMEA sentences from a serial port and shows
 * them, or sets the clock from them. It uses the port the way a program
 * written for QNX does: glob() for /dev/serusb*, termios for 9600 baud raw,
 * select() with a time limit and read().
 */
#ifdef __USAGE
%C - show a GPS receiver's NMEA sentences, or set the clock from it

run %C [0]       20 sentences from the last /dev/serusb*, and the time it gives
runio %C 1       wait up to 60 s for a valid time (RMC) and set the clock from it
runio %C 2       the same without a word, 5 s: for a boot script
Needs devc-serusb (start serusb).
#endif
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <nsk.h>
#include <sys/select.h>

#define MAX_LINE 256

static long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

/* 1: a line is in `line`. 0: the time ran out. -1: the device failed. */
static int read_line(int fd, char *line, size_t *length, long deadline_ms)
{
    for (;;) {
        long left = deadline_ms - now_ms();
        if (left <= 0)
            return 0;
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(fd, &readable);
        struct timeval tv = { left / 1000, (left % 1000) * 1000 };
        int ready = select(fd + 1, &readable, NULL, NULL, &tv);
        if (ready < 0)
            return -1;
        if (ready == 0)
            return 0;
        char c;
        if (read(fd, &c, 1) <= 0)
            return -1;
        if (*length < MAX_LINE - 1)
            line[(*length)++] = c;
        if (c == '\n') {
            line[*length] = 0;
            *length = 0;
            return 1;
        }
    }
}

static int checksum_ok(const char *line)
{
    unsigned char sum = 0;
    const char *p = line + 1;
    if (line[0] != '$')
        return 0;
    while (*p && *p != '*')
        sum ^= (unsigned char)*p++;
    return *p == '*' && strtoul(p + 1, NULL, 16) == sum;
}

/* A valid $..RMC sentence gives the time, UTC. */
static int parse_rmc(const char *sentence, struct timespec *utc)
{
    char copy[MAX_LINE], *fields[13], *p = copy;
    int count = 0;
    struct tm tm;

    if (!checksum_ok(sentence) || strlen(sentence) < 7 || strncmp(sentence + 3, "RMC,", 4) != 0)
        return 0;
    snprintf(copy, sizeof(copy), "%s", sentence);
    while (count < 13) {
        fields[count++] = p;
        if (!(p = strchr(p, ',')))
            break;
        *p++ = 0;
    }
    if (count < 10 || fields[2][0] != 'A' || strlen(fields[1]) < 6 || strlen(fields[9]) != 6)
        return 0;
    memset(&tm, 0, sizeof(tm));
    if (sscanf(fields[1], "%2d%2d%2d", &tm.tm_hour, &tm.tm_min, &tm.tm_sec) != 3 ||
        sscanf(fields[9], "%2d%2d%2d", &tm.tm_mday, &tm.tm_mon, &tm.tm_year) != 3)
        return 0;
    tm.tm_mon -= 1;
    tm.tm_year += 100;
    utc->tv_sec = timegm(&tm);
    utc->tv_nsec = 0;
    if (fields[1][6] == '.')                    /* hundredths, as the receivers give them */
        for (int i = 7, scale = 100000000; fields[1][i] >= '0' && fields[1][i] <= '9' && scale; i++, scale /= 10)
            utc->tv_nsec += (fields[1][i] - '0') * scale;
    return 1;
}

int main(void)
{
    int mode = (int)__nsk_arg[0], quiet = mode == 2, set = mode >= 1;
    char device[64], line[MAX_LINE], stamp[40];
    size_t length = 0;
    glob_t found;

    if (glob("/dev/serusb*", 0, NULL, &found) != 0 || found.gl_pathc == 0) {
        if (!quiet)
            printf("gps: no USB serial device (/dev/serusb*): start serusb\n");
        return 1;
    }
    snprintf(device, sizeof(device), "%s", found.gl_pathv[found.gl_pathc - 1]);
    globfree(&found);
    int fd = open(device, O_RDONLY | O_NOCTTY);
    if (fd < 0) {
        printf("gps: cannot open %s (%s)\n", device, strerror(errno));
        return 1;
    }
    struct termios tio;
    if (tcgetattr(fd, &tio) == 0) {
        cfmakeraw(&tio);
        cfsetispeed(&tio, B9600);
        cfsetospeed(&tio, B9600);
        tio.c_cc[VMIN] = 1;
        tio.c_cc[VTIME] = 0;
        tcsetattr(fd, TCSANOW, &tio);
    } else if (!quiet) {
        printf("gps: %s has no terminal settings (%s)\n", device, strerror(errno));
    }

    long deadline = now_ms() + (quiet ? 5000 : set ? 60000 : 10000);
    int lines = 0, bad = 0, r, timed = 0;
    struct timespec utc, now;
    while ((r = read_line(fd, line, &length, deadline)) > 0) {
        lines++;
        if (!checksum_ok(line))
            bad++;
        if (!set)
            printf("%s", line);
        if (parse_rmc(line, &utc)) {
            timed = 1;
            if (set)
                break;
        }
        if (!set && lines == 20)
            break;
    }
    close(fd);
    if (r < 0 && !quiet)
        printf("gps: reading %s failed (%s)\n", device, strerror(errno));
    if (!timed) {
        if (!quiet)
            printf("gps: %d sentences from %s (%d with a wrong checksum), none with a valid time: no fix yet\n",
                   lines, device, bad);
        return 1;
    }
    strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", gmtime(&utc.tv_sec));
    clock_gettime(CLOCK_REALTIME, &now);
    long off = (long)(now.tv_sec - utc.tv_sec);
    if (!set) {
        printf("gps: %d sentences from %s (%d with a wrong checksum); GPS time %s UTC, the clock is %ld s %s\n",
               lines, device, bad, stamp, off < 0 ? -off : off, off < 0 ? "behind" : "ahead");
        return 0;
    }
    if (off >= -2 && off <= 2) {
        if (!quiet)
            printf("gps: the clock agrees with the GPS (%s UTC)\n", stamp);
    } else if (clock_settime(CLOCK_REALTIME, &utc) == 0) {
        printf("gps: clock set from the GPS: %s UTC (was %ld s %s)\n", stamp, off < 0 ? -off : off,
               off < 0 ? "behind" : "ahead");
    } else {
        printf("gps: setting the clock failed (%s): runio gps %d\n", strerror(errno), mode);
        return 1;
    }
    return 0;
}
