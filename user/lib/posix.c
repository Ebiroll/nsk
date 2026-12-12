/*
 * More of the standard C library and POSIX, on top of what the other files
 * here provide: the rest of <string.h> and <stdlib.h>, <ctype.h>, FILE
 * streams, lseek/stat, and time. Plain, portable C; nothing here is fast.
 */
#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <sys/time.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/stat.h>
#include <nsk.h>
#include "iomsg.h"

/* ---- <ctype.h>, ASCII ------------------------------------------------------ */

int isdigit(int c)  { return c >= '0' && c <= '9'; }
int isupper(int c)  { return c >= 'A' && c <= 'Z'; }
int islower(int c)  { return c >= 'a' && c <= 'z'; }
int isalpha(int c)  { return isupper(c) || islower(c); }
int isalnum(int c)  { return isalpha(c) || isdigit(c); }
int isspace(int c)  { return c == ' ' || (c >= '\t' && c <= '\r'); }
int isblank(int c)  { return c == ' ' || c == '\t'; }
int isxdigit(int c) { return isdigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
int isprint(int c)  { return c >= 0x20 && c < 0x7f; }
int isgraph(int c)  { return c > 0x20 && c < 0x7f; }
int ispunct(int c)  { return isgraph(c) && !isalnum(c); }
int iscntrl(int c)  { return (c >= 0 && c < 0x20) || c == 0x7f; }
int toupper(int c)  { return islower(c) ? c - 'a' + 'A' : c; }
int tolower(int c)  { return isupper(c) ? c - 'A' + 'a' : c; }

/* ---- <string.h> --------------------------------------------------------------- */

void *memchr(const void *s, int c, size_t n)
{
    const unsigned char *p = s;
    for (; n; n--, p++)
        if (*p == (unsigned char)c)
            return (void *)p;
    return 0;
}

char *strcpy(char *dst, const char *src)
{
    char *d = dst;
    while ((*d++ = *src++))
        ;
    return dst;
}

char *strncpy(char *dst, const char *src, size_t n)
{
    size_t i = 0;
    for (; i < n && src[i]; i++)
        dst[i] = src[i];
    for (; i < n; i++)
        dst[i] = 0;
    return dst;
}

char *strcat(char *dst, const char *src)
{
    strcpy(dst + strlen(dst), src);
    return dst;
}

char *strncat(char *dst, const char *src, size_t n)
{
    char *d = dst + strlen(dst);
    while (n-- && *src)
        *d++ = *src++;
    *d = 0;
    return dst;
}

char *strrchr(const char *s, int c)
{
    const char *last = 0;
    do {
        if (*s == (char)c)
            last = s;
    } while (*s++);
    return (char *)last;
}

size_t strnlen(const char *s, size_t max)
{
    size_t n = 0;
    while (n < max && s[n])
        n++;
    return n;
}

size_t strspn(const char *s, const char *accept)
{
    size_t n = 0;
    while (s[n] && strchr(accept, s[n]))
        n++;
    return n;
}

size_t strcspn(const char *s, const char *reject)
{
    size_t n = 0;
    while (s[n] && !strchr(reject, s[n]))
        n++;
    return n;
}

char *strpbrk(const char *s, const char *accept)
{
    s += strcspn(s, accept);
    return *s ? (char *)s : 0;
}

char *strtok_r(char *s, const char *delim, char **save)
{
    if (!s)
        s = *save;
    s += strspn(s, delim);
    if (!*s) {
        *save = s;
        return 0;
    }
    char *end = s + strcspn(s, delim);
    if (*end)
        *end++ = 0;
    *save = end;
    return s;
}

char *strtok(char *s, const char *delim)
{
    static char *save;
    return strtok_r(s, delim, &save);
}

char *stpcpy(char *dst, const char *src)
{
    while ((*dst = *src++))
        dst++;
    return dst;
}

char *stpncpy(char *dst, const char *src, size_t n)
{
    size_t len = strnlen(src, n);
    strncpy(dst, src, n);
    return dst + len;
}

size_t strlcpy(char *dst, const char *src, size_t n)
{
    size_t len = strlen(src);
    if (n) {
        size_t copy = len < n - 1 ? len : n - 1;
        memcpy(dst, src, copy);
        dst[copy] = 0;
    }
    return len;
}

size_t strlcat(char *dst, const char *src, size_t n)
{
    size_t have = strnlen(dst, n);
    return have == n ? n + strlen(src) : have + strlcpy(dst + have, src, n - have);
}

char *strdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *copy = malloc(n);
    return copy ? memcpy(copy, s, n) : 0;
}

