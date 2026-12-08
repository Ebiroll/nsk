/*
 * A small printf family.
 * Conversions: %d %i %u %x %X %o %p %s %c %%
 * Flags and sizes: '-', '0', width, '*', precision (digits for numbers),
 * h, hh, l, ll, z.
 * No floating point (%f, %g) yet.
 *
 * printf formats into a buffer on the caller's stack and sends it with a
 * single write(), so lines from different threads do not interleave.
 * Output longer than PRINTF_MAX - 1 characters is cut.
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define PRINTF_MAX 256

struct out { char *buf; size_t n, pos; };

static void emit(struct out *o, char c)
{
    if (o->pos + 1 < o->n)
        o->buf[o->pos] = c;
    o->pos++;
}

static void pad(struct out *o, char c, int count)
{
    while (count-- > 0)
        emit(o, c);
}

/* prec >= 0: at least that many digits (and none for 0 with prec 0); the
   '0' flag is then ignored, as in C */
static void emit_num(struct out *o, unsigned long long v, unsigned base, int neg,
                     int width, int zero, int left, int upper, int prec)
{
    char tmp[24];
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    int n = 0;
    if (v || prec != 0) {
        do {
            tmp[n++] = digits[v % base];
            v /= base;
        } while (v);
    }
    int zeros = prec > n ? prec - n : 0;
    if (prec >= 0)
        zero = 0;
    int len = n + zeros + neg;
    if (!left && !zero) pad(o, ' ', width - len);
    if (neg) emit(o, '-');
    if (!left && zero) pad(o, '0', width - len);
    pad(o, '0', zeros);
    while (n) emit(o, tmp[--n]);
    if (left) pad(o, ' ', width - len);
}

int vsnprintf(char *buf, size_t n, const char *f, va_list ap)
{
    struct out o = { buf, n, 0 };

    for (; *f; f++) {
        if (*f != '%') { emit(&o, *f); continue; }
        f++;
        int left = 0, zero = 0, width = 0, prec = -1, lng = 0;
        for (;; f++) {
            if (*f == '-') left = 1;
            else if (*f == '0') zero = 1;
            else break;
        }
        if (*f == '*') {
            width = va_arg(ap, int);
            if (width < 0) { left = 1; width = -width; }
            f++;
        }
        while (*f >= '0' && *f <= '9') width = width * 10 + (*f++ - '0');
        if (*f == '.') {
            f++;
            prec = 0;
            if (*f == '*') { prec = va_arg(ap, int); f++; }
            while (*f >= '0' && *f <= '9') prec = prec * 10 + (*f++ - '0');
        }
        while (*f == 'h') f++;                      /* short and char arrive as int */
        while (*f == 'l') { lng++; f++; }
        if (*f == 'z') { lng = 1; f++; }

        switch (*f) {
        case 'd': case 'i': {
            long long v = lng >= 2 ? va_arg(ap, long long) : lng ? va_arg(ap, long) : va_arg(ap, int);
            emit_num(&o, v < 0 ? 0ULL - (unsigned long long)v : (unsigned long long)v, 10, v < 0,
                     width, zero, left, 0, prec);
            break;
        }
        case 'u': case 'x': case 'X': case 'o': {
            unsigned long long v = lng >= 2 ? va_arg(ap, unsigned long long)
                                 : lng ? va_arg(ap, unsigned long) : va_arg(ap, unsigned);
            emit_num(&o, v, *f == 'u' ? 10 : *f == 'o' ? 8 : 16, 0, width, zero, left, *f == 'X', prec);
            break;
        }
        case 'p':
            emit(&o, '0'); emit(&o, 'x');
            emit_num(&o, (unsigned long)va_arg(ap, void *), 16, 0, width - 2, zero, left, 0, -1);
            break;
        case 's': {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            int len = 0;
            while (s[len] && (prec < 0 || len < prec)) len++;
            if (!left) pad(&o, ' ', width - len);
            for (int i = 0; i < len; i++) emit(&o, s[i]);
            if (left) pad(&o, ' ', width - len);
            break;
        }
        case 'c': emit(&o, (char)va_arg(ap, int)); break;
        case '%': emit(&o, '%'); break;
        case 0:   f--; break;                       /* stray '%' at the end */
        default:  emit(&o, '%'); emit(&o, *f); break;
        }
    }
    if (n)
        buf[o.pos < n ? o.pos : n - 1] = 0;
    return (int)o.pos;
}

int snprintf(char *buf, size_t n, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(buf, n, fmt, ap);
    va_end(ap);
    return r;
}

int vprintf(const char *fmt, va_list ap)
{
    char buf[PRINTF_MAX];
    int len = vsnprintf(buf, sizeof(buf), fmt, ap);
    if (len > PRINTF_MAX - 1)
        len = PRINTF_MAX - 1;
    return (int)write(1, buf, (size_t)len);
}

int printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = vprintf(fmt, ap);
    va_end(ap);
    return r;
}

int puts(const char *s)
{
    return printf("%s\n", s);
}

int putchar(int c)
{
    char ch = (char)c;
    return write(1, &ch, 1) == 1 ? c : -1;
}
