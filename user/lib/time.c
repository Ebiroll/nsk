/* <time.h>: the clocks, and calendar time. UTC only. */
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <sys/time.h>
#include <nsk.h>
#include <unistd.h>
#include <pthread.h>
#include <semaphore.h>

static uint64_t realtime_ns(void)
{
    uint64_t ns = 0;
    nsk_clock_realtime(0, &ns);
    return ns;
}

int clock_gettime(clockid_t id, struct timespec *ts)
{
    uint64_t ns = id == CLOCK_REALTIME ? realtime_ns() : ClockTime();
    ts->tv_sec = (time_t)(ns / 1000000000UL);
    ts->tv_nsec = (long)(ns % 1000000000UL);
    return 0;
}

int clock_settime(clockid_t id, const struct timespec *ts)
{
    uint64_t ns;
    int e;

    if (id != CLOCK_REALTIME || ts->tv_sec < 0 || ts->tv_nsec < 0 || ts->tv_nsec >= 1000000000L) {
        errno = EINVAL;
        return -1;
    }
    ns = (uint64_t)ts->tv_sec * 1000000000UL + (uint64_t)ts->tv_nsec;
    if ((e = nsk_clock_realtime(&ns, 0)) < 0) {
        errno = -e;
        return -1;
    }
    return 0;
}

int gettimeofday(struct timeval *tv, void *tz)
{
    uint64_t ns = realtime_ns();
    (void)tz;
    tv->tv_sec = (time_t)(ns / 1000000000UL);
    tv->tv_usec = (suseconds_t)((ns / 1000UL) % 1000000UL);
    return 0;
}

int settimeofday(const struct timeval *tv, const void *tz)
{
    struct timespec ts = { tv->tv_sec, tv->tv_usec * 1000L };
    (void)tz;
    return clock_settime(CLOCK_REALTIME, &ts);
}

time_t time(time_t *t)
{
    time_t now = (time_t)(realtime_ns() / 1000000000UL);
    if (t)
        *t = now;
    return now;
}

/* ---- calendar: days since 1970-01-01 to and from year, month, day ---------------
 * (the proleptic Gregorian calendar, in 400-year eras that begin on 1 March) */

static long days_from_civil(long y, long m, long d)     /* m 1..12 */
{
    y -= m <= 2;
    long era = (y >= 0 ? y : y - 399) / 400;
    long yoe = y - era * 400;                                   /* 0..399 */
    long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;  /* 0..365 */
    long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;           /* 0..146096 */
    return era * 146097 + doe - 719468;
}

static int leap(long y)
{
    return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
}

struct tm *gmtime_r(const time_t *t, struct tm *tm)
{
    static const short before[12] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
    long days = *t / 86400, rem = *t % 86400;

    if (rem < 0) {
        rem += 86400;
        days--;
    }
    long z = days + 719468;
    long era = (z >= 0 ? z : z - 146096) / 146097;
    long doe = z - era * 146097;
    long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    long mp = (5 * doy + 2) / 153;
    long d = doy - (153 * mp + 2) / 5 + 1;
    long m = mp < 10 ? mp + 3 : mp - 9;
    long y = yoe + era * 400 + (m <= 2);

    tm->tm_sec = (int)(rem % 60);
    tm->tm_min = (int)(rem / 60 % 60);
    tm->tm_hour = (int)(rem / 3600);
    tm->tm_mday = (int)d;
    tm->tm_mon = (int)m - 1;
    tm->tm_year = (int)(y - 1900);
    tm->tm_wday = (int)(((days % 7) + 11) % 7);                 /* 1970-01-01 was a Thursday */
    tm->tm_yday = before[m - 1] + (int)d - 1 + (m > 2 && leap(y));
    tm->tm_isdst = 0;
    return tm;
}

time_t timegm(struct tm *tm)
{
    long mon = tm->tm_mon, year = tm->tm_year + 1900L;
    time_t t;

    year += mon / 12;
    mon %= 12;
    if (mon < 0) {
        mon += 12;
        year--;
    }
    t = (days_from_civil(year, mon + 1, 1) + tm->tm_mday - 1) * 86400L +
        tm->tm_hour * 3600L + tm->tm_min * 60L + tm->tm_sec;
    gmtime_r(&t, tm);                   /* as mktime(): the fields are put in range, the weekday filled in */
    return t;
}

static struct tm the_tm;                /* of gmtime() and localtime(): not for threads */
struct tm *gmtime(const time_t *t)                          { return gmtime_r(t, &the_tm); }
struct tm *localtime_r(const time_t *t, struct tm *tm)      { return gmtime_r(t, tm); }
struct tm *localtime(const time_t *t)                       { return gmtime_r(t, &the_tm); }
time_t mktime(struct tm *tm)                                { return timegm(tm); }

