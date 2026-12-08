/*
 * Floating point for cJSON, which keeps every JSON number as a double: strtod,
 * and the two conversions it formats and reads numbers with, "%1.15g" (or
 * "%1.17g") and "%lg". The C library has no floating point (it is built
 * without FP registers), so cJSON.c is compiled with sprintf and sscanf
 * renamed to the two functions here (see webrtc.mk).
 *
 * These are not correctly rounded in the last digit the way glibc's are;
 * whole numbers up to 2^53 and short decimals come out exact, which is what
 * signaling messages hold.
 */
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

double strtod(const char *s, char **end)
{
    const char *p = s;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
        p++;
    int neg = 0;
    if (*p == '-' || *p == '+')
        neg = *p++ == '-';
    uint64_t mant = 0;
    int exp10 = 0, digits = 0, any = 0;
    for (; *p >= '0' && *p <= '9'; p++, any = 1) {
        if (digits < 19) {
            mant = mant * 10 + (uint64_t)(*p - '0');
            if (mant)
                digits++;
        } else {
            exp10++;
        }
    }
    if (*p == '.') {
        p++;
        for (; *p >= '0' && *p <= '9'; p++, any = 1) {
            if (digits < 19) {
                mant = mant * 10 + (uint64_t)(*p - '0');
                if (mant)
                    digits++;
                exp10--;
            }
        }
    }
    if (!any) {
        if (end)
            *end = (char *)s;
        return 0;
    }
    if (*p == 'e' || *p == 'E') {
        const char *q = p + 1;
        int eneg = 0, e = 0;
        if (*q == '-' || *q == '+')
            eneg = *q++ == '-';
        if (*q >= '0' && *q <= '9') {
            while (*q >= '0' && *q <= '9') {
                if (e < 10000)
                    e = e * 10 + (*q - '0');
                q++;
            }
            exp10 += eneg ? -e : e;
            p = q;
        }
    }
    if (end)
        *end = (char *)p;
    double v = (double)mant;
    /* exact powers of ten up to 1e22, then repeated steps */
    static const double pow10[] = { 1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10,
                                    1e11, 1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19,
                                    1e20, 1e21, 1e22 };
    while (exp10 > 0 && v != 0 && !isinf(v)) {
        int n = exp10 > 22 ? 22 : exp10;
        v *= pow10[n];
        exp10 -= n;
    }
    while (exp10 < 0 && v != 0) {
        int n = -exp10 > 22 ? 22 : -exp10;
        v /= pow10[n];
        exp10 += n;
    }
    return neg ? -v : v;
}

/* %.<prec>g of d into buf (at least 32 bytes) */
static int format_g(char *buf, double d, int prec)
{
    char *o = buf;
    if (isnan(d))
        return sprintf(buf, "nan");
    if (d < 0) {
        *o++ = '-';
        d = -d;
    }
    if (isinf(d))
        return (int)(o - buf) + sprintf(o, "inf");
    if (d == 0) {
        *o++ = '0';
        *o = 0;
        return (int)(o - buf);
    }
    if (d < 1e15 && d == floor(d))              /* whole numbers: exact */
        return (int)(o - buf) + sprintf(o, "%llu", (unsigned long long)d);

    /* scale to [1, 10) and take prec digits, rounding the last */
    int e = 0;
    while (d >= 10) { d /= 10; e++; }
    while (d < 1) { d *= 10; e--; }
    char dig[24];
    for (int i = 0; i < prec; i++) {
        int k = (int)d;
        dig[i] = (char)('0' + k);
        d = (d - k) * 10;
    }
    if (d >= 5) {                               /* round up, carrying */
        int i = prec - 1;
        while (i >= 0 && dig[i] == '9')
            dig[i--] = '0';
        if (i >= 0) {
            dig[i]++;
        } else {
            memmove(dig + 1, dig, (size_t)prec - 1);
            dig[0] = '1';
            e++;
        }
    }
    int n = prec;
    while (n > 1 && dig[n - 1] == '0')          /* %g drops trailing zeros */
        n--;
    if (e < -4 || e >= prec) {                  /* d.ddde+XX */
        *o++ = dig[0];
        if (n > 1) {
            *o++ = '.';
            memcpy(o, dig + 1, (size_t)n - 1);
            o += n - 1;
        }
        o += sprintf(o, "e%c%02d", e < 0 ? '-' : '+', e < 0 ? -e : e);
    } else if (e < 0) {                         /* 0.000ddd */
        *o++ = '0';
        *o++ = '.';
        for (int i = -1; i > e; i--)
            *o++ = '0';
        memcpy(o, dig, (size_t)n);
        o += n;
    } else {                                    /* ddd.ddd */
        for (int i = 0; i < n || i <= e; i++) {
            if (i == e + 1)
                *o++ = '.';
            *o++ = i < n ? dig[i] : '0';
        }
    }
    *o = 0;
    return (int)(o - buf);
}

int cjson_sprintf(char *buf, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r;
    if (!strcmp(fmt, "%1.15g") || !strcmp(fmt, "%1.17g"))
        r = format_g(buf, va_arg(ap, double), fmt[3] == '5' ? 15 : 17);
    else
        r = vsprintf(buf, fmt, ap);
    va_end(ap);
    return r;
}

int cjson_sscanf(const char *s, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r;
    if (!strcmp(fmt, "%lg")) {
        char *end;
        double v = strtod(s, &end);
        r = end == s ? 0 : 1;
        if (r)
            *va_arg(ap, double *) = v;
    } else {
        r = vsscanf(s, fmt, ap);
    }
    va_end(ap);
    return r;
}
