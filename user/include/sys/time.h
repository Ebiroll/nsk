/* gettimeofday(), and struct timeval for select(). The real-time clock of
 * <time.h>: since 1970 once it has been set, from boot until then. */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <sys/types.h>

typedef long suseconds_t;
struct timeval { time_t tv_sec; suseconds_t tv_usec; };
struct timezone { int tz_minuteswest, tz_dsttime; };

int gettimeofday(struct timeval *tv, void *tz);
int settimeofday(const struct timeval *tv, const void *tz);
#ifdef __cplusplus
}
#endif