/* ---- text ---------------------------------------------------------------------------- */

static const char days[7][10] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
static const char months[12][10] = { "January", "February", "March", "April", "May", "June", "July", "August",
                                     "September", "October", "November", "December" };

size_t strftime(char *s, size_t max, const char *fmt, const struct tm *tm)
{
    size_t len = 0;
    int wday = ((tm->tm_wday % 7) + 7) % 7, mon = ((tm->tm_mon % 12) + 12) % 12;
    long year = tm->tm_year + 1900L;

    if (!max)
        return 0;
    for (; *fmt; fmt++) {
        char part[40];
        const char *sub = 0;

        part[0] = 0;
        if (*fmt != '%') {
            part[0] = *fmt;
            part[1] = 0;
        } else {
            if (*++fmt == 'E' || *fmt == 'O')       /* the modifiers of other calendars: none here */
                fmt++;
            switch (*fmt) {
            case 'a': snprintf(part, sizeof(part), "%.3s", days[wday]); break;
            case 'A': snprintf(part, sizeof(part), "%s", days[wday]); break;
            case 'b':
            case 'h': snprintf(part, sizeof(part), "%.3s", months[mon]); break;
            case 'B': snprintf(part, sizeof(part), "%s", months[mon]); break;
            case 'c': sub = "%a %b %e %H:%M:%S %Y"; break;
            case 'C': snprintf(part, sizeof(part), "%02ld", year / 100); break;
            case 'd': snprintf(part, sizeof(part), "%02d", tm->tm_mday); break;
            case 'D': sub = "%m/%d/%y"; break;
            case 'e': snprintf(part, sizeof(part), "%2d", tm->tm_mday); break;
            case 'F': sub = "%Y-%m-%d"; break;
            case 'H': snprintf(part, sizeof(part), "%02d", tm->tm_hour); break;
            case 'I': snprintf(part, sizeof(part), "%02d", tm->tm_hour % 12 ? tm->tm_hour % 12 : 12); break;
            case 'j': snprintf(part, sizeof(part), "%03d", tm->tm_yday + 1); break;
            case 'm': snprintf(part, sizeof(part), "%02d", mon + 1); break;
            case 'M': snprintf(part, sizeof(part), "%02d", tm->tm_min); break;
            case 'n': strcpy(part, "\n"); break;
            case 'p': strcpy(part, tm->tm_hour < 12 ? "AM" : "PM"); break;
            case 'r': sub = "%I:%M:%S %p"; break;
            case 'R': sub = "%H:%M"; break;
            case 's': { struct tm copy = *tm; snprintf(part, sizeof(part), "%ld", (long)timegm(&copy)); break; }
            case 'S': snprintf(part, sizeof(part), "%02d", tm->tm_sec); break;
            case 't': strcpy(part, "\t"); break;
            case 'T':
            case 'X': sub = "%H:%M:%S"; break;
            case 'u': snprintf(part, sizeof(part), "%d", wday ? wday : 7); break;
            case 'w': snprintf(part, sizeof(part), "%d", wday); break;
            case 'x': sub = "%m/%d/%y"; break;
            case 'y': snprintf(part, sizeof(part), "%02ld", ((year % 100) + 100) % 100); break;
            case 'Y': snprintf(part, sizeof(part), "%ld", year); break;
            case 'z': strcpy(part, "+0000"); break;
            case 'Z': strcpy(part, "UTC"); break;
            case '%': strcpy(part, "%"); break;
            case 0:   fmt--; break;                 /* a lone % at the end */
            default:  part[0] = '%'; part[1] = *fmt; part[2] = 0; break;
            }
            if (sub)
                strftime(part, sizeof(part), sub, tm);
        }
        size_t n = strlen(part);
        if (len + n >= max) {                       /* does not fit: 0, as the standard says */
            s[0] = 0;
            return 0;
        }
        memcpy(s + len, part, n);
        len += n;
    }
    s[len] = 0;
    return len;
}

char *asctime_r(const struct tm *tm, char *buf)
{
    if (!strftime(buf, 26, "%a %b %e %H:%M:%S %Y\n", tm))
        strcpy(buf, "?\n");                         /* a year of more than four digits */
    return buf;
}

static char the_text[26];
char *asctime(const struct tm *tm)                  { return asctime_r(tm, the_text); }
char *ctime_r(const time_t *t, char *buf)           { struct tm tm; return asctime_r(gmtime_r(t, &tm), buf); }
char *ctime(const time_t *t)                        { return ctime_r(t, the_text); }

/* ---- timers ------------------------------------------------------------------------- */

static uint64_t ts_ns(const struct timespec *ts)
{
    return (uint64_t)ts->tv_sec * 1000000000UL + (uint64_t)ts->tv_nsec;
}