int strcasecmp(const char *a, const char *b)
{
    while (*a && tolower((unsigned char)*a) == tolower((unsigned char)*b))
        a++, b++;
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

int strncasecmp(const char *a, const char *b, size_t n)
{
    for (; n; n--, a++, b++) {
        int d = tolower((unsigned char)*a) - tolower((unsigned char)*b);
        if (d || !*a)
            return d;
    }
    return 0;
}

char *strerror(int err)
{
    static const struct { int no; const char *text; } known[] = {
        { 0, "No error" }, { EPERM, "Operation not permitted" }, { ENOENT, "No such file or directory" },
        { ESRCH, "No such process" }, { EIO, "I/O error" }, { ENOEXEC, "Exec format error" },
        { EBADF, "Bad file descriptor" }, { EAGAIN, "Resource temporarily unavailable" },
        { ENOMEM, "Not enough memory" }, { EFAULT, "Bad address" }, { EBUSY, "Device busy" },
        { EEXIST, "File exists" }, { ENOTDIR, "Not a directory" }, { EISDIR, "Is a directory" },
        { EINVAL, "Invalid argument" }, { ENFILE, "Too many open files" }, { ENOSPC, "No space left on device" },
        { ESPIPE, "Illegal seek" }, { EROFS, "Read-only file system" }, { EPIPE, "Broken pipe" },
        { ERANGE, "Result too large" }, { EDEADLK, "Resource deadlock avoided" },
        { ENOSYS, "Function not implemented" }, { ECONNRESET, "Connection reset by peer" },
        { ECONNREFUSED, "Connection refused" }, { ETIMEDOUT, "Connection timed out" },
        { EADDRINUSE, "Address already in use" }, { ENOTCONN, "Socket is not connected" },
    };
    static __thread char other[24];
    for (unsigned i = 0; i < sizeof(known) / sizeof(known[0]); i++)
        if (known[i].no == err)
            return (char *)known[i].text;
    snprintf(other, sizeof(other), "Error %d", err);
    return other;
}

/* The POSIX form: the text goes into the caller's buffer. */
int strerror_r(int err, char *buf, size_t len)
{
    const char *text = strerror(err);
    if (strlen(text) >= len) {
        if (len) {
            memcpy(buf, text, len - 1);
            buf[len - 1] = 0;
        }
        return ERANGE;
    }
    strcpy(buf, text);
    return 0;
}

/* ---- <stdlib.h> --------------------------------------------------------------- */

/* The digits of a number in `base`, as the strto* functions take them:
 * leading space, a sign, "0x" for base 16 (or 0) if a hex digit follows.
 * The magnitude is returned, held at `max` with *over set if it is larger.
 * *end is left at the start if there are no digits. An impossible base
 * gives EINVAL. */
static unsigned long long digits(const char *s, char **end, int base, unsigned long long max,
                                 int *neg, int *over)
{
    const char *start = s;
    unsigned long long v = 0;
    int any = 0;
    *neg = *over = 0;
    if (end)
        *end = (char *)start;
    if (base < 0 || base == 1 || base > 36) {
        errno = EINVAL;
        return 0;
    }
    while (isspace((unsigned char)*s)) s++;
    if (*s == '-') { *neg = 1; s++; } else if (*s == '+') s++;
    if ((base == 0 || base == 16) && s[0] == '0' && (s[1] == 'x' || s[1] == 'X') &&
        isxdigit((unsigned char)s[2])) {
        s += 2;
        base = 16;
    } else if (base == 0) {
        base = s[0] == '0' ? 8 : 10;
    }
    for (;; s++) {
        int d = isdigit((unsigned char)*s) ? *s - '0' :
                isalpha((unsigned char)*s) ? tolower((unsigned char)*s) - 'a' + 10 : 99;
        if (d >= base)
            break;
        any = 1;
        if (v > (max - (unsigned)d) / (unsigned)base)
            *over = 1;
        else
            v = v * (unsigned)base + (unsigned)d;
    }
    if (any && end)
        *end = (char *)s;
    if (*over) {
        errno = ERANGE;
        return max;
    }
    return v;
}

unsigned long long strtoull(const char *s, char **end, int base)
{
    int neg, over;
    unsigned long long v = digits(s, end, base, ~0ULL, &neg, &over);
    return over ? ~0ULL : neg ? -v : v;
}

long long strtoll(const char *s, char **end, int base)
{
    int neg, over;
    unsigned long long top = 1ULL << 63;            /* the magnitude of the most negative value */
    unsigned long long v = digits(s, end, base, top, &neg, &over);
    if (!neg && v == top) {                         /* one too many for a positive number */
        errno = ERANGE;
        return (long long)(top - 1);
    }
    return neg ? (long long)-v : (long long)v;
}

long strtol(const char *s, char **end, int base)            { return (long)strtoll(s, end, base); }
unsigned long strtoul(const char *s, char **end, int base)  { return (unsigned long)strtoull(s, end, base); }
int atoi(const char *s)                                     { return (int)strtol(s, 0, 10); }
long strtoimax(const char *s, char **end, int base)           { return (long)strtoull(s, end, base); }
unsigned long strtoumax(const char *s, char **end, int base)  { return (unsigned long)strtoull(s, end, base); }
long atol(const char *s)                                   { return strtol(s, 0, 10); }
int abs(int v)                                             { return v < 0 ? -v : v; }
long labs(long v)                                          { return v < 0 ? -v : v; }
long long llabs(long long v)                               { return v < 0 ? -v : v; }
long long atoll(const char *s)                             { return strtoll(s, 0, 10); }
div_t div(int num, int den)                                { return (div_t){ num / den, num % den }; }
ldiv_t ldiv(long num, long den)                            { return (ldiv_t){ num / den, num % den }; }
lldiv_t lldiv(long long num, long long den)                { return (lldiv_t){ num / den, num % den }; }
char *getenv(const char *name)                             { (void)name; return 0; }

/* Shell sort: no recursion, no extra memory, fine for what runs here. */
void qsort(void *base, size_t count, size_t size, int (*cmp)(const void *, const void *))
{
    char *a = base;
    for (size_t gap = count / 2; gap; gap /= 2)
        for (size_t i = gap; i < count; i++)
            for (size_t j = i; j >= gap && cmp(a + (j - gap) * size, a + j * size) > 0; j -= gap)
                for (size_t k = 0; k < size; k++) {
                    char t = a[(j - gap) * size + k];
                    a[(j - gap) * size + k] = a[j * size + k];
                    a[j * size + k] = t;
                }
}

void *bsearch(const void *key, const void *base, size_t count, size_t size,
              int (*cmp)(const void *, const void *))
{
    size_t lo = 0, hi = count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const void *e = (const char *)base + mid * size;
        int c = cmp(key, e);
        if (!c)
            return (void *)e;
        if (c < 0) hi = mid; else lo = mid + 1;
    }
    return 0;
}

