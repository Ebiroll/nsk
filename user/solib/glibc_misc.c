/* glibc on NSK: errno, the environment, the process, time, the dynamic
 * linker's calls, and the log of what was only a stub. See glibc.h. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include "glibc.h"
#include "solib.h"

int glibc_verbose;

/* ---- what is said --------------------------------------------------------------- */

#define MAX_STUBS 96
static const char *stub_names[MAX_STUBS];
static int nstubs;

void glibc_stub_log(int *once, const char *func, const char *fmt, ...)
{
    char line[200];
    va_list ap;
    if (__atomic_exchange_n(once, 1, __ATOMIC_SEQ_CST))
        return;
    if (!strncmp(func, "g_", 2))
        func += 2;
    int n = __atomic_fetch_add(&nstubs, 1, __ATOMIC_SEQ_CST);
    if (n < MAX_STUBS)
        stub_names[n] = func;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fprintf(stderr, "glibc stub: %s: %s\n", func, line);
}

int glibc_stubs_called(const char **names, int max)
{
    int n = nstubs < MAX_STUBS ? nstubs : MAX_STUBS;
    for (int i = 0; i < n && i < max; i++)
        names[i] = stub_names[i];
    return n;
}

void glibc_trace(const char *fmt, ...)
{
    char line[200];
    va_list ap;
    if (!glibc_verbose)
        return;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fprintf(stderr, "glibc: %s\n", line);
}

/* ---- errno ---------------------------------------------------------------------- */

/* NSK's numbers are QNX's. Up to 34 the two systems agree (but for EAGAIN's
 * neighbours, which neither uses differently); above that they do not. */
int g_errno_from_nsk(int e)
{
    switch (e) {
    case EDEADLK:       return 35;
    case ENAMETOOLONG:  return 36;
    case ENOLCK:        return 37;
    case ENOSYS:        return 38;
    case ENOTEMPTY:     return 39;
    case ELOOP:         return 40;
    case ENOMSG:        return 42;
    case EIDRM:         return 43;
    case ENOLINK:       return 67;
    case EPROTO:        return 71;
    case EBADMSG:       return 74;
    case EOVERFLOW:     return 75;
    case EILSEQ:        return 84;
    case ENOTSOCK:      return 88;
    case EDESTADDRREQ:  return 89;
    case EMSGSIZE:      return 90;
    case EPROTOTYPE:    return 91;
    case ENOPROTOOPT:   return 92;
    case EPROTONOSUPPORT: return 93;
    case ENOTSUP:
    case EOPNOTSUPP:    return 95;
    case EAFNOSUPPORT:  return 97;
    case EADDRINUSE:    return 98;
    case EADDRNOTAVAIL: return 99;
    case ENETDOWN:      return 100;
    case ENETUNREACH:   return 101;
    case ENETRESET:     return 102;
    case ECONNABORTED:  return 103;
    case ECONNRESET:    return 104;
    case ENOBUFS:       return 105;
    case EISCONN:       return 106;
    case ENOTCONN:      return 107;
    case ETIMEDOUT:     return 110;
    case ECONNREFUSED:  return 111;
    case EHOSTUNREACH:  return 113;
    case EALREADY:      return 114;
    case EINPROGRESS:   return 115;
    case ECANCELED:     return 125;
    case EOWNERDEAD:    return 130;
    case ENOTRECOVERABLE: return 131;
    }
    return e <= 34 ? e : G_EIO;
}

long g_fail(int linux_errno)
{
    errno = linux_errno;
    return -1;
}

long g_fail_nsk(void)
{
    errno = g_errno_from_nsk(errno);
    return -1;
}

int *g___errno_location(void)
{
    return &errno;
}

