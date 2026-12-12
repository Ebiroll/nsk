/*
 * A small printf family.
 * Conversions: %d %i %u %x %X %o %p %s %c %%
 * Flags and sizes: '-', '0', width, '*', precision (digits for numbers),
 * h, hh, l, ll, z.
 * Floating point (%f %F %e %E %g %G %a %A, also with L for long double, and the
 * flags '+' and ' ' for them) only in the library built for programs that
 * use floating point (cxx.mk: the "fp" build): a printf compiled with
 * -mgeneral-regs-only cannot even receive a double. There the digits are
 * exact and correctly rounded.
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

#ifdef __ARM_FP
#include <stdint.h>

/* The number as mant * 2^e2, written out in full as decimal digits: nine to
 * a 32-bit "limb", the most significant first, in a..z, with the decimal
 * point in front of limb r. Multiplying by two (e2 > 0) grows it to the
 * left, halving (e2 < 0) to the right; a binary fraction always ends. */
struct dec {
    uint32_t *a, *r, *z;
};

static const uint32_t pow10[] = { 1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000, 1000000000 };

/* The digit worth 10^pos (pos < 0: after the point). */
static int dec_digit(const struct dec *d, long pos)
{
    const uint32_t *limb = pos >= 0 ? d->r - 1 - pos / 9 : d->r + (-pos - 1) / 9;
    if (limb < d->a || limb >= d->z)
        return 0;
    return (int)(*limb / pow10[pos >= 0 ? pos % 9 : 8 - (-pos - 1) % 9] % 10);
}

/* The position of the first digit that is not 0; 0 for zero. */
static long dec_top(const struct dec *d)
{
    for (const uint32_t *limb = d->a; limb < d->z; limb++)
        if (*limb) {
            int n = 0;
            while (n < 9 && *limb >= pow10[n])
                n++;
            return (limb < d->r ? 9 * (d->r - 1 - limb) : -9 * (limb - d->r + 1)) + n - 1;
        }
    return 0;
}

/* Round to `places` digits after the point (negative: before it), to nearest
 * and to even when it is a tie. There is a spare limb in front of a. */
static void dec_round(struct dec *d, long places)
{
    long idx = places >= 0 ? places / 9 : -((-places + 8) / 9);
    int kept = (int)(places - 9 * idx);                 /* digits of that limb that stay */
    uint32_t *limb = d->r + idx;
    if (limb >= d->z)
        return;                                         /* nothing beyond: exact */
    while (limb < d->a)
        *--d->a = 0;
    uint32_t unit = pow10[9 - kept], rest = *limb % unit, half = unit / 2;
    int more = 0, odd;
    for (const uint32_t *p = limb + 1; p < d->z; p++)
        more |= *p != 0;
    if (kept)
        odd = (*limb / unit) & 1;
    else
        odd = limb > d->a ? limb[-1] & 1 : 0;
    *limb -= rest;
    for (uint32_t *p = limb + 1; p < d->r; p++)
        *p = 0;
    d->z = limb + 1 > d->r ? limb + 1 : d->r;
    if (rest > half || (rest == half && (more || odd))) {
        if (kept) {
            *limb += unit;
        } else {                                        /* the whole limb went: carry into the one before */
            if (limb == d->a)
                *--d->a = 0;
            limb--;
            ++*limb;
        }
        while (*limb >= 1000000000u) {
            *limb -= 1000000000u;
            if (limb == d->a)
                *--d->a = 0;
            limb--;
            ++*limb;
        }
    }
}