static unsigned long rand_state = 1;
void srand(unsigned seed) { rand_state = seed; }
int rand(void)
{
    rand_state = rand_state * 6364136223846793005UL + 1442695040888963407UL;
    return (int)(rand_state >> 33);
}

void __assert_fail(const char *expr, const char *file, int line)
{
    printf("assertion failed: %s, %s line %d\n", expr, file, line);
    abort();
}

/* ---- descriptors: lseek, stat --------------------------------------------------- */

static int coid_of(int fd) { return fd >= 0 && fd <= 2 ? __stdio_fd : fd; }

off_t lseek(int fd, off_t offset, int whence)
{
    struct _io_lseek m = { _IO_LSEEK, sizeof(m), (uint16_t)whence, 0, offset };
    uint64_t now = 0;
    long r = MsgSend(coid_of(fd), &m, sizeof(m), &now, sizeof(now));
    if (r < 0) {
        errno = r == -ENOSYS ? ESPIPE : r == -ESRCH ? EBADF : (int)-r;   /* a device: no position */
        return -1;
    }
    return (off_t)now;
}

int fstat(int fd, struct stat *st)
{
    struct { uint16_t type, combine_len; uint32_t zero; } m = { _IO_STAT, 8, 0 };
    struct _io_stat_reply reply;
    long r = MsgSend(coid_of(fd), &m, sizeof(m), &reply, sizeof(reply));
    memset(st, 0, sizeof(*st));
    if (r == -ENOSYS) {                         /* a device server: a character device */
        st->st_mode = S_IFCHR | 0666;
        st->st_nlink = 1;
        return 0;
    }
    if (r < 0) {
        errno = r == -ESRCH ? EBADF : (int)-r;
        return -1;
    }
    st->st_mode = reply.mode;
    st->st_ino = reply.ino;
    st->st_size = (off_t)reply.size;
    st->st_nlink = 1;
    return 0;
}