char *g_strerror(int e)
{
    switch (e) {                                /* Linux's numbers */
    case 0:   return "Success";
    case 1:   return "Operation not permitted";
    case 2:   return "No such file or directory";
    case 5:   return "Input/output error";
    case 9:   return "Bad file descriptor";
    case 11:  return "Resource temporarily unavailable";
    case 12:  return "Cannot allocate memory";
    case 13:  return "Permission denied";
    case 16:  return "Device or resource busy";
    case 17:  return "File exists";
    case 19:  return "No such device";
    case 20:  return "Not a directory";
    case 21:  return "Is a directory";
    case 22:  return "Invalid argument";
    case 25:  return "Inappropriate ioctl for device";
    case 28:  return "No space left on device";
    case 34:  return "Numerical result out of range";
    case 38:  return "Function not implemented";
    case 95:  return "Operation not supported";
    case 110: return "Connection timed out";
    }
    static __thread char buf[32];
    snprintf(buf, sizeof(buf), "Linux error %d", e);
    return buf;
}

/* ---- the environment -------------------------------------------------------------- */

#define MAX_ENV 16
static const char *env[MAX_ENV];
static int nenv;

int glibc_setenv(const char *assignment)
{
    if (nenv == MAX_ENV || !strchr(assignment, '='))
        return -1;
    env[nenv++] = assignment;
    return 0;
}

/* NSK has no environment. The libraries get what the program set. */
char *g_getenv(const char *name);
char *g_getenv(const char *name)
{
    size_t n = strlen(name);
    char *value = 0;
    for (int i = 0; i < nenv; i++)
        if (!strncmp(env[i], name, n) && env[i][n] == '=')
            value = (char *)env[i] + n + 1;
    glibc_trace("getenv(\"%s\") = %s", name, value ? value : "NULL");
    return value;
}

/* ---- the process and the system --------------------------------------------------- */

char g___libc_single_threaded;                  /* 0: libstdc++ uses atomic reference counts */

void g___cxa_finalize(void *dso)
{
    (void)dso;                                  /* the libraries are never unloaded */
}

void g___assert_fail(const char *expr, const char *file, unsigned line, const char *func)
{
    fprintf(stderr, "%s:%u: %s: Assertion `%s' failed.\n", file, line, func ? func : "?", expr);
    abort();
}

/* The auxiliary vector a Linux process gets from the kernel. AT_HWCAP is
 * what a library asks to choose code for the CPU: the answer is "ARMv8.0
 * with floating point and Advanced SIMD", which every board NSK runs on has
 * (and QEMU's Cortex-A72 has no more). */
unsigned long g___getauxval(unsigned long type)
{
    unsigned long v = 0;
    switch (type) {
    case 6:  v = 4096; break;                   /* AT_PAGESZ */
    case 16: v = 3; break;                      /* AT_HWCAP: HWCAP_FP | HWCAP_ASIMD */
    case 17: v = 1000; break;                   /* AT_CLKTCK */
    case 26: v = 0; break;                      /* AT_HWCAP2 */
    default: STUB("type %lu: 0", type); break;
    }
    glibc_trace("getauxval(%lu) = 0x%lx", type, v);
    return v;
}

int g_get_nprocs(void)
{
    return (int)sysconf(_SC_NPROCESSORS_ONLN);
}

long g_sysconf(int name)
{
    switch (name) {
    case 30: return 4096;                               /* _SC_PAGESIZE */
    case 83: return sysconf(_SC_NPROCESSORS_CONF);
    case 84: return sysconf(_SC_NPROCESSORS_ONLN);
    case 2:  return 1000;                               /* _SC_CLK_TCK */
    }
    STUB("name %d: -1", name);
    return g_fail(G_EINVAL);
}

int g_getpagesize(void) { return 4096; }
unsigned g_geteuid(void) { return 0; }

/* syscall(): what glibc has no function for. The thread id is real; the
 * rest is logged and refused. */
long g_syscall(long nr, long a, long b, long c, long d, long e)
{
    switch (nr) {
    case 178: return __tls()->__tid;                    /* gettid */
    case 172: return getpid();                          /* getpid */
    }
    fprintf(stderr, "glibc: syscall(%ld, 0x%lx, 0x%lx, 0x%lx, 0x%lx, 0x%lx): ENOSYS%s\n", nr, a, b, c, d, e,
            nr == 122 ? " (sched_setaffinity)" : nr == 123 ? " (sched_getaffinity)" : "");
    STUB("nr %ld", nr);
    return g_fail(G_ENOSYS);
}

