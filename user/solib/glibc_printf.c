/* glibc on NSK: the printf family. See glibc.h.
 *
 * The libraries' format strings are glibc's. NSK's printf knows most of
 * that but not the '#' flag, the sizes j and t, %n and %m, and printf and
 * fprintf there cut a line at 255 characters. So a format is taken apart
 * here: every conversion gets its argument fetched by its type and is
 * formatted alone by NSK's snprintf (which does the digits, also of
 * floating point), and the text goes out in one piece of any length.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include "glibc.h"

char *g_strerror(int e);

struct sink {
    char  *buf;
    size_t size, pos;
};

static void put(struct sink *o, const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++, o->pos++)
        if (o->pos + 1 < o->size)
            o->buf[o->pos] = s[i];
}

static void fill(struct sink *o, char c, long n)
{
    for (; n > 0; n--)
        put(o, &c, 1);
}

/* text with a width: spaces to the left of it, or to the right */
static void put_padded(struct sink *o, const char *s, size_t n, int width, int left)
{
    if (!left)
        fill(o, ' ', width - (long)n);
    put(o, s, n);
    if (left)
        fill(o, ' ', width - (long)n);
}

int g_vsnprintf(char *buf, size_t size, const char *f, va_list ap)
{
    struct sink o = { buf, size, 0 };

    while (*f) {
        if (*f != '%') {
            size_t n = strcspn(f, "%");
            put(&o, f, n);
            f += n;
            continue;
        }
        f++;
        int left = 0, zero = 0, plus = 0, space = 0, alt = 0, width = 0, prec = -1, lng = 0;
        for (;; f++) {
            if (*f == '-') left = 1;
            else if (*f == '0') zero = 1;
            else if (*f == '+') plus = 1;
            else if (*f == ' ') space = 1;
            else if (*f == '#') alt = 1;
            else if (*f != '\'') break;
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
        for (;; f++) {
            if (*f == 'l') lng++;
            else if (*f == 'z' || *f == 'j' || *f == 't' || *f == 'q') lng = 2;
            else if (*f == 'L') lng = 3;
            else if (*f != 'h') break;
        }

        char spec[24], tmp[512];
        int n = 0, s = 0;
        spec[s++] = '%';
        if (left) spec[s++] = '-';
        if (zero) spec[s++] = '0';
        if (plus) spec[s++] = '+';
        if (space) spec[s++] = ' ';
        spec[s++] = '*';
        spec[s++] = '.';
        spec[s++] = '*';
        if (prec < 0)
            s -= 2;                             /* no precision given */

        switch (*f) {
        case 'd': case 'i': {
            long long v = lng >= 2 ? va_arg(ap, long long) : lng ? va_arg(ap, long) : va_arg(ap, int);
            spec[s++] = 'l'; spec[s++] = 'l'; spec[s++] = 'd'; spec[s] = 0;
            /* NSK's printf has no '+' for integers */
            const char *sign = v >= 0 && plus ? "+" : v >= 0 && space ? " " : "";
            if (*sign) {
                n = prec < 0 ? snprintf(tmp, sizeof(tmp), "%s%lld", sign, v)
                             : snprintf(tmp, sizeof(tmp), "%s%.*lld", sign, prec, v);
                put_padded(&o, tmp, (size_t)n < sizeof(tmp) ? (size_t)n : sizeof(tmp) - 1, width, left);
                break;
            }
            n = prec < 0 ? snprintf(tmp, sizeof(tmp), spec, width, v) : snprintf(tmp, sizeof(tmp), spec, width, prec, v);
            put(&o, tmp, (size_t)n < sizeof(tmp) ? (size_t)n : sizeof(tmp) - 1);
            break;
        }
        case 'u': case 'x': case 'X': case 'o': {
            unsigned long long v = lng >= 2 ? va_arg(ap, unsigned long long)
                                 : lng ? va_arg(ap, unsigned long) : va_arg(ap, unsigned);
            if (alt && v && *f != 'u') {        /* '#': 0x, 0X or 0 in front, but for zero */
                char digits[40], dspec[8] = { '%', '.', '*', 'l', 'l', *f, 0 };
                int nd = snprintf(digits, sizeof(digits), dspec, prec < 0 ? 1 : prec, v);
                int np = *f == 'o' ? 1 : 2;
                if (!left && !zero)
                    fill(&o, ' ', width - nd - np);
                put(&o, *f == 'X' ? "0X" : "0x", (size_t)np);
                if (!left && zero)
                    fill(&o, '0', width - nd - np);
                put(&o, digits, (size_t)nd);
                if (left)
                    fill(&o, ' ', width - nd - np);
                break;
            }
            spec[s++] = 'l'; spec[s++] = 'l'; spec[s++] = *f; spec[s] = 0;
            n = prec < 0 ? snprintf(tmp, sizeof(tmp), spec, width, v) : snprintf(tmp, sizeof(tmp), spec, width, prec, v);
            put(&o, tmp, (size_t)n < sizeof(tmp) ? (size_t)n : sizeof(tmp) - 1);
            break;
        }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A':
            if (lng == 3) {
                long double v = va_arg(ap, long double);
                spec[s++] = 'L'; spec[s++] = *f; spec[s] = 0;
                n = prec < 0 ? snprintf(tmp, sizeof(tmp), spec, width, v) : snprintf(tmp, sizeof(tmp), spec, width, prec, v);
            } else {
                double v = va_arg(ap, double);
                spec[s++] = *f; spec[s] = 0;
                n = prec < 0 ? snprintf(tmp, sizeof(tmp), spec, width, v) : snprintf(tmp, sizeof(tmp), spec, width, prec, v);
            }
            put(&o, tmp, (size_t)n < sizeof(tmp) ? (size_t)n : sizeof(tmp) - 1);
            break;
        case 'p': {
            void *v = va_arg(ap, void *);
            n = v ? snprintf(tmp, sizeof(tmp), "0x%lx", (unsigned long)v) : snprintf(tmp, sizeof(tmp), "(nil)");
            put_padded(&o, tmp, (size_t)n, width, left);
            break;
        }
        case 's': {
            const char *v = va_arg(ap, const char *);
            if (lng)
                v = "(a wide string)";          /* %ls: not converted */
            if (!v)
                v = "(null)";
            size_t len = 0;
            while (v[len] && (prec < 0 || len < (size_t)prec))
                len++;
            put_padded(&o, v, len, width, left);
            break;
        }
        case 'c': {
            char c = (char)va_arg(ap, int);
            put_padded(&o, &c, 1, width, left);
            break;
        }
        case 'm': {                             /* glibc: the text of errno */
            const char *v = g_strerror(errno);
            put_padded(&o, v, strlen(v), width, left);
            break;
        }
        case 'n':
            if (lng >= 1) *va_arg(ap, long *) = (long)o.pos;
            else *va_arg(ap, int *) = (int)o.pos;
            break;
        case '%':
            put(&o, "%", 1);
            break;
        case 0:
            f--;                                /* a stray '%' at the end */
            break;
        default:
            put(&o, "%", 1);
            put(&o, f, 1);
            break;
        }
        f++;
    }
    if (size)
        buf[o.pos < size ? o.pos : size - 1] = 0;
    return (int)o.pos;
}

int g_vsprintf(char *buf, const char *fmt, va_list ap)
{
    return g_vsnprintf(buf, (size_t)1 << 30, fmt, ap);
}

int g_snprintf(char *buf, size_t size, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = g_vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}

int g_sprintf(char *buf, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = g_vsnprintf(buf, (size_t)1 << 30, fmt, ap);
    va_end(ap);
    return n;
}

/* To a stream: formatted whole, then written at once. */
int g_vfprintf(FILE *f, const char *fmt, va_list ap)
{
    char small[256], *text = small;
    va_list again;
    va_copy(again, ap);
    int n = g_vsnprintf(small, sizeof(small), fmt, ap);
    if (n >= (int)sizeof(small)) {
        if (!(text = malloc((size_t)n + 1))) {
            text = small;
            n = sizeof(small) - 1;
        } else {
            g_vsnprintf(text, (size_t)n + 1, fmt, again);
        }
    }
    va_end(again);
    size_t done = n > 0 ? fwrite(text, 1, (size_t)n, f) : 0;
    if (text != small)
        free(text);
    return done == (size_t)n ? n : -1;
}

int g_fprintf(FILE *f, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = g_vfprintf(f, fmt, ap);
    va_end(ap);
    return n;
}

int g_printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = g_vfprintf(stdout, fmt, ap);
    va_end(ap);
    return n;
}