int stat(const char *path, struct stat *st)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    int r = fstat(fd, st), e = errno;
    close(fd);
    errno = e;
    return r;
}

int access(const char *path, int mode)
{
    struct stat st;
    (void)mode;
    return stat(path, &st);
}

int isatty(int fd)
{
    struct stat st;
    return !fstat(fd, &st) && S_ISCHR(st.st_mode);
}

/* ---- time ----------------------------------------------------------------------- */

int nanosleep(const struct timespec *req, struct timespec *rem)
{
    if (req->tv_sec < 0 || req->tv_nsec < 0 || req->tv_nsec >= 1000000000L) {
        errno = EINVAL;
        return -1;
    }
    /* The kernel counts a sleep in whole clock ticks (1 ms) from the tick it
     * is in, so it can end up to a tick early: usleep(), delay(). POSIX
     * wants at least the time asked for, hence one tick more here. One
     * kernel call, so that a TimerTimeout() before it applies to the sleep. */
    int r = nanosleep_ns((uint64_t)req->tv_sec * 1000000000UL + (uint64_t)req->tv_nsec + 1000000UL);
    if (r < 0) {
        errno = -r;
        return -1;
    }
    if (rem)
        rem->tv_sec = rem->tv_nsec = 0;
    return 0;
}

clock_t clock(void)         { return (clock_t)(ClockTime() / 1000); }
unsigned sleep(unsigned s)  { nanosleep_ns((uint64_t)s * 1000000000UL); return 0; }
int sched_yield(void)       { return SchedYield(); }

/* ---- pthread odds and ends ---------------------------------------------------------- */

int pthread_equal(pthread_t a, pthread_t b)                     { return a == b; }
/* pthread_mutex_init() and the rest are in pthread.c. */

/* ---- FILE streams -------------------------------------------------------------------- */

struct _file {
    int     fd;                     /* -1: free */
    int     used, eof, err;
    int     unget;                  /* a pushed-back character, or -1 */
    int     rpos, rlen;             /* what is left in the read buffer */
    unsigned char rbuf[BUFSIZ];
};

#define NFILES 8
static struct _file files[NFILES + 3] = {
    [NFILES] = { 0, 1, 0, 0, -1, 0, 0, { 0 } }, [NFILES + 1] = { 1, 1, 0, 0, -1, 0, 0, { 0 } },
    [NFILES + 2] = { 2, 1, 0, 0, -1, 0, 0, { 0 } },
};
FILE *stdin = &files[NFILES], *stdout = &files[NFILES + 1], *stderr = &files[NFILES + 2];
static pthread_mutex_t files_lock;