int g_system(const char *cmd)
{
    STUB("\"%s\": -1", cmd ? cmd : "(null)");
    return cmd ? -1 : 0;
}

/* Not entropy: a generator started from the clock. Enough for hash seeds
 * and temporary names, which is what libstdc++ wants it for. */
static uint64_t rnd_state;
unsigned g_arc4random(void)
{
    STUB("pseudo-random numbers from the clock");
    if (!rnd_state) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        rnd_state = (uint64_t)ts.tv_nsec * 0x9e3779b97f4a7c15UL + (uint64_t)ts.tv_sec + 1;
    }
    rnd_state ^= rnd_state << 13;
    rnd_state ^= rnd_state >> 7;
    rnd_state ^= rnd_state << 17;
    return (unsigned)(rnd_state >> 16);
}

int g_getentropy(void *buf, size_t n)
{
    for (size_t i = 0; i < n; i++)
        ((uint8_t *)buf)[i] = (uint8_t)g_arc4random();
    return 0;
}

/* ---- time --------------------------------------------------------------------------- */

int g_clock_gettime(int id, struct g_timespec *ts)
{
    /* Linux: 0 REALTIME, 1 MONOTONIC, 2 and 3 CPU time, 4 MONOTONIC_RAW,
     * 5 and 6 the coarse ones, 7 BOOTTIME */
    int nsk = id == 0 || id == 5 ? CLOCK_REALTIME : CLOCK_MONOTONIC;
    if (id == 2 || id == 3)
        STUB("clock %d (CPU time): the monotonic clock", id);
    return clock_gettime(nsk, (struct timespec *)ts) ? (int)g_fail_nsk() : 0;
}

struct g_tm {
    int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst;
    long tm_gmtoff;
    const char *tm_zone;
};

struct g_tm *g_localtime_r(const long *t, struct g_tm *out)
{
    struct tm tm;
    if (!localtime_r(t, &tm))
        return 0;
    memset(out, 0, sizeof(*out));
    memcpy(out, &tm, sizeof(tm) < sizeof(*out) ? sizeof(tm) : sizeof(*out));
    out->tm_gmtoff = 0;
    out->tm_zone = "UTC";
    return out;
}

/* ---- the dynamic linker --------------------------------------------------------------- */

static __thread const char *dl_err;

/* Only what is loaded already can be "opened": the libraries' own optional
 * plug-ins (OpenCL) are not there. */
void *g_dlopen(const char *file, int mode)
{
    (void)mode;
    if (!file)
        return (void *)-2L;                             /* the whole program */
    const char *slash = strrchr(file, '/');
    for (int i = 0; solib_by_index(i); i++)
        if (!strcmp(solib_by_index(i)->name, slash ? slash + 1 : file))
            return solib_by_index(i);
    fprintf(stderr, "glibc: dlopen(\"%s\"): not loaded, and nothing is loaded on request\n", file);
    dl_err = "solib: libraries are not loaded on request";
    return 0;
}

void *g_dlsym(void *handle, const char *name)
{
    struct solib *lib = handle == 0 || handle == (void *)-1L || handle == (void *)-2L ? 0 : handle;
    void *addr = solib_sym(lib, name);
    glibc_trace("dlsym(%p, \"%s\") = %p", handle, name, addr);
    if (!addr)
        dl_err = "solib: symbol not found";
    return addr;
}

char *g_dlerror(void)
{
    const char *e = dl_err;
    dl_err = 0;
    return (char *)e;
}

int g_dlclose(void *handle)
{
    (void)handle;
    return 0;
}

int g_dl_iterate_phdr(int (*cb)(struct solib_phdr_info *, size_t, void *), void *data)
{
    return solib_iterate_phdr(cb, data);
}

/* libgcc's unwinder asks this for every frame of an exception's way up:
 * which object is this address in, and where is its table of unwind
 * information (PT_GNU_EH_FRAME). */
int g__dl_find_object(void *pc, struct solib_find_object *result)
{
    return solib_find_object(pc, result);
}
