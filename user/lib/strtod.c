/*
 * strtod(), strtof(), strtold(), atof(): text to floating point.
 *
 * Only in the library built for programs that use floating point (cxx.mk:
 * the "fp" build of user/lib); with -mgeneral-regs-only this file is empty,
 * as such code cannot return a double.
 *
 * The result is correctly rounded (to nearest, ties to even) for float and
 * double whatever the input, and for long double (IEEE quad on aarch64) as
 * long as the text has at most MAXDIG significant digits. It is worked out
 * with integers only: the decimal number is an exact fraction N / M of two
 * big integers, whose quotient gives the mantissa and whose remainder says
 * which way to round. No floating-point arithmetic is done, so there is
 * nothing here for a soft-float library to do for long double.
 *
 * Accepted: white space, a sign, then decimal digits with an optional point
 * and exponent (1.5e-3), or hexadecimal (0x1.8p3), or "inf", "infinity",
 * "nan", "nan(...)", in either case. Overflow gives infinity and ERANGE;
 * underflow gives zero or a subnormal number and ERANGE.
 */
#ifdef __ARM_FP
#include <stdlib.h>
#include <stdint.h>
#include <strings.h>
#include <ctype.h>
#include <errno.h>

typedef unsigned __int128 u128;

struct fmt {
    int p;                  /* mantissa bits, with the leading 1 */
    int emin, emax;         /* exponents of the smallest and largest normal numbers */
};
static const struct fmt fmt_float  = { 24, -126, 127 };
static const struct fmt fmt_double = { 53, -1022, 1023 };
static const struct fmt fmt_quad   = { 113, -16382, 16383 };

/* ---- big integers: 32-bit words, lowest first; n words in use, the top one not 0 --- */

#define MAXDIG  800         /* decimal digits kept; a double's rounding can depend on 767 */
#define DEC_MAX 5000        /* 10^DEC_MAX overflows every format, 10^-DEC_MAX - MAXDIG underflows */
#define WORDS   644         /* room for 10^(DEC_MAX + MAXDIG) and 116 bits of quotient */

struct big {
    int n;
    uint32_t w[WORDS];
};

static void big_mul_add(struct big *b, uint32_t mul, uint32_t add)
{
    uint64_t carry = add;
    for (int i = 0; i < b->n; i++) {
        uint64_t t = (uint64_t)b->w[i] * mul + carry;
        b->w[i] = (uint32_t)t;
        carry = t >> 32;
    }
    if (carry && b->n < WORDS)
        b->w[b->n++] = (uint32_t)carry;
}

static void big_mul_pow10(struct big *b, int k)
{
    static const uint32_t p10[] = { 1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000 };
    for (; k >= 9; k -= 9)
        big_mul_add(b, 1000000000u, 0);
    if (k)
        big_mul_add(b, p10[k], 0);
}

static int big_bits(const struct big *b)
{
    return b->n ? 32 * (b->n - 1) + 32 - __builtin_clz(b->w[b->n - 1]) : 0;
}

static void big_shl(struct big *b, int s)
{
    int ws = s / 32, bs = s % 32;
    int n = b->n + ws + 1;
    if (!b->n)
        return;
    if (n > WORDS)
        n = WORDS;
    for (int i = n - 1; i >= 0; i--) {
        int j = i - ws;
        uint32_t hi = j >= 0 && j < b->n ? b->w[j] : 0;
        uint32_t lo = j >= 1 && j - 1 < b->n ? b->w[j - 1] : 0;
        b->w[i] = bs ? (hi << bs) | (lo >> (32 - bs)) : hi;
    }
    b->n = n;
    while (b->n && !b->w[b->n - 1])
        b->n--;
}

static void big_shr1(struct big *b)
{
    for (int i = 0; i < b->n; i++)
        b->w[i] = (b->w[i] >> 1) | (i + 1 < b->n ? b->w[i + 1] << 31 : 0);
    if (b->n && !b->w[b->n - 1])
        b->n--;
}

static int big_cmp(const struct big *a, const struct big *b)
{
    if (a->n != b->n)
        return a->n < b->n ? -1 : 1;
    for (int i = a->n - 1; i >= 0; i--)
        if (a->w[i] != b->w[i])
            return a->w[i] < b->w[i] ? -1 : 1;
    return 0;
}