FILE *fopen(const char *path, const char *mode)
{
    int plus = strchr(mode, '+') != 0;
    int flags = mode[0] == 'r' ? (plus ? O_RDWR : O_RDONLY) :
                mode[0] == 'w' ? (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_TRUNC :
                mode[0] == 'a' ? (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_APPEND : -1;
    FILE *f = 0;
    if (flags < 0) {
        errno = EINVAL;
        return 0;
    }
    pthread_mutex_lock(&files_lock);
    for (int i = 0; i < NFILES && !f; i++)
        if (!files[i].used) {
            f = &files[i];
            f->used = 1;
        }
    pthread_mutex_unlock(&files_lock);
    if (!f) {
        errno = ENFILE;
        return 0;
    }
    f->fd = open(path, flags);
    if (f->fd < 0) {
        f->used = 0;
        return 0;
    }
    f->eof = f->err = f->rpos = f->rlen = 0;
    f->unget = -1;
    return f;
}

int fclose(FILE *f)
{
    int r = f->fd > 2 ? close(f->fd) : 0;
    if (f < &files[NFILES])
        f->used = 0;
    return r < 0 ? EOF : 0;
}

int fgetc(FILE *f)
{
    if (f->unget >= 0) {
        int c = f->unget;
        f->unget = -1;
        return c;
    }
    if (f->rpos == f->rlen) {
        long n = f->eof ? 0 : read(f->fd, f->rbuf, sizeof(f->rbuf));
        if (n <= 0) {
            if (n < 0) f->err = 1; else f->eof = 1;
            return EOF;
        }
        f->rpos = 0;
        f->rlen = (int)n;
    }
    return f->rbuf[f->rpos++];
}

int getc(FILE *f)   { return fgetc(f); }
int getchar(void)   { return fgetc(stdin); }

int ungetc(int c, FILE *f)
{
    if (c == EOF || f->unget >= 0)
        return EOF;
    f->unget = c;
    f->eof = 0;
    return c;
}

size_t fread(void *buf, size_t size, size_t count, FILE *f)
{
    unsigned char *p = buf;
    size_t want = size * count, got = 0;
    int c;
    while (got < want && (c = fgetc(f)) != EOF)
        p[got++] = (unsigned char)c;
    return size ? got / size : 0;
}

char *fgets(char *buf, int size, FILE *f)
{
    int n = 0, c = 0;
    while (n < size - 1 && (c = fgetc(f)) != EOF) {
        buf[n++] = (char)c;
        if (c == '\n')
            break;
    }
    buf[n] = 0;
    return n ? buf : 0;
}

size_t fwrite(const void *buf, size_t size, size_t count, FILE *f)
{
    long n = write(f->fd, buf, size * count);
    if (n < 0) {
        f->err = 1;
        return 0;
    }
    return size ? (size_t)n / size : 0;
}

int fputc(int c, FILE *f)
{
    unsigned char ch = (unsigned char)c;
    return fwrite(&ch, 1, 1, f) == 1 ? ch : EOF;
}

int putc(int c, FILE *f)            { return fputc(c, f); }
int fputs(const char *s, FILE *f)   { size_t n = strlen(s); return fwrite(s, 1, n, f) == n ? 0 : EOF; }

int vfprintf(FILE *f, const char *fmt, va_list ap)
{
    char buf[512];
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    if (n > (int)sizeof(buf) - 1)
        n = sizeof(buf) - 1;
    return fwrite(buf, 1, (size_t)n, f) == (size_t)n ? n : EOF;
}

int fprintf(FILE *f, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vfprintf(f, fmt, ap);
    va_end(ap);
    return n;
}

int vsprintf(char *buf, const char *fmt, va_list ap) { return vsnprintf(buf, 0x7fffffff, fmt, ap); }

int sprintf(char *buf, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, 0x7fffffff, fmt, ap);
    va_end(ap);
    return n;
}

int fflush(FILE *f) { (void)f; return 0; }      /* nothing is held back on the way out */

int fseek(FILE *f, long offset, int whence)
{
    if (whence == SEEK_CUR)                     /* the descriptor is ahead by what is buffered */
        offset -= (f->rlen - f->rpos) + (f->unget >= 0);
    if (lseek(f->fd, offset, whence) < 0)
        return -1;
    f->rpos = f->rlen = f->eof = 0;
    f->unget = -1;
    return 0;
}

long ftell(FILE *f)
{
    long pos = lseek(f->fd, 0, SEEK_CUR);
    return pos < 0 ? -1 : pos - (f->rlen - f->rpos) - (f->unget >= 0);
}

void rewind(FILE *f)    { fseek(f, 0, SEEK_SET); f->err = 0; }
int feof(FILE *f)       { return f->eof; }
int ferror(FILE *f)     { return f->err; }
void clearerr(FILE *f)  { f->eof = f->err = 0; }
int fileno(FILE *f)     { return f->fd; }
int remove(const char *path) { return unlink(path); }

void perror(const char *what)
{
    int e = errno;
    if (what && *what)
        fprintf(stderr, "%s: %s\n", what, strerror(e));
    else
        fprintf(stderr, "%s\n", strerror(e));
}
