/*
 * sscanf and vsscanf: the integer, string and character conversions.
 *
 *   %d %i %u %x %X %o   with the length modifiers hh h l ll j z t
 *   %s %c %[...] %[^...] %n %%
 *   a field width, and * to read without storing
 *
 * No floating point (%e %f %g %a): the C library is built without FP
 * registers. A program built with them can bring its own.
 */
#include <ctype.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { LEN_HH, LEN_H, LEN_INT, LEN_L, LEN_LL };

static void store(void *p, int len, unsigned long long v)
{
    switch (len) {
    case LEN_HH: *(unsigned char *)p = (unsigned char)v; break;
    case LEN_H:  *(unsigned short *)p = (unsigned short)v; break;
    case LEN_INT: *(unsigned *)p = (unsigned)v; break;
    case LEN_L:  *(unsigned long *)p = (unsigned long)v; break;
    default:     *(unsigned long long *)p = v; break;
    }
}

static int digit_value(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'Z')
        return c - 'A' + 10;
    return 99;
}

/* The ']' that ends the scanset starting at f (just after the '[') */
static const char *scanset_end(const char *f)
{
    if (*f == '^')
        f++;
    if (*f == ']')
        f++;
    while (*f && *f != ']')
        f++;
    return f;
}

/* Does c belong to the scanset [set, end)? */
static int in_scanset(const char *set, const char *end, int c)
{
    int neg = 0, found = 0;
    if (*set == '^') {
        neg = 1;
        set++;
    }
    for (const char *p = set; p < end; p++) {
        if (p + 2 < end && p[1] == '-') {          /* a-z; a '-' at the end is itself */
            if (c >= (unsigned char)p[0] && c <= (unsigned char)p[2])
                found = 1;
            p += 2;
        } else if ((unsigned char)*p == c) {
            found = 1;
        }
    }
    return found != neg;
}

int vsscanf(const char *str, const char *fmt, va_list ap)
{
    const char *s = str;
    int assigned = 0, any = 0;

    while (*fmt) {
        if (isspace((unsigned char)*fmt)) {
            while (isspace((unsigned char)*s))
                s++;
            fmt++;
            continue;
        }
        if (*fmt != '%' || fmt[1] == '%') {
            if (*fmt == '%')
                fmt++;
            if (*s != *fmt)
                break;
            s++;
            fmt++;
            continue;
        }
        fmt++;                                  /* the conversion */
        int suppress = 0, width = 0, len = LEN_INT;
        if (*fmt == '*') {
            suppress = 1;
            fmt++;
        }
        while (*fmt >= '0' && *fmt <= '9')
            width = width * 10 + (*fmt++ - '0');
        for (;;) {
            if (*fmt == 'h') { len = len == LEN_H ? LEN_HH : LEN_H; fmt++; }
            else if (*fmt == 'l') { len = len == LEN_L ? LEN_LL : LEN_L; fmt++; }
            else if (*fmt == 'j' || *fmt == 'z' || *fmt == 't') { len = LEN_L; fmt++; }
            else break;
        }
        int conv = *fmt++;
        if (!conv)
            break;
        if (conv == 'n') {
            if (!suppress)
                store(va_arg(ap, void *), len, (unsigned long long)(s - str));
            continue;
        }
        if (conv != 'c' && conv != '[')
            while (isspace((unsigned char)*s))
                s++;
        if (!*s)
            return any ? assigned : EOF;
        if (!width)
            width = conv == 'c' ? 1 : -1;       /* -1: no limit */

        if (conv == 's' || conv == 'c' || conv == '[') {
            const char *set = fmt, *end = fmt;
            if (conv == '[') {
                end = scanset_end(fmt);
                if (!*end)
                    break;
                fmt = end + 1;
            }
            char *out = suppress ? 0 : va_arg(ap, char *);
            int n = 0;
            while (*s && width != 0) {
                int c = (unsigned char)*s;
                if (conv == 's' && isspace(c))
                    break;
                if (conv == '[' && !in_scanset(set, end, c))
                    break;
                if (out)
                    out[n] = (char)c;
                n++;
                s++;
                width--;
            }
            if (!n || (conv == 'c' && width > 0))
                break;
            if (out && conv != 'c')
                out[n] = 0;
            if (out)
                assigned++;
            any = 1;
            continue;
        }

        int base;
        switch (conv) {
        case 'd': case 'u': base = 10; break;
        case 'i': base = 0; break;
        case 'x': case 'X': case 'p': base = 16; break;
        case 'o': base = 8; break;
        default: return assigned;               /* not supported */
        }
        int neg = 0, digits = 0;
        if (width != 0 && (*s == '-' || *s == '+')) {
            neg = *s++ == '-';
            width--;
        }
        if (base == 0) {
            base = 10;
            if (*s == '0' && width != 0) {
                base = 8;
                if ((s[1] == 'x' || s[1] == 'X') && digit_value(s[2]) < 16 && width != 1) {
                    base = 16;
                    s += 2;
                    width -= 2;
                }
            }
        } else if (base == 16 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X') &&
                   digit_value(s[2]) < 16 && width != 1) {
            s += 2;
            width -= 2;
        }
        unsigned long long v = 0;
        while (*s && width != 0 && digit_value((unsigned char)*s) < base) {
            v = v * (unsigned)base + (unsigned)digit_value((unsigned char)*s);
            s++;
            width--;
            digits++;
        }
        if (!digits)
            break;
        if (neg)
            v = (unsigned long long)-(long long)v;
        if (!suppress) {
            store(va_arg(ap, void *), len, v);
            assigned++;
        }
        any = 1;
    }
    return assigned;
}

int sscanf(const char *str, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsscanf(str, fmt, ap);
    va_end(ap);
    return n;
}