static void big_sub(struct big *a, const struct big *b)     /* a -= b, for a >= b */
{
    uint64_t borrow = 0;
    for (int i = 0; i < a->n; i++) {
        uint64_t t = (uint64_t)a->w[i] - (i < b->n ? b->w[i] : 0) - borrow;
        a->w[i] = (uint32_t)t;
        borrow = (t >> 32) & 1;
    }
    while (a->n && !a->w[a->n - 1])
        a->n--;
}

/* n / m, for a quotient below 2^qbits; the remainder is left in n. */
static u128 big_div(struct big *n, struct big *m, int qbits)
{
    u128 q = 0;
    big_shl(m, qbits - 1);
    for (int i = 0; i < qbits; i++) {
        q <<= 1;
        if (big_cmp(n, m) >= 0) {
            big_sub(n, m);
            q |= 1;
        }
        big_shr1(m);
    }
    return q;
}

/* ---- rounding and packing --------------------------------------------------------- */

static int bits128(u128 v)
{
    uint64_t hi = (uint64_t)(v >> 64), lo = (uint64_t)v;
    return hi ? 128 - __builtin_clzll(hi) : lo ? 64 - __builtin_clzll(lo) : 0;
}

static u128 infinity(const struct fmt *f)
{
    return (u128)(f->emax - f->emin + 2) << (f->p - 1);
}

/* The format's bits (without the sign) for q * 2^x, q not 0; `sticky` says
 * the true value is a little more than that. */
static u128 pack(const struct fmt *f, u128 q, int x, int sticky)
{
    int nb = bits128(q);
    int e2 = nb - 1 + x;                        /* the value is in [2^e2, 2^(e2+1)) */
    if (e2 > f->emax) {
        errno = ERANGE;
        return infinity(f);
    }
    int keep = e2 >= f->emin ? f->p : f->p - (f->emin - e2);    /* fewer for a subnormal */
    if (keep < 0) {
        errno = ERANGE;
        return 0;
    }
    int drop = nb - keep;
    u128 mant;
    if (drop <= 0) {
        mant = q << -drop;
    } else {
        u128 half = (u128)1 << (drop - 1);
        u128 rem = q & ((half << 1) - 1);
        mant = drop < 128 ? q >> drop : 0;
        sticky |= rem != 0;
        if (rem > half || (rem == half && (sticky > 1 || (mant & 1))))
            mant++;                             /* may carry into the exponent: that is right */
    }
    u128 bits = mant + (e2 >= f->emin ? (u128)(e2 - f->emin) << (f->p - 1) : 0);
    if (bits >= infinity(f)) {
        errno = ERANGE;
        return infinity(f);
    }
    if (!(bits >> (f->p - 1)) && (sticky || !bits))
        errno = ERANGE;                         /* zero, or a subnormal that is not exact */
    return bits;
}

/* ---- the scanner ------------------------------------------------------------------ */

static int exponent(const char **pp, int letter)
{
    const char *p = *pp;
    int neg = 0, e = 0;
    if ((*p | 32) != letter)
        return 0;
    p++;
    if (*p == '+' || *p == '-')
        neg = *p++ == '-';
    if (!isdigit((unsigned char)*p))
        return 0;                               /* "1e" and "1e+": the e is not part of the number */
    for (; isdigit((unsigned char)*p); p++)
        if (e < 1000000)
            e = e * 10 + (*p - '0');
    *pp = p;
    return neg ? -e : e;
}

static u128 scan_hex(const char **pp, const struct fmt *f)
{
    const char *p = *pp;
    u128 q = 0;
    int x = 0, sticky = 0, frac = 0;
    for (;; p++) {
        if (*p == '.' && !frac) {
            frac = 1;
            continue;
        }
        if (!isxdigit((unsigned char)*p))
            break;
        unsigned d = isdigit((unsigned char)*p) ? (unsigned)(*p - '0') : (unsigned)((*p | 32) - 'a' + 10);
        if (frac)
            x -= 4;
        if (!(q >> 120)) {
            q = (q << 4) | d;
        } else {                                /* more digits than any format holds */
            sticky |= d != 0;
            x += 4;
        }
    }
    x += exponent(&p, 'p');
    *pp = p;
    return q ? pack(f, q, x, sticky ? 2 : 0) : 0;
}

