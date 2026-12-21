/* Minimal printf: %d %i %u %o %x %X %p %s %c %%, with l/ll, width, 0 and - flags. */
#include "kernel.h"

struct out { char *buf; size_t n, pos; };

/* The system log: the last KLOG_SIZE bytes of console output. */
#ifdef NSK_RV32
#define KLOG_SIZE 4096
#else
#define KLOG_SIZE   (128 * 1024)
#endif
static char klog[KLOG_SIZE];
static uint64_t klog_total;             /* bytes ever logged; the newest is at total - 1 */

static unsigned console_lock;

static uint64_t console_acquire(void)
{
    uint64_t d = irq_save();
    while (__atomic_exchange_n(&console_lock, 1, __ATOMIC_ACQUIRE))
#ifdef NSK_RV32
        __asm__ volatile("nop");
#else
        __asm__ volatile("yield");
#endif
    return d;
}

static void console_release(uint64_t d)
{
    __atomic_store_n(&console_lock, 0, __ATOMIC_RELEASE);
    irq_restore(d);
}

static void log_append(const char *s, size_t n)
{
    while (n--)
        klog[klog_total++ % KLOG_SIZE] = *s++;
}

void klog_add(const char *s, size_t n)
{
    uint64_t d = console_acquire();
    log_append(s, n);
    console_release(d);
}

/* Up to len bytes from position *pos (clamped to what is still kept). */
long klog_read(uint64_t *pos, char *buf, size_t len)
{
    uint64_t d = console_acquire();
    uint64_t oldest = klog_total > KLOG_SIZE ? klog_total - KLOG_SIZE : 0;
    size_t n = 0;
    if (*pos < oldest)
        *pos = oldest;
    while (n < len && *pos < klog_total)
        buf[n++] = klog[(*pos)++ % KLOG_SIZE];
    console_release(d);
    return (long)n;
}

static void emit(struct out *o, char c)
{
    if (o->buf) {
        if (o->pos + 1 < o->n)
            o->buf[o->pos] = c;
    } else {
        uart_putc(c);
        log_append(&c, 1);
    }
    o->pos++;
}

static void emit_num(struct out *o, uint64_t v, int base, int neg, int width,
                     int zero, int left, int upper)
{
    char tmp[24];
    const char *dig = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    int n = 0;
    do {
        tmp[n++] = dig[v % (unsigned)base];
        v /= (unsigned)base;
    } while (v);
    int len = n + neg;
    if (!left && !zero)
        for (; width > len; width--) emit(o, ' ');
    if (neg) emit(o, '-');
    if (!left && zero)
        for (; width > len; width--) emit(o, '0');
    while (n) emit(o, tmp[--n]);
    if (left)
        for (; width > len; width--) emit(o, ' ');
}

static int format(struct out *o, const char *f, va_list ap)
{
    for (; *f; f++) {
        if (*f != '%') { emit(o, *f); continue; }
        f++;
        int left = 0, zero = 0, width = 0, lng = 0;
        for (;; f++) {
            if (*f == '-') left = 1;
            else if (*f == '0') zero = 1;
            else break;
        }
        while (*f >= '0' && *f <= '9') width = width * 10 + (*f++ - '0');
        while (*f == 'l') { lng++; f++; }
        if (*f == 'z') { lng = 1; f++; }
        switch (*f) {
        case 'd': case 'i': {
            int64_t v = lng >= 2 ? va_arg(ap, int64_t) : lng ? va_arg(ap, long) : va_arg(ap, int);
            emit_num(o, v < 0 ? (uint64_t)-v : (uint64_t)v, 10, v < 0, width, zero, left, 0);
            break;
        }
        case 'u': case 'x': case 'X': case 'o': {
            uint64_t v = lng >= 2 ? va_arg(ap, uint64_t) : lng ? va_arg(ap, unsigned long) : va_arg(ap, unsigned);
            emit_num(o, v, *f == 'u' ? 10 : *f == 'o' ? 8 : 16, 0, width, zero, left, *f == 'X');
            break;
        }
        case 'p':
            emit(o, '0'); emit(o, 'x');
            emit_num(o, (uint64_t)va_arg(ap, void *), 16, 0, width, zero, left, 0);
            break;
        case 's': {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            int len = (int)strlen(s);
            if (!left) for (; width > len; width--) emit(o, ' ');
            while (*s) emit(o, *s++);
            if (left) for (; width > len; width--) emit(o, ' ');
            break;
        }
        case 'c': emit(o, (char)va_arg(ap, int)); break;
        case '%': emit(o, '%'); break;
        case 0: return (int)o->pos;
        default: emit(o, '%'); emit(o, *f); break;
        }
    }
    return (int)o->pos;
}

int kvprintf(const char *fmt, va_list ap)
{
    struct out o = { 0, 0, 0 };
    uint64_t d = console_acquire();
    int r = format(&o, fmt, ap);
    console_release(d);
    return r;
}

int kprintf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = kvprintf(fmt, ap);
    va_end(ap);
    return r;
}

int kvsnprintf(char *buf, size_t n, const char *fmt, va_list ap)
{
    struct out o = { buf, n, 0 };
    int r = format(&o, fmt, ap);
    if (n)
        buf[o.pos < n ? o.pos : n - 1] = 0;
    return r;
}

int ksnprintf(char *buf, size_t n, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = kvsnprintf(buf, n, fmt, ap);
    va_end(ap);
    return r;
}
