/* gettimeofday(), and struct timeval for select(). Like time(), it counts
 * from boot: NSK has no real-time clock yet. */
#pragma once
#include <sys/types.h>

typedef long suseconds_t;
struct timeval { time_t tv_sec; suseconds_t tv_usec; };
struct timezone { int tz_minuteswest, tz_dsttime; };

int gettimeofday(struct timeval *tv, void *tz);