static void emit_fp(struct out *o, unsigned __int128 mant, int e2, int neg, int special,
                    char conv, int width, int zero, int left, int prec, char sign_char)
{
    int upper = conv >= 'A' && conv <= 'Z';
    char style = (char)(conv | 32);
    char sign = neg ? '-' : sign_char;

    if (special) {                                      /* 1: infinity, 2: not a number */
        const char *text = special == 1 ? (upper ? "INF" : "inf") : (upper ? "NAN" : "nan");
        int len = 3 + (sign != 0);
        if (!left) pad(o, ' ', width - len);
        if (sign) emit(o, sign);
        for (int i = 0; i < 3; i++) emit(o, text[i]);
        if (left) pad(o, ' ', width - len);
        return;
    }

    if (style == 'a') {                                 /* hexadecimal: 0x1.8p+3 */
        const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
        int frac_bits = mant >> 64 ? 112 : 52, nd = frac_bits / 4;     /* quad or double */
        int ex = mant ? e2 + frac_bits : 0;
        if (prec >= 0 && prec < nd) {                   /* round to prec digits, ties to even */
            int drop = 4 * (nd - prec);
            unsigned __int128 half = (unsigned __int128)1 << (drop - 1), rest = mant & ((half << 1) - 1);
            mant >>= drop;
            if (rest > half || (rest == half && (mant & 1)))
                mant++;
            nd = prec;
        } else if (prec < 0) {
            while (nd && !(mant & 15)) {                /* as many as it takes */
                mant >>= 4;
                nd--;
            }
        }
        int extra = prec > nd ? prec - nd : 0, abs_ex = ex < 0 ? -ex : ex, exlen = 1;
        for (int v = abs_ex; v >= 10; v /= 10)
            exlen++;
        int len = (sign != 0) + 3 + (nd + extra ? 1 + nd + extra : 0) + 2 + exlen;
        if (!left && !zero) pad(o, ' ', width - len);
        if (sign) emit(o, sign);
        emit(o, '0'); emit(o, upper ? 'X' : 'x');
        if (!left && zero) pad(o, '0', width - len);
        emit(o, digits[(int)(mant >> (4 * nd)) & 15]);
        if (nd + extra) emit(o, '.');
        for (int i = nd - 1; i >= 0; i--) emit(o, digits[(int)(mant >> (4 * i)) & 15]);
        pad(o, '0', extra);
        emit(o, upper ? 'P' : 'p');
        emit(o, ex < 0 ? '-' : '+');
        char tmp[8];
        int n = 0;
        do { tmp[n++] = (char)('0' + abs_ex % 10); abs_ex /= 10; } while (abs_ex);
        while (n) emit(o, tmp[--n]);
        if (left) pad(o, ' ', width - len);
        return;
    }

    /* room: the mantissa's limbs, what e2 adds on either side, one to carry into */
    int before = (e2 > 0 ? (128 + e2) / 29 : 0) + 6, after = e2 < 0 ? -e2 / 9 + 2 : 1;
    uint32_t limbs[before + after];
    struct dec d;
    d.a = d.r = d.z = limbs + before;
    while (mant) {                                      /* the mantissa, an integer, in base 10^9 */
        uint64_t rem = 0;
        unsigned __int128 q = 0;
        for (int i = 96; i >= 0; i -= 32) {
            uint64_t cur = (rem << 32) | (uint32_t)(mant >> i);
            q = (q << 32) | (cur / 1000000000u);
            rem = cur % 1000000000u;
        }
        *--d.a = (uint32_t)rem;
        mant = q;
    }
    for (int sh; e2 > 0; e2 -= sh) {
        uint32_t carry = 0;
        sh = e2 < 29 ? e2 : 29;
        for (uint32_t *p = d.z - 1; p >= d.a; p--) {
            uint64_t x = ((uint64_t)*p << sh) + carry;
            *p = (uint32_t)(x % 1000000000u);
            carry = (uint32_t)(x / 1000000000u);
        }
        if (carry)
            *--d.a = carry;
    }
    for (int sh; e2 < 0; e2 += sh) {
        uint32_t carry = 0;
        sh = -e2 < 9 ? -e2 : 9;                         /* 10^9 can be halved nine times */
        for (uint32_t *p = d.a; p < d.z; p++) {
            uint32_t low = *p & ((1u << sh) - 1);
            *p = (*p >> sh) + carry;
            carry = (1000000000u >> sh) * low;
        }
        if (carry)
            *d.z++ = carry;
        while (d.a < d.r && !*d.a)
            d.a++;
    }

    if (prec < 0)
        prec = 6;
    long top = dec_top(&d);
    int strip = 0;
    if (style == 'g') {                                 /* prec significant digits, then the shorter form */
        if (!prec)
            prec = 1;
        dec_round(&d, prec - 1 - top);
        top = dec_top(&d);
        if (top < prec && top >= -4) {
            style = 'f';
            prec = (int)(prec - 1 - top);
        } else {
            style = 'e';
            prec--;
        }
        strip = 1;
    } else if (style == 'e') {
        dec_round(&d, prec - top);
        top = dec_top(&d);
    } else {
        dec_round(&d, prec);
        top = dec_top(&d);
    }

    long first = style == 'e' ? top : (top > 0 ? top : 0);     /* the first digit written */
    long last = style == 'e' ? top - prec : -(long)prec;
    if (strip)
        while (last < 0 && last < first && !dec_digit(&d, last))
            last++;                                     /* %g drops the zeros at the end */
    if (strip && style == 'e')
        while (last < first && !dec_digit(&d, last))
            last++;
    long point = style == 'e' ? top : 0;                /* the point comes after this digit */
    long ex = top < 0 ? -top : top;
    int exlen = style == 'e' ? (ex >= 1000 ? 6 : ex >= 100 ? 5 : 4) : 0;
    long len = (sign != 0) + (first - last + 1) + (last < point) + exlen;

    if (!left && !zero) pad(o, ' ', (int)(width - len));
    if (sign) emit(o, sign);
    if (!left && zero) pad(o, '0', (int)(width - len));
    for (long pos = first; pos >= last; pos--) {
        emit(o, (char)('0' + dec_digit(&d, pos)));
        if (pos == point && last < point)
            emit(o, '.');
    }
    if (style == 'e') {
        char tmp[8];
        int n = 0;
        emit(o, upper ? 'E' : 'e');
        emit(o, top < 0 ? '-' : '+');
        do {
            tmp[n++] = (char)('0' + ex % 10);
            ex /= 10;
        } while (ex || n < 2);
        while (n) emit(o, tmp[--n]);
    }
    if (left) pad(o, ' ', (int)(width - len));
}
#endif