static u128 scan_dec(const char **pp, const struct fmt *f)
{
    const char *p = *pp;
    struct big n, m;                            /* words above .n are never read */
    int nd = 0, e10 = 0, sticky = 0, frac = 0;
    uint32_t chunk = 0, chunk_mul = 1;          /* digits go in nine at a time */
    n.n = 0;

    for (;; p++) {
        if (*p == '.' && !frac) {
            frac = 1;
            continue;
        }
        if (!isdigit((unsigned char)*p))
            break;
        unsigned d = (unsigned)(*p - '0');
        if (frac)
            e10--;
        if (!d && !nd)
            continue;                           /* leading zeros */
        if (nd < MAXDIG) {
            chunk = chunk * 10 + d;
            chunk_mul *= 10;
            nd++;
            if (chunk_mul == 1000000000u) {
                big_mul_add(&n, chunk_mul, chunk);
                chunk = 0;
                chunk_mul = 1;
            }
        } else {                                /* too many: only "not zero" matters */
            sticky |= d != 0;
            e10++;
        }
    }
    if (chunk_mul > 1)
        big_mul_add(&n, chunk_mul, chunk);
    e10 += exponent(&p, 'e');
    *pp = p;
    if (!nd)
        return 0;
    if (nd + e10 > DEC_MAX) {
        errno = ERANGE;
        return infinity(f);
    }
    if (nd + e10 < -DEC_MAX) {
        errno = ERANGE;
        return 0;
    }
    if (sticky) {                               /* one more digit stands for all that were dropped */
        big_mul_add(&n, 10, 1);
        e10--;
    }

    m.w[0] = 1;
    m.n = 1;
    if (e10 >= 0)
        big_mul_pow10(&n, e10);
    else
        big_mul_pow10(&m, -e10);
    /* n / m is between 2^(d-1) and 2^(d+1): scale it to p + 2 or p + 3 bits */
    int s = f->p + 2 - (big_bits(&n) - big_bits(&m));
    if (s >= 0)
        big_shl(&n, s);
    else
        big_shl(&m, -s);
    u128 q = big_div(&n, &m, f->p + 3);
    return pack(f, q, -s, n.n ? 2 : 0);
}

/* The bits of the number at s, without the sign, which goes to *neg. */
static u128 scan(const char *s, char **end, const struct fmt *f, int *neg)
{
    const char *p = s;
    u128 bits = 0;
    *neg = 0;
    while (isspace((unsigned char)*p))
        p++;
    if (*p == '+' || *p == '-')
        *neg = *p++ == '-';

    if (!strncasecmp(p, "inf", 3)) {
        p += !strncasecmp(p, "infinity", 8) ? 8 : 3;
        bits = infinity(f);
    } else if (!strncasecmp(p, "nan", 3)) {
        p += 3;
        if (*p == '(') {
            const char *q = p + 1;
            while (isalnum((unsigned char)*q) || *q == '_')
                q++;
            if (*q == ')')
                p = q + 1;
        }
        bits = infinity(f) | (u128)1 << (f->p - 2);     /* a quiet NaN */
    } else if (p[0] == '0' && (p[1] | 32) == 'x' &&
               (isxdigit((unsigned char)p[2]) || (p[2] == '.' && isxdigit((unsigned char)p[3])))) {
        p += 2;
        bits = scan_hex(&p, f);
    } else if (isdigit((unsigned char)*p) || (*p == '.' && isdigit((unsigned char)p[1]))) {
        bits = scan_dec(&p, f);
    } else {
        p = s;                                  /* no number here */
        *neg = 0;
    }
    if (end)
        *end = (char *)p;
    return bits;
}

float strtof(const char *s, char **end)
{
    int neg;
    union { float f; uint32_t i; } u;
    u.i = (uint32_t)scan(s, end, &fmt_float, &neg) | (uint32_t)neg << 31;
    return u.f;
}

double strtod(const char *s, char **end)
{
    int neg;
    union { double f; uint64_t i; } u;
    u.i = (uint64_t)scan(s, end, &fmt_double, &neg) | (uint64_t)neg << 63;
    return u.f;
}

long double strtold(const char *s, char **end)
{
    int neg;
    union { long double f; u128 i; } u;
    u.i = scan(s, end, &fmt_quad, &neg) | (u128)neg << 127;
    return u.f;
}

double atof(const char *s)
{
    return strtod(s, 0);
}
#endif
