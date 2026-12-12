/* glibc on NSK: locales and wide characters. See glibc.h.
 *
 * There is one locale, "C". libstdc++ takes glibc's locale object apart
 * (its ctype<char> copies the three table pointers out of it), so the
 * object here has glibc's layout and tables with glibc's meanings.
 * wchar_t is 32 bits on aarch64 Linux; a wide character is its code, and
 * only ASCII converts to and from bytes.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <pthread.h>
#include "glibc.h"

typedef uint32_t gwchar;
#define G_WEOF 0xffffffffu

/* glibc's bits in the __ctype_b table (little endian) */
#define C_UPPER  0x0100
#define C_LOWER  0x0200
#define C_ALPHA  0x0400
#define C_DIGIT  0x0800
#define C_XDIGIT 0x1000
#define C_SPACE  0x2000
#define C_PRINT  0x4000
#define C_GRAPH  0x8000
#define C_BLANK  0x0001
#define C_CNTRL  0x0002
#define C_PUNCT  0x0004
#define C_ALNUM  0x0008

struct g_locale {
    void               *locales[13];
    const uint16_t     *ctype_b;            /* each points at entry 128 of 384: indices -128 .. 255 */
    const int32_t      *ctype_tolower;
    const int32_t      *ctype_toupper;
    const char         *names[13];
};

static uint16_t tab_b[384];
static int32_t  tab_lower[384], tab_upper[384];
static uint64_t locale_data[64];            /* in case a category's data is looked at: zeros */
static struct g_locale c_locale;
static pthread_once_t locale_once = PTHREAD_ONCE_INIT;