int vsnprintf(char *buf, size_t n, const char *f, va_list ap)
{
    struct out o = { buf, n, 0 };

    for (; *f; f++) {
        if (*f != '%') { emit(&o, *f); continue; }
        f++;
        int left = 0, zero = 0, width = 0, prec = -1, lng = 0;
        char sign_char = 0;                         /* '+' or ' ': for floating point only */
        for (;; f++) {
            if (*f == '-') left = 1;
            else if (*f == '0') zero = 1;
            else if (*f == '+') sign_char = '+';
            else if (*f == ' ') { if (!sign_char) sign_char = ' '; }
            else break;
        }
        (void)sign_char;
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
        if (*f == 'L') { lng = 3; f++; }            /* long double */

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
#ifdef __ARM_FP
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
            unsigned __int128 mant;
            int e2, neg, special = 0;
            if (lng == 3) {                         /* IEEE quad: 112 bits of fraction */
                union { long double v; unsigned __int128 i; } u = { va_arg(ap, long double) };
                int ex = (int)(u.i >> 112) & 0x7fff;
                mant = u.i & (((unsigned __int128)1 << 112) - 1);
                neg = (int)(u.i >> 127);
                if (ex == 0x7fff) special = mant ? 2 : 1;
                if (ex) mant |= (unsigned __int128)1 << 112;
                e2 = (ex ? ex : 1) - 16495;
            } else {
                union { double v; uint64_t i; } u = { va_arg(ap, double) };
                int ex = (int)(u.i >> 52) & 0x7ff;
                mant = u.i & ((1ULL << 52) - 1);
                neg = (int)(u.i >> 63);
                if (ex == 0x7ff) special = mant ? 2 : 1;
                if (ex) mant |= 1ULL << 52;
                e2 = (ex ? ex : 1) - 1075;
            }
            emit_fp(&o, mant, e2, neg, special, *f, width, zero && !left, left, prec, sign_char);
            break;
        }
#endif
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