static void ns_ts(uint64_t ns, struct timespec *ts)
{
    ts->tv_sec = (time_t)(ns / 1000000000UL);
    ts->tv_nsec = (long)(ns % 1000000000UL);
}

static int result(int r)                /* a kernel call's answer, the POSIX way */
{
    if (r < 0) {
        errno = -r;
        return -1;
    }
    return 0;
}

int timer_create(clockid_t clock, struct sigevent *event, timer_t *id)
{
    int r = event ? TimerCreate(clock, event) : -ENOSYS;       /* no event would mean SIGALRM */
    if (r > 0)
        *id = r;
    return result(r);
}

int timer_delete(timer_t id)    { return result(TimerDestroy(id)); }

int timer_settime(timer_t id, int flags, const struct itimerspec *value, struct itimerspec *old)
{
    struct _itimer it, o;
    if (value) {
        it.nsec = ts_ns(&value->it_value);
        it.interval_nsec = ts_ns(&value->it_interval);
    }
    int r = TimerSettime(id, (unsigned)flags & TIMER_ABSTIME, value ? &it : 0, &o);
    if (r == 0 && old) {
        ns_ts(o.nsec, &old->it_value);
        ns_ts(o.interval_nsec, &old->it_interval);
    }
    return result(r);
}

int timer_gettime(timer_t id, struct itimerspec *value)
{
    struct _timer_info ti;
    int r = TimerInfo(0, id, 0, &ti);
    if (r < 0)
        return result(r);
    ns_ts(ti.otime.nsec, &value->it_value);
    ns_ts(ti.otime.interval_nsec, &value->it_interval);
    return 0;
}

int timer_getoverrun(timer_t id)
{
    struct _timer_info ti;
    int r = TimerInfo(0, id, _NTO_TIMER_RESET_OVERRUNS, &ti);
    if (r < 0)
        return result(r);
    return (int)ti.overruns;
}

/* With no signals there is no handler to catch SIGALRM: when the time is up
 * the process ends, which is that signal's default action. */
unsigned alarm(unsigned seconds)
{
    struct _itimer it = { (uint64_t)seconds * 1000000000UL, 0 }, old = { 0, 0 };
    TimerAlarm(CLOCK_REALTIME, &it, &old);
    return (unsigned)((old.nsec + 999999999UL) / 1000000000UL);
}

/* ---- waits with a time limit: TimerTimeout() and then the wait ----------------------
 * `abs` is a time on CLOCK_REALTIME, as POSIX has it. They return 0 or an
 * errno value (ETIMEDOUT), like the waits in sync.h. */

int pthread_mutex_timedlock(pthread_mutex_t *m, const struct timespec *abs)
{
    uint64_t ns = ts_ns(abs);
    if (pthread_mutex_trylock(m) == 0)
        return 0;
    TimerTimeout(CLOCK_REALTIME, _NTO_TIMEOUT_MUTEX | TIMER_ABSTIME, 0, &ns, 0);
    return -SyncMutexLock(m);
}

int pthread_mutex_clocklock(pthread_mutex_t *m, clockid_t clock, const struct timespec *abs)
{
    uint64_t ns = ts_ns(abs);
    if (clock != CLOCK_REALTIME && clock != CLOCK_MONOTONIC)
        return EINVAL;
    if (pthread_mutex_trylock(m) == 0)
        return 0;
    TimerTimeout(clock, _NTO_TIMEOUT_MUTEX | TIMER_ABSTIME, 0, &ns, 0);
    return -SyncMutexLock(m);
}

int pthread_cond_clockwait(pthread_cond_t *c, pthread_mutex_t *m, clockid_t clock,
                           const struct timespec *abs)
{
    uint64_t ns = ts_ns(abs);
    if (clock != CLOCK_REALTIME && clock != CLOCK_MONOTONIC)
        return EINVAL;
    TimerTimeout(clock, _NTO_TIMEOUT_CONDVAR | TIMER_ABSTIME, 0, &ns, 0);
    return -SyncCondvarWait(c, m);
}

/* On the clock the condition variable was made with (pthread_condattr_setclock());
 * a zeroed one, or PTHREAD_COND_INITIALIZER, means CLOCK_REALTIME. */
int pthread_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *abs)
{
    return pthread_cond_clockwait(c, m, c->__count == CLOCK_MONOTONIC ? CLOCK_MONOTONIC : CLOCK_REALTIME, abs);
}

int sem_timedwait(sem_t *s, const struct timespec *abs)
{
    uint64_t ns = ts_ns(abs);
    TimerTimeout(CLOCK_REALTIME, _NTO_TIMEOUT_SEM | TIMER_ABSTIME, 0, &ns, 0);
    return -SyncSemWait(s);
}