static uint16_t classify(int c)
{
    uint16_t m = 0;
    if (c >= 'A' && c <= 'Z') m |= C_UPPER | C_ALPHA | C_ALNUM | C_PRINT | C_GRAPH;
    if (c >= 'a' && c <= 'z') m |= C_LOWER | C_ALPHA | C_ALNUM | C_PRINT | C_GRAPH;
    if (c >= '0' && c <= '9') m |= C_DIGIT | C_XDIGIT | C_ALNUM | C_PRINT | C_GRAPH;
    if ((c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f')) m |= C_XDIGIT;
    if (c == ' ') m |= C_SPACE | C_BLANK | C_PRINT;
    if (c == '\t') m |= C_SPACE | C_BLANK | C_CNTRL;
    if (c >= '\n' && c <= '\r') m |= C_SPACE | C_CNTRL;
    if (c >= 0 && c < 32 && !(m & C_CNTRL)) m |= C_CNTRL;
    if (c == 127) m |= C_CNTRL;
    if (c > 32 && c < 127 && !(m & C_ALNUM)) m |= C_PUNCT | C_PRINT | C_GRAPH;
    return m;
}

static void locale_init(void)
{
    for (int i = -128; i < 256; i++) {
        int c = i;
        tab_b[i + 128] = c >= 0 && c < 128 ? classify(c) : 0;
        tab_lower[i + 128] = c >= 'A' && c <= 'Z' ? c + 32 : c;
        tab_upper[i + 128] = c >= 'a' && c <= 'z' ? c - 32 : c;
    }
    for (int i = 0; i < 13; i++) {
        c_locale.locales[i] = locale_data;
        c_locale.names[i] = "C";
    }
    c_locale.ctype_b = tab_b + 128;
    c_locale.ctype_tolower = tab_lower + 128;
    c_locale.ctype_toupper = tab_upper + 128;
}

static struct g_locale *the_locale(void)
{
    pthread_once(&locale_once, locale_init);
    return &c_locale;
}

static int is_c(const char *name)
{
    return !name || !*name || !strcmp(name, "C") || !strcmp(name, "POSIX");
}

char *g_setlocale(int category, const char *name)
{
    (void)category;
    return is_c(name) ? "C" : 0;
}

void *g___newlocale(int mask, const char *name, void *base)
{
    (void)mask; (void)base;
    if (!is_c(name)) {
        glibc_trace("newlocale(\"%s\"): there is only \"C\"", name);
        g_fail(G_ENOENT);
        return 0;
    }
    return the_locale();
}

void *g___duplocale(void *loc) { (void)loc; return the_locale(); }
void  g___freelocale(void *loc) { (void)loc; }
void *g___uselocale(void *loc) { (void)loc; return the_locale(); }
size_t g___ctype_get_mb_cur_max(void) { return 1; }

struct g_lconv {
    char *decimal_point, *thousands_sep, *grouping, *int_curr_symbol, *currency_symbol;
    char *mon_decimal_point, *mon_thousands_sep, *mon_grouping, *positive_sign, *negative_sign;
    char int_frac_digits, frac_digits, p_cs_precedes, p_sep_by_space, n_cs_precedes, n_sep_by_space;
    char p_sign_posn, n_sign_posn, int_p_cs_precedes, int_p_sep_by_space, int_n_cs_precedes;
    char int_n_sep_by_space, int_p_sign_posn, int_n_sign_posn;
};

struct g_lconv *g_localeconv(void)
{
    static struct g_lconv lc = {
        ".", "", "", "", "", "", "", "", "", "",
        127, 127, 127, 127, 127, 127, 127, 127, 127, 127, 127, 127, 127, 127
    };
    return &lc;
}

char *g_nl_langinfo(int item)
{
    switch (item) {
    case 14:      return "ANSI_X3.4-1968";      /* CODESET */
    case 0x10000: return ".";                   /* RADIXCHAR */
    case 0x10001: return "";                    /* THOUSEP */
    }
    return "";
}

char *g___nl_langinfo_l(int item, void *loc) { (void)loc; return g_nl_langinfo(item); }

/* ---- strings in the locale ----------------------------------------------------------- */

int g___strcoll_l(const char *a, const char *b, void *loc) { (void)loc; return strcmp(a, b); }

size_t g___strxfrm_l(char *dst, const char *src, size_t n, void *loc)
{
    (void)loc;
    size_t len = strlen(src);
    if (n) {
        size_t copy = len < n ? len : n - 1;
        memcpy(dst, src, copy);
        dst[copy] = 0;
    }
    return len;
}

/* glibc's struct tm begins like NSK's and has tm_gmtoff and tm_zone after */
size_t g___strftime_l(char *s, size_t max, const char *fmt, const void *tm, void *loc)
{
    (void)loc;
    return strftime(s, max, fmt, (const struct tm *)tm);
}

double g___strtod_l(const char *s, char **end, void *loc) { (void)loc; return strtod(s, end); }
float g___strtof_l(const char *s, char **end, void *loc) { (void)loc; return strtof(s, end); }
long double g_strtold_l(const char *s, char **end, void *loc) { (void)loc; return strtold(s, end); }

/* frexpl() without a soft-float library: on the bits of an IEEE quad. */
long double g_frexpl(long double x, int *e)
{
    union { long double f; struct { uint64_t lo, hi; } i; } u = { x };
    int ee = (int)(u.i.hi >> 48) & 0x7fff;
    *e = 0;
    if (ee == 0x7fff || (!ee && !(u.i.hi << 16) && !u.i.lo))
        return x;                               /* infinity, NaN, zero */
    if (!ee) {                                  /* subnormal: bring the top bit up */
        int shift = 0;
        uint64_t hi = u.i.hi & 0xffffffffffffUL, lo = u.i.lo;
        while (!(hi & (1UL << 48))) {
            hi = hi << 1 | lo >> 63;
            lo <<= 1;
            shift++;
        }
        u.i.hi = (u.i.hi & (1UL << 63)) | (hi & 0xffffffffffffUL);
        u.i.lo = lo;
        ee = 1 - shift;
    }
    *e = ee - 0x3ffe;
    u.i.hi = (u.i.hi & 0x8000ffffffffffffUL) | (0x3ffeUL << 48);
    return u.f;
}

/* ---- wide characters ------------------------------------------------------------------ */

unsigned g_btowc(int c) { return c >= 0 && c < 128 ? (unsigned)c : G_WEOF; }
int g_wctob(unsigned wc) { return wc < 128 ? (int)wc : -1; }

size_t g_wcslen(const gwchar *s)
{
    size_t n = 0;
    while (s[n])
        n++;
    return n;
}

int g_wcscmp(const gwchar *a, const gwchar *b)
{
    while (*a && *a == *b)
        a++, b++;
    return *a < *b ? -1 : *a > *b;
}

gwchar *g_wmemchr(const gwchar *s, gwchar c, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (s[i] == c)
            return (gwchar *)s + i;
    return 0;
}

int g_wmemcmp(const gwchar *a, const gwchar *b, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (a[i] != b[i])
            return a[i] < b[i] ? -1 : 1;
    return 0;
}

gwchar *g_wmemcpy(gwchar *d, const gwchar *s, size_t n) { return memcpy(d, s, n * sizeof(gwchar)); }
gwchar *g_wmemmove(gwchar *d, const gwchar *s, size_t n) { return memmove(d, s, n * sizeof(gwchar)); }

gwchar *g_wmemset(gwchar *d, gwchar c, size_t n)
{
    for (size_t i = 0; i < n; i++)
        d[i] = c;
    return d;
}

int g___wcscoll_l(const gwchar *a, const gwchar *b, void *loc) { (void)loc; return g_wcscmp(a, b); }

size_t g___wcsxfrm_l(gwchar *dst, const gwchar *src, size_t n, void *loc)
{
    (void)loc;
    size_t len = g_wcslen(src);
    if (n) {
        size_t copy = len < n ? len : n - 1;
        memcpy(dst, src, copy * sizeof(gwchar));
        dst[copy] = 0;
    }
    return len;
}

size_t g___wcsftime_l(gwchar *s, size_t max, const gwchar *fmt, const void *tm, void *loc)
{
    (void)fmt; (void)tm; (void)loc;
    STUB("nothing is written");
    if (max)
        s[0] = 0;
    return 0;
}

/* A character class is its bit in the ctype table. */
unsigned long g___wctype_l(const char *name, void *loc)
{
    static const struct { const char *name; uint16_t mask; } classes[] = {
        { "alnum", C_ALNUM }, { "alpha", C_ALPHA }, { "blank", C_BLANK }, { "cntrl", C_CNTRL },
        { "digit", C_DIGIT }, { "graph", C_GRAPH }, { "lower", C_LOWER }, { "print", C_PRINT },
        { "punct", C_PUNCT }, { "space", C_SPACE }, { "upper", C_UPPER }, { "xdigit", C_XDIGIT },
    };
    (void)loc;
    for (size_t i = 0; i < sizeof(classes) / sizeof(classes[0]); i++)
        if (!strcmp(classes[i].name, name))
            return classes[i].mask;
    return 0;
}

int g___iswctype_l(unsigned wc, unsigned long type, void *loc)
{
    (void)loc;
    return wc < 128 && (the_locale()->ctype_b[wc] & type) != 0;
}

unsigned g___towlower_l(unsigned wc, void *loc) { (void)loc; return wc >= 'A' && wc <= 'Z' ? wc + 32 : wc; }
unsigned g___towupper_l(unsigned wc, void *loc) { (void)loc; return wc >= 'a' && wc <= 'z' ? wc - 32 : wc; }

size_t g_mbrtowc(gwchar *wc, const char *s, size_t n, void *state)
{
    (void)state;
    if (!s)
        return 0;
    if (!n)
        return (size_t)-2;
    if ((uint8_t)*s >= 128) {
        g_fail(G_EILSEQ);
        return (size_t)-1;
    }
    if (wc)
        *wc = (uint8_t)*s;
    return *s != 0;
}

size_t g_wcrtomb(char *s, gwchar wc, void *state)
{
    (void)state;
    if (!s)
        return 1;
    if (wc >= 128) {
        g_fail(G_EILSEQ);
        return (size_t)-1;
    }
    *s = (char)wc;
    return 1;
}

size_t g_mbsnrtowcs(gwchar *dst, const char **src, size_t nms, size_t len, void *state)
{
    const char *s = *src;
    size_t n = 0;
    (void)state;
    for (; nms && (!dst || n < len); s++, nms--, n++) {
        if ((uint8_t)*s >= 128) {
            if (dst)
                *src = s;
            g_fail(G_EILSEQ);
            return (size_t)-1;
        }
        if (dst)
            dst[n] = (uint8_t)*s;
        if (!*s) {
            if (dst)
                *src = 0;
            return n;
        }
    }
    if (dst)
        *src = s;
    return n;
}

size_t g_mbsrtowcs(gwchar *dst, const char **src, size_t len, void *state)
{
    return g_mbsnrtowcs(dst, src, (size_t)-1, len, state);
}

size_t g_wcsnrtombs(char *dst, const gwchar **src, size_t nwc, size_t len, void *state)
{
    const gwchar *s = *src;
    size_t n = 0;
    (void)state;
    for (; nwc && (!dst || n < len); s++, nwc--, n++) {
        if (*s >= 128) {
            if (dst)
                *src = s;
            g_fail(G_EILSEQ);
            return (size_t)-1;
        }
        if (dst)
            dst[n] = (char)*s;
        if (!*s) {
            if (dst)
                *src = 0;
            return n;
        }
    }
    if (dst)
        *src = s;
    return n;
}

/* wide streams over the same FILE: one byte per character */
unsigned g_getwc(FILE *f)
{
    int c = getc(f);
    return c < 0 ? G_WEOF : (unsigned)c;
}

unsigned g_putwc(gwchar wc, FILE *f)
{
    return wc < 128 && fputc((int)wc, f) >= 0 ? wc : G_WEOF;
}

unsigned g_ungetwc(unsigned wc, FILE *f)
{
    return wc < 128 && ungetc((int)wc, f) >= 0 ? wc : G_WEOF;
}

/* ---- character set conversion and message catalogues: not there ----------------------- */

void *g_iconv_open(const char *to, const char *from)
{
    STUB("\"%s\" from \"%s\": EINVAL", to, from);
    g_fail(G_EINVAL);
    return (void *)-1L;
}

size_t g_iconv(void *cd, char **in, size_t *inleft, char **out, size_t *outleft)
{
    (void)cd; (void)in; (void)inleft; (void)out; (void)outleft;
    STUB("EBADF");
    return (size_t)g_fail(G_EBADF);
}

int g_iconv_close(void *cd) { (void)cd; return 0; }

char *g_gettext(const char *msg) { return (char *)msg; }
char *g_dgettext(const char *domain, const char *msg) { (void)domain; return (char *)msg; }
char *g_bindtextdomain(const char *domain, const char *dir) { (void)domain; return (char *)dir; }
char *g_bind_textdomain_codeset(const char *domain, const char *codeset) { (void)domain; return (char *)codeset; }
