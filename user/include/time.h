/* Time. NSK has no real-time clock yet: both clocks count from boot, and
 * time() returns the seconds since boot. */
#pragma once
#include <sys/types.h>

struct timespec { time_t tv_sec; long tv_nsec; };
#define CLOCK_REALTIME   0
#define CLOCK_MONOTONIC  2
#define CLOCKS_PER_SEC   1000000L
typedef long clock_t;

int     clock_gettime(clockid_t id, struct timespec *ts);
int     nanosleep(const struct timespec *req, struct timespec *rem);
time_t  time(time_t *t);
clock_t clock(void);
