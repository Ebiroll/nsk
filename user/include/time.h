/* Time. CLOCK_MONOTONIC counts from boot. CLOCK_REALTIME is seconds since
 * 1970, UTC, once someone has set it (clock_settime(); the shell's date;
 * wittypi from a Witty Pi's clock); until then it counts from boot too, so
 * a year before 2000 means "not set". There are no time zones: localtime()
 * is gmtime(). user/lib/time.c. */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <stddef.h>
#include <sys/types.h>
#include "neutrino.h"          /* struct sigevent, for timer_create() */

struct timespec { time_t tv_sec; long tv_nsec; };
#define CLOCK_REALTIME   0
#define CLOCK_MONOTONIC  2
#define CLOCKS_PER_SEC   1000000L
typedef long clock_t;

struct tm {
    int tm_sec, tm_min, tm_hour;    /* 0..60, 0..59, 0..23 */
    int tm_mday, tm_mon, tm_year;   /* 1..31, 0..11, years since 1900 */
    int tm_wday, tm_yday;           /* 0 = Sunday; 0..365 */
    int tm_isdst;                   /* always 0 */
};

int     clock_gettime(clockid_t id, struct timespec *ts);
int     clock_settime(clockid_t id, const struct timespec *ts);  /* CLOCK_REALTIME; EPERM without I/O privilege */
int     nanosleep(const struct timespec *req, struct timespec *rem);
time_t  time(time_t *t);
clock_t clock(void);

struct tm *gmtime_r(const time_t *t, struct tm *tm);
struct tm *gmtime(const time_t *t);
struct tm *localtime_r(const time_t *t, struct tm *tm);     /* = gmtime_r */
struct tm *localtime(const time_t *t);
time_t  timegm(struct tm *tm);          /* fields may be out of range (month 13, day 0): they are carried */
time_t  mktime(struct tm *tm);          /* = timegm */
size_t  strftime(char *s, size_t max, const char *fmt, const struct tm *tm);
char   *asctime_r(const struct tm *tm, char *buf);          /* 26 bytes */
char   *asctime(const struct tm *tm);
char   *ctime_r(const time_t *t, char *buf);
char   *ctime(const time_t *t);

/* --- timers: the POSIX calls over TimerCreate() and friends (neutrino.h) ---
 * A timer gives its event, a pulse (SIGEV_PULSE_INIT), when it expires. NSK
 * has no signals, so an event is required. They return 0, or -1 and errno. */
typedef int timer_t;
struct itimerspec {
    struct timespec it_interval;    /* then every so often; 0: once */
    struct timespec it_value;       /* when, or in how long; 0: stop */
};
#ifndef TIMER_ABSTIME
#define TIMER_ABSTIME   0x80000000u
#endif
int timer_create(clockid_t clock, struct sigevent *event, timer_t *id);
int timer_delete(timer_t id);
int timer_settime(timer_t id, int flags, const struct itimerspec *value, struct itimerspec *old);
int timer_gettime(timer_t id, struct itimerspec *value);    /* it_value: how long until it expires */
int timer_getoverrun(timer_t id);
#ifdef __cplusplus
}
#endif
