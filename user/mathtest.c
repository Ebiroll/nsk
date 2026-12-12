/* mathtest: the math library (libm.a: musl's, third_party/musl-math) against
 * known values.
 *
 * 1. Results that must be exact: sqrt, floor and friends, fmod, frexp, ldexp,
 *    modf, scalbn, copysign, powers of two, the classification macros,
 *    special values (infinity, NaN, signed zero).
 * 2. Well-known constants: exp(1) = e, 4 atan(1) = pi, ...
 * 3. A table of arguments and results worked out with another library
 *    (glibc 2.39 on x86-64, through Python's math module): each result here
 *    must be within MAX_ULP units in the last place of it. The float
 *    function is compared with the double one at the same float argument.
 *    (glibc is within 1 ulp, except for cbrt, where it is the one that is
 *    off: the 2 ulp reported there are its.)
 * 4. strtod() and printf("%f"), which the same programs get (the "fp" build
 *    of the C library).
 *
 * Prints a line per part and "mathtest: PASSED" or "mathtest: FAILED"; as a
 * self test it reports with a pulse (2: passed, 3: failed), like utest.
 */
#ifdef __USAGE
%C - test the math library: sin, exp, pow, ... against known values

%C
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <float.h>
#include <fenv.h>
#include <errno.h>
#include <math.h>
#include <nsk.h>

#define MAX_ULP 2           /* musl promises about 1 for most functions */

static int checks, failed;

#define CHECK(c) do { checks++; if (!(c)) { failed++; printf("  FAILED: %s (line %d)\n", #c, __LINE__); } } while (0)

/* Nothing here may be worked out by the compiler: the arguments go through
 * these, which it cannot see through. */
static volatile double vd;
static volatile float vf;
static double D(double x) { vd = x; return vd; }
static float F(float x) { vf = x; return vf; }

static int64_t dbits(double x) { int64_t i; memcpy(&i, &x, 8); return i; }
static int32_t fbits(float x) { int32_t i; memcpy(&i, &x, 4); return i; }

/* How many representable numbers lie between a and b. */
static long ulps(double a, double b)
{
    if (isnan(a) || isnan(b) || signbit(a) != signbit(b))
        return a == b ? 0 : 1000000;
    int64_t d = dbits(a) - dbits(b);
    return (long)(d < 0 ? -d : d);
}

static long ulpsf(float a, float b)
{
    if (isnan(a) || isnan(b) || signbit(a) != signbit(b))
        return a == b ? 0 : 1000000;
    int32_t d = fbits(a) - fbits(b);
    return d < 0 ? -d : d;
}

static int same(double a, double b) { return dbits(a) == dbits(b); }    /* tells -0 from 0 */

/* ---- 1. exact results -------------------------------------------------------------- */

static void t_exact(void)
{
    int n = checks, e;
    double ip;

    CHECK(sqrt(D(4)) == 2 && sqrt(D(2.25)) == 1.5 && sqrtf(F(9)) == 3 && isnan(sqrt(D(-1))));
    CHECK(same(sqrt(D(2)), 0x1.6a09e667f3bcdp+0));                    /* correctly rounded */
    CHECK(fabs(D(-3.5)) == 3.5 && fabsf(F(-0.25f)) == 0.25f && same(fabs(D(-0.0)), 0.0));
    CHECK(floor(D(2.7)) == 2 && floor(D(-2.7)) == -3 && floorf(F(-0.5f)) == -1 && floor(D(1e300)) == 1e300);
    CHECK(ceil(D(2.1)) == 3 && ceil(D(-2.1)) == -2 && ceilf(F(0.5f)) == 1 && same(ceil(D(-0.5)), -0.0));
    CHECK(round(D(2.5)) == 3 && round(D(-2.5)) == -3 && round(D(2.4)) == 2 && roundf(F(0.5f)) == 1);
    CHECK(trunc(D(2.9)) == 2 && trunc(D(-2.9)) == -2 && truncf(F(-0.9f)) == 0);
    CHECK(rint(D(2.5)) == 2 && rint(D(3.5)) == 4 && nearbyint(D(-1.5)) == -2);    /* to even */
    CHECK(lround(D(2.5)) == 3 && lrint(D(2.5)) == 2 && llround(D(-1e15 - 0.5)) == -1000000000000001LL);
    CHECK(fmod(D(10), D(3)) == 1 && fmod(D(-10), D(3)) == -1 && fmod(D(5.5), D(2)) == 1.5 &&
          fmodf(F(7), F(2.5f)) == 2 && isnan(fmod(D(1), D(0))));
    CHECK(remainder(D(10), D(3)) == 1 && remainder(D(11), D(3)) == -1);
    CHECK(frexp(D(48), &e) == 0.75 && e == 6 && frexpf(F(0.375f), &e) == 0.75f && e == -1);
    CHECK(ldexp(D(0.75), 6) == 48 && ldexpf(F(1), -3) == 0.125f && scalbn(D(3), 4) == 48 &&
          scalbnf(F(3), -1) == 1.5f && ldexp(D(1), 2000) == HUGE_VAL && ldexp(D(1), -1074) == 0x1p-1074);
    CHECK(modf(D(3.75), &ip) == 0.75 && ip == 3 && modf(D(-3.75), &ip) == -0.75 && ip == -3);
    CHECK(copysign(D(3), D(-0.0)) == -3 && copysign(D(-3), D(1)) == 3 && copysignf(F(2), F(-1)) == -2);
    CHECK(pow(D(2), D(10)) == 1024 && pow(D(2), D(-2)) == 0.25 && pow(D(-2), D(3)) == -8 &&
          pow(D(9), D(0.5)) == 3 && powf(F(3), F(4)) == 81 && pow(D(0), D(0)) == 1 && isnan(pow(D(-8), D(1.0 / 3))));
    CHECK(exp2(D(10)) == 1024 && exp2(D(-1074)) == 0x1p-1074 && log2(D(1024)) == 10 && log2(D(0x1p-1000)) == -1000 &&
          log10(D(1000)) == 3 && log10(D(1e-5)) == -5 && exp(D(0)) == 1 && log(D(1)) == 0);
    CHECK(cbrt(D(27)) == 3 && cbrt(D(-8)) == -2 && hypot(D(3), D(4)) == 5 && hypot(D(0x3p600), D(0x4p600)) == 0x5p600 &&
          hypotf(F(5), F(12)) == 13);
    CHECK(fmax(D(1), D(2)) == 2 && fmin(D(1), D(NAN)) == 1 && fdim(D(5), D(3)) == 2 && fma(D(2), D(3), D(4)) == 10);
    CHECK(fma(D(0x1p-500), D(0x1p-500), D(-0x1p-1000)) == 0 && fma(D(1 + 0x1p-52), D(1 - 0x1p-52), D(-1)) == -0x1p-104);
    CHECK(ilogb(D(1024)) == 10 && logb(D(0.25)) == -2 && nextafter(D(1), D(2)) == 1 + DBL_EPSILON);

    CHECK(isnan(D(NAN)) && isnan(nan("")) && isnan(nanf("")) && !isnan(D(1)) && !isnan(D(INFINITY)));
    CHECK(isinf(D(INFINITY)) && isinf(-HUGE_VAL) && isinf(F(HUGE_VALF)) && !isinf(D(DBL_MAX)) && !isinf(D(NAN)));
    CHECK(isfinite(D(DBL_MAX)) && !isfinite(D(INFINITY)) && !isfinite(D(NAN)) && isfinite(F(0)));
    CHECK(isnormal(D(1)) && !isnormal(D(0x1p-1074)) && signbit(D(-0.0)) && !signbit(D(0.0)));
    CHECK(fpclassify(D(0)) == FP_ZERO && fpclassify(D(0x1p-1070)) == FP_SUBNORMAL && fpclassify(D(1)) == FP_NORMAL &&
          fpclassify(D(INFINITY)) == FP_INFINITE && fpclassify(D(NAN)) == FP_NAN);
    CHECK(isless(D(1), D(2)) && !isless(D(1), D(NAN)) && isunordered(D(NAN), D(1)) && isgreaterequal(D(2), D(2)));

    /* special values, and the exception flags that report errors */
    CHECK(exp(D(1000)) == HUGE_VAL && exp(D(-1000)) == 0 && isinf(log(D(0))) && log(D(0)) < 0 && isnan(log(D(-1))));
    CHECK(sin(D(0)) == 0 && cos(D(0)) == 1 && atan(D(INFINITY)) == M_PI_2 && isnan(sin(D(INFINITY))) &&
          isnan(asin(D(2))) && tanh(D(100)) == 1 && sinh(D(1000)) == HUGE_VAL);
    feclearexcept(FE_ALL_EXCEPT);
    vd = 1 / D(0);
    CHECK(fetestexcept(FE_DIVBYZERO) && !fetestexcept(FE_INVALID));
    vd = sqrt(D(-1));
    CHECK(fetestexcept(FE_INVALID));
    feclearexcept(FE_ALL_EXCEPT);
    vd = exp(D(1000));
    CHECK(fetestexcept(FE_OVERFLOW) && !fetestexcept(FE_DIVBYZERO));
    feclearexcept(FE_ALL_EXCEPT);
    CHECK(fegetround() == FE_TONEAREST && !fesetround(FE_UPWARD) && rint(D(2.1)) == 3 &&
          !fesetround(FE_TONEAREST) && rint(D(2.1)) == 2);
    printf("mathtest: exact results and special values: %d checks\n", checks - n);
}

/* ---- 2. constants ------------------------------------------------------------------ */

static void t_constants(void)
{
    int n = checks;
    CHECK(ulps(exp(D(1)), M_E) <= 1 && ulps(4 * atan(D(1)), M_PI) <= 1 && ulps(acos(D(-1)), M_PI) <= 1);
    CHECK(ulps(log(D(2)), M_LN2) <= 1 && ulps(log(D(10)), M_LN10) <= 1 && ulps(log2(D(M_E)), M_LOG2E) <= 1 &&
          ulps(log10(D(M_E)), M_LOG10E) <= 1);
    CHECK(ulps(sqrt(D(2)), M_SQRT2) == 0 && ulps(sqrt(D(0.5)), M_SQRT1_2) == 0 && ulps(asin(D(1)), M_PI_2) <= 1 &&
          ulps(atan2(D(1), D(1)), M_PI_4) <= 1 && ulps(atan2(D(1), D(-1)), 3 * M_PI_4) <= 1);
    CHECK(ulps(sin(D(M_PI / 6)), 0.5) <= 1 && ulps(cos(D(M_PI / 3)), 0.5) <= 2 && ulps(tan(D(M_PI_4)), 1.0) <= 1);
    CHECK(fabs(sin(D(M_PI))) < 1.3e-16 && fabs(cos(D(M_PI_2))) < 6.2e-17);      /* pi is not exactly pi */
    CHECK(ulps(sin(D(1e22)), -0x1.b453ab76bf397p-1) <= 1);      /* needs many more bits of pi than a double has */
    CHECK(ulpsf(expf(F(1)), (float)M_E) <= 1 && ulpsf(4 * atanf(F(1)), (float)M_PI) <= 1 &&
          ulpsf(sinf(F(0.5f)), 0x1.eaee88p-2f) <= 1 && ulpsf(logf(F(2)), (float)M_LN2) <= 1);
    CHECK(tgamma(D(5)) == 24 && fabs(tgamma(D(0.5)) * tgamma(D(0.5)) - M_PI) < 1e-15 && lgamma(D(1)) == 0 &&
          ulps(lgamma(D(10)), 12.801827480081469611) <= 2 && ulps(erf(D(1)), 0.84270079294971486934) <= 1 &&
          ulps(j0(D(1)), 0.76519768655796655145) <= 2);
    printf("mathtest: constants (e, pi, ln 2, ...): %d checks\n", checks - n);
}

/* ---- 3. the table ------------------------------------------------------------------ */

enum { F_sqrt, F_cbrt, F_exp, F_exp2, F_expm1, F_log, F_log2, F_log10, F_log1p, F_sin, F_cos, F_tan, F_asin, F_acos, F_atan, F_sinh, F_cosh, F_tanh, F_asinh, F_acosh, F_atanh, F_COUNT };
enum { G_pow, G_atan2, G_hypot, G_fmod, G_COUNT };

static double (*const fn1[])(double) = { sqrt, cbrt, exp, exp2, expm1, log, log2, log10, log1p, sin, cos, tan, asin, acos, atan, sinh, cosh, tanh, asinh, acosh, atanh };
static float (*const fn1f[])(float) = { sqrtf, cbrtf, expf, exp2f, expm1f, logf, log2f, log10f, log1pf, sinf, cosf, tanf, asinf, acosf, atanf, sinhf, coshf, tanhf, asinhf, acoshf, atanhf };
static const char *const name1[] = { "sqrt", "cbrt", "exp", "exp2", "expm1", "log", "log2", "log10", "log1p", "sin", "cos", "tan", "asin", "acos", "atan", "sinh", "cosh", "tanh", "asinh", "acosh", "atanh" };
static double (*const fn2[])(double, double) = { pow, atan2, hypot, fmod };
static float (*const fn2f[])(float, float) = { powf, atan2f, hypotf, fmodf };
static const char *const name2[] = { "pow", "atan2", "hypot", "fmod" };

static const struct { int fn; double x, y; } table1[] = {
    { F_sqrt, 0x1.aa9e665dc8a18p+0, 0x1.4a79dc7439c31p+0 },
    { F_sqrt, 0x1.4d392d1f6f840p-5, 0x1.9d0cd0c4b0c3ap-3 },
    { F_sqrt, 0x1.a68177b361de3p+1, 0x1.d11af497feab6p+0 },
    { F_sqrt, 0x1.31cea56d752c4p+0, 0x1.17cc2991845c6p+0 },
    { F_sqrt, 0x1.7940e9f744b88p+0, 0x1.36c4acf39ac79p+0 },
    { F_sqrt, 0x1.8c9e52452ec40p-1, 0x1.c2a1a245a5d9ap-1 },
    { F_sqrt, 0x1.c3dd616737163p-965, 0x1.e0fe56f6dd891p-483 },
    { F_sqrt, 0x1.02299711af1d5p-966, 0x1.01143686093e4p-483 },
    { F_sqrt, 0x1.8cd3b46197c86p-967, 0x1.c2bff4db8fdabp-484 },
    { F_sqrt, 0x1.59a0effff4c22p-965, 0x1.a4ab1a199c3bdp-483 },
    { F_sqrt, 0x1.c0ba41782e2fap-965, 0x1.df522590e87dep-483 },
    { F_sqrt, 0x1.165e99324947ep-966, 0x1.0af3578642a21p-483 },
    { F_sqrt, 0x1.a6f430e59d8c3p+995, 0x1.d15a157f34428p+497 },
    { F_sqrt, 0x1.0f55253d1c21fp+995, 0x1.74b909e2ba8f5p+497 },
    { F_sqrt, 0x1.6e3c031d42883p+996, 0x1.32322f622e9a4p+498 },
    { F_sqrt, 0x1.17302a75ec862p+993, 0x1.7a146d796ac15p+496 },
    { F_sqrt, 0x1.76197f6fe3ff8p+996, 0x1.35776ac34c2e9p+498 },
    { F_sqrt, 0x1.3b13d43327863p+995, 0x1.91a56c5ef0ee0p+497 },
    { F_cbrt, 0x1.01e8855490a80p-4, 0x1.9761c4bdd6c1fp-2 },
    { F_cbrt, -0x1.684c5ee5ab286p+2, -0x1.c768772f73c12p+0 },
    { F_cbrt, 0x1.c071d813ed748p+1, 0x1.84cfdc310e211p+0 },
    { F_cbrt, -0x1.3d782494dae1ap+2, -0x1.b498c8628c675p+0 },
    { F_cbrt, -0x1.447bf7ad8edd4p+1, -0x1.5d0f95f6e59ecp+0 },
    { F_cbrt, -0x1.e7ea0dc544c76p+2, -0x1.f7d795ff3812ep+0 },
    { F_cbrt, 0x1.1242a136640c0p+98, 0x1.9fd0d565398e3p+32 },
    { F_cbrt, 0x1.86c357747eaddp+99, 0x1.26c1da330700dp+33 },
    { F_cbrt, 0x1.8b55635b55ab1p+99, 0x1.27e6e7f559c88p+33 },
    { F_cbrt, 0x1.2cb69a11c29b8p+99, 0x1.0e1cb875b7a2fp+33 },
    { F_cbrt, 0x1.6532c90939eb1p+91, 0x1.686b01dcced0fp+30 },
    { F_cbrt, 0x1.7bc261f334f24p+99, 0x1.23f6cf31cc69cp+33 },
    { F_exp, 0x1.da94eb9a35890p+1, 0x1.4611d94ab2cedp+5 },
    { F_exp, 0x1.5aaafefcd1464p+1, 0x1.e0240820183acp+3 },
    { F_exp, -0x1.9b0aa51225e3ap+1, 0x1.4a2f2e80dbd8dp-5 },
    { F_exp, -0x1.0051faebcbf98p+2, 0x1.2a95edbcc3ff3p-6 },
    { F_exp, -0x1.b59800bc3a7a0p-1, 0x1.b3a1a3f01a037p-2 },
    { F_exp, 0x1.ed7c96ed06ac4p+1, 0x1.79f77c8a4efeap+5 },
    { F_exp, 0x1.b54820fb28590p+6, 0x1.a486e1d512123p+157 },
    { F_exp, 0x1.4b3710daa01b4p+8, 0x1.cb02b4bebe5bbp+477 },
    { F_exp, -0x1.765498baf85e6p+8, 0x1.f061e695c4d8dp-541 },
    { F_exp, 0x1.084afb5a65cc0p+5, 0x1.94fe75194160dp+47 },
    { F_exp, 0x1.25241964cc696p+8, 0x1.e210bc0c242eap+422 },
    { F_exp, 0x1.c6c47c8fbb324p+8, 0x1.10a3de5f806f4p+656 },
    { F_exp2, 0x1.891e912670ae4p+2, 0x1.1a933b64cf5f8p+6 },
    { F_exp2, -0x1.56a5470cd4e60p+2, 0x1.90a3cfcdc07bep-6 },
    { F_exp2, 0x1.ddaee36fe0404p+2, 0x1.611139a9c650fp+7 },
    { F_exp2, -0x1.6b0875ea0c9bbp+2, 0x1.414330ac31b22p-6 },
    { F_exp2, 0x1.826e5798f7c48p+2, 0x1.06d46a38f156cp+6 },
    { F_exp2, 0x1.1a09672c9d420p+0, 0x1.12b2da55d16c8p+1 },
    { F_exp2, -0x1.3a2bf09bc8874p+9, 0x1.93951ceea4c3ap-629 },
    { F_exp2, 0x1.626f39a4d66e0p+7, 0x1.2999e9fe73a23p+177 },
    { F_exp2, 0x1.23d486280eae0p+5, 0x1.64c01e9b92296p+36 },
    { F_exp2, 0x1.caa999d33bcf4p+9, 0x1.40af01f268878p+917 },
    { F_exp2, -0x1.ca75f58e871ccp+9, 0x1.0e4e0c0fc49f3p-917 },
    { F_exp2, -0x1.4fdc998b558bep+9, 0x1.3618322e68f8ap-672 },
    { F_expm1, 0x1.44550bab90a8dp-17, 0x1.445572657ecc8p-17 },
    { F_expm1, 0x1.bde0bac8a2a76p-18, 0x1.bde11bdb9292fp-18 },
    { F_expm1, -0x1.d56577376e91ep-18, -0x1.d5650ba1e1212p-18 },
    { F_expm1, -0x1.6b94131a9aadbp-18, -0x1.6b93d28ef9d6ep-18 },
    { F_expm1, 0x1.a43e7893af250p-21, 0x1.a43e835b237fcp-21 },
    { F_expm1, -0x1.cc647d3f9b3cep-18, -0x1.cc6415c0818ddp-18 },
    { F_expm1, -0x1.0eb41a3d88c86p+0, -0x1.4e28bedf90256p-1 },
    { F_expm1, -0x1.5a1f723a2791ap+1, -0x1.ddbb257e5c713p-1 },
    { F_expm1, 0x1.4522e615763b4p+0, 0x1.47d174fcde4abp+1 },
    { F_expm1, -0x1.43a9ef7abe0b4p+1, -0x1.d7288d12a01dep-1 },
    { F_expm1, 0x1.7bdb270cb6218p+1, 0x1.27218ceb1ab40p+4 },
    { F_expm1, 0x1.42ff65113b04ep+1, 0x1.6f13c4b9e33bep+3 },
    { F_log, 0x1.aee908908fe1ep+0, 0x1.0a9c22cfa5e9dp-1 },
    { F_log, 0x1.a89a96b2312b1p+0, 0x1.030fb4aad85cep-1 },
    { F_log, 0x1.0d3785aa563adp+0, 0x1.9c625ad421f8fp-5 },
    { F_log, 0x1.849f881899e32p+0, 0x1.ab737b5ea735ap-2 },
    { F_log, 0x1.a452c825d50d5p+0, 0x1.fbbf498fbfe6cp-2 },
    { F_log, 0x1.389e3a9dd9481p+0, 0x1.9933445ffdeb9p-3 },
    { F_log, 0x1.784d3e7af9fb7p+992, 0x1.57fe5d203dd80p+9 },
    { F_log, 0x1.deaccb1a8331fp+995, 0x1.5927553f34a91p+9 },
    { F_log, 0x1.f21b89a4af33ep+994, 0x1.58d3b42d7f80ep+9 },
    { F_log, 0x1.d26e5e50712cbp+995, 0x1.5924042e3f824p+9 },
    { F_log, 0x1.41bc5d2aadbdap+995, 0x1.58f47acfc802cp+9 },
    { F_log, 0x1.6c1e74b7605d3p+996, 0x1.595d0ae594824p+9 },
    { F_log2, 0x1.9ad31d42f8b82p-1, -0x1.453e7116f5cd2p-2 },
    { F_log2, 0x1.a73da7ffd10ecp+0, 0x1.735f1da330cc8p-1 },
    { F_log2, 0x1.8c3f6cb5baf62p+0, 0x1.42b14cd209834p-1 },
    { F_log2, 0x1.55b85e772f040p+0, 0x1.aaabfb78f8348p-2 },
    { F_log2, 0x1.3d79bd0f827ddp-1, -0x1.6105ede6ec017p-1 },
    { F_log2, 0x1.7eaed375ae338p-1, -0x1.ae12fdbf502efp-2 },
    { F_log2, 0x1.71c2012d7ddb8p+996, 0x1.f243e55b23241p+9 },
    { F_log2, 0x1.60aa82f0b79b1p+994, 0x1.f13b28061c764p+9 },
    { F_log2, 0x1.f42248fd6457cp+993, 0x1.f0fbab7af293ep+9 },
    { F_log2, 0x1.b8d23540fb9dcp+994, 0x1.f1645bbc58ed6p+9 },
    { F_log2, 0x1.9aa4ff40c82e1p+995, 0x1.f1d74375eb7adp+9 },
    { F_log2, 0x1.8d427f4c48490p+995, 0x1.f1d124e863e57p+9 },
    { F_log10, 0x1.028f0f8e1167dp-1, -0x1.2fd4e65011788p-2 },
    { F_log10, 0x1.0272307f233fep-1, -0x1.3006919a3169dp-2 },
    { F_log10, 0x1.3e7d51ea866b6p+0, 0x1.8486e1dc53171p-4 },
    { F_log10, 0x1.8df7df302f6d8p-1, -0x1.c030cc029ae1bp-4 },
    { F_log10, 0x1.6947c31cd2a55p+0, 0x1.3263c2b605c4ap-3 },
    { F_log10, 0x1.b29c1c18d4500p+0, 0x1.d6c09b0415192p-3 },
    { F_log10, 0x1.2531191d851e6p+993, 0x1.2afb50878fb47p+8 },
    { F_log10, 0x1.823719d05623bp+995, 0x1.2bb414530755dp+8 },
    { F_log10, 0x1.36812d605d5cbp+995, 0x1.2b9bd20b17d58p+8 },
    { F_log10, 0x1.2e29964058df0p+996, 0x1.2be5db37139dap+8 },
    { F_log10, 0x1.6cfbd28512214p+996, 0x1.2bfadb53afe16p+8 },
    { F_log10, 0x1.3e97e8387d498p+995, 0x1.2b9eadff21a87p+8 },
    { F_log1p, -0x1.06e4cf8a60598p-2, -0x1.2fd1d5b16ebbap-2 },
    { F_log1p, 0x1.838e859797d54p-2, 0x1.48ae18fd7a201p-2 },
    { F_log1p, -0x1.e411d5d0445e0p-2, -0x1.47b23bd75b3a8p-1 },
    { F_log1p, -0x1.5b34b8d2f43f0p-3, -0x1.7c742e873cff4p-3 },
    { F_log1p, -0x1.af0043a4f08b0p-4, -0x1.c767a6c066516p-4 },
    { F_log1p, -0x1.49be98b6d4626p-2, -0x1.8df57d74b66edp-2 },
    { F_log1p, 0x1.3c8b774b49fc2p-35, 0x1.3c8b774b31859p-35 },
    { F_log1p, 0x1.011329e274190p-38, 0x1.011329e27214bp-38 },
    { F_log1p, -0x1.b9ab1c819e315p-35, -0x1.b9ab1c81cdd14p-35 },
    { F_log1p, -0x1.3138d02dee53cp-36, -0x1.3138d02df9b30p-36 },
    { F_log1p, 0x1.51908f066493ep-35, 0x1.51908f0648c20p-35 },
    { F_log1p, -0x1.33ed311aaf6c6p-35, -0x1.33ed311ac6929p-35 },
    { F_sin, -0x1.6222a08ae18efp+1, -0x1.76fa6a7a0e8dcp-2 },
    { F_sin, -0x1.02d8e405458c0p-2, -0x1.0019717195285p-2 },
    { F_sin, -0x1.f39b39e5c192dp+0, -0x1.db536ffaf8c5ep-1 },
    { F_sin, 0x1.8d84541d2d84cp-1, 0x1.66c4364f72cbcp-1 },
    { F_sin, -0x1.e86ca5ccf963dp+0, -0x1.e32e7b7ac61a2p-1 },
    { F_sin, -0x1.2afca5c9a124ap+1, -0x1.71558013bba34p-1 },
    { F_sin, 0x1.33c839a4df01cp+16, 0x1.c3e7942c15061p-1 },
    { F_sin, -0x1.092cc6fc16cccp+15, -0x1.2a295fb7ca350p-1 },
    { F_sin, -0x1.4485e77a33f4dp+15, -0x1.7441f6ae46e2cp-1 },
    { F_sin, 0x1.de3ca4d9e3740p+12, -0x1.cef0bf30e32a7p-1 },
    { F_sin, 0x1.2e28cc1c19298p+15, -0x1.fda57a839b97bp-3 },
    { F_sin, 0x1.0b2ed90cde334p+15, 0x1.7b260736b70c3p-5 },
    { F_sin, 0x1.b0cf6b88eb14cp+72, 0x1.6f5cddc5188d8p-1 },
    { F_sin, 0x1.19d2cc42b850fp+71, -0x1.cc4b9b70a22f1p-1 },
    { F_sin, 0x1.ced1e6ab760adp+71, 0x1.5e95c4cece257p-11 },
    { F_sin, 0x1.8a9b4a5208a33p+71, 0x1.1c2a8ce8d03d4p-1 },
    { F_sin, 0x1.1818bcd90e584p+72, -0x1.e4a0d2eb324e8p-5 },
    { F_sin, 0x1.3730ed55fc1c4p+72, -0x1.aea976d5fa09ap-1 },
    { F_cos, 0x1.a7a6d936d0cf8p-1, 0x1.5a802b159b21ep-1 },
    { F_cos, -0x1.61ee9d899b9bfp+1, -0x1.dc236ed5d9aa0p-1 },
    { F_cos, -0x1.a5feb831030ecp-1, 0x1.5bb7f2f4cd13fp-1 },
    { F_cos, 0x1.55b60bb535630p+0, 0x1.ded41d7fded65p-3 },
    { F_cos, -0x1.7ca8ee4a3f465p+1, -0x1.f8d18165fac38p-1 },
    { F_cos, 0x1.936fc45af306cp+0, -0x1.500eb62b3dec6p-8 },
    { F_cos, 0x1.227890c152440p+15, -0x1.c954afccb6206p-1 },
    { F_cos, -0x1.32e6eb3eba908p+14, 0x1.c328f5776eb68p-1 },
    { F_cos, -0x1.3dadfa0aa5448p+13, 0x1.cdc0d665e9040p-1 },
    { F_cos, -0x1.7037b6aff790dp+15, -0x1.cdf7f4b829913p-4 },
    { F_cos, 0x1.72a86d24b1640p+15, 0x1.fc5fbb9188d4bp-1 },
    { F_cos, -0x1.e9dd42f19c8c0p+11, -0x1.c3c1b5d926b9ep-3 },
    { F_cos, 0x1.1f743c5d0a002p+71, -0x1.fe285f7fc0d9cp-1 },
    { F_cos, 0x1.fd307d3f12e45p+67, -0x1.f6c98d7278ba2p-1 },
    { F_cos, 0x1.762096fcb3f59p+71, 0x1.ae38384bcac02p-3 },
    { F_cos, 0x1.f34551e83c46ap+72, 0x1.f483a8d408530p-1 },
    { F_cos, 0x1.6e89f5f30fb36p+72, -0x1.ded7805d790bap-3 },
    { F_cos, 0x1.5323c9c39b16ap+72, 0x1.aee52b6f8022ep-3 },
    { F_tan, 0x1.4d387487fb54ep+0, 0x1.d0066b718fcdbp+1 },
    { F_tan, -0x1.687ed0755691ap+0, -0x1.8619f7128f0dep+2 },
    { F_tan, 0x1.3abf01cee7284p-2, 0x1.450c2d0f26051p-2 },
    { F_tan, -0x1.df4ec05a50665p-1, -0x1.5bb42ba1d4989p+0 },
    { F_tan, -0x1.3c965243a3238p-2, -0x1.4713470187689p-2 },
    { F_tan, -0x1.e8b36acba8062p-1, -0x1.696852f7b580cp+0 },
    { F_tan, -0x1.d7782c81c8a8cp+14, 0x1.690268eed493fp+0 },
    { F_tan, 0x1.3993aefd47b72p+16, -0x1.cf4c2c24ce398p+2 },
    { F_tan, 0x1.602ce927c544cp+15, -0x1.0dc80f2975121p-2 },
    { F_tan, 0x1.0e8a559612f50p+16, -0x1.5ae89c7ee167fp+1 },
    { F_tan, -0x1.4ba741d5a2b50p+16, 0x1.b69188fdfd8c1p+2 },
    { F_tan, -0x1.372ea6546bb92p+15, 0x1.561d4b9d0fd5dp+0 },
    { F_asin, 0x1.22fb016eb7980p-1, 0x1.357c53c83be90p-1 },
    { F_asin, -0x1.d693f1ca55c1ep-1, -0x1.2a70cf49593aep+0 },
    { F_asin, -0x1.3db9636b73e0ap-1, -0x1.56c2308baf59ap-1 },
    { F_asin, -0x1.ac2dbb6db744ap-1, -0x1.fb1f83b5152dfp-1 },
    { F_asin, 0x1.452d76273bcb2p-1, 0x1.6055bc89a0542p-1 },
    { F_asin, -0x1.122e10d565bf8p-1, -0x1.2155f0cac9360p-1 },
    { F_acos, -0x1.3619d19922f18p-3, 0x1.b90940101c0b4p+0 },
    { F_acos, -0x1.f1cfb3ecd001cp-1, 0x1.73eb684fed36bp+1 },
    { F_acos, -0x1.8b9afd062e796p-1, 0x1.3a1707882d1afp+1 },
    { F_acos, 0x1.caa1208121900p-6, 0x1.8af4f3677209fp+0 },
    { F_acos, 0x1.2a4d4fffa2eeep-1, 0x1.e5cf3063a6ed0p-1 },
    { F_acos, -0x1.4593bf9b9ce28p-2, 0x1.e4f4b71b236f8p+0 },
    { F_atan, -0x1.ce77c5eab9ab2p+1, -0x1.4cffe6be8e15ap+0 },
    { F_atan, -0x1.25e1569cb0fdfp+3, -0x1.765ba2921452dp+0 },
    { F_atan, -0x1.003ee8293aa01p+3, -0x1.7251b6d76f14ap+0 },
    { F_atan, -0x1.c1e6a46375210p+2, -0x1.6df31ce3c565ap+0 },
    { F_atan, -0x1.77fd711689091p+2, -0x1.66f6403b4630cp+0 },
    { F_atan, 0x1.65a03dd4b55f0p+0, 0x1.e627fe32278cap-1 },
    { F_atan, -0x1.506c9d1bdf61ep+31, -0x1.921fb542bd371p+0 },
    { F_atan, 0x1.1cbf5e7cbf0c6p+33, 0x1.921fb543cfbdbp+0 },
    { F_atan, -0x1.015c698c03038p+32, -0x1.921fb543442c1p+0 },
    { F_atan, 0x1.a8b7e19874b3ap+32, 0x1.921fb543a8838p+0 },
    { F_atan, -0x1.e6a49d6f45a8bp+32, -0x1.921fb543bc262p+0 },
    { F_atan, 0x1.0742613530d40p+29, 0x1.921fb53c7b4aap+0 },
    { F_sinh, 0x1.2ff8628339da0p-2, 0x1.347442fd98cd2p-2 },
    { F_sinh, 0x1.e336a1f126574p-1, 0x1.171afd2348cc7p+0 },
    { F_sinh, -0x1.140fb88767784p-1, -0x1.21a2183e2d3a4p-1 },
    { F_sinh, 0x1.26c762175e560p-3, 0x1.27cc381daf534p-3 },
    { F_sinh, 0x1.aab85063d6940p+0, 0x1.46d518e7b7133p+1 },
    { F_sinh, -0x1.0b91dc67827cep+1, -0x1.fdb9100627d0ep+1 },
    { F_sinh, 0x1.62233c4780630p+5, 0x1.d1f6f6c66d723p+62 },
    { F_sinh, 0x1.ed417fc1c33d8p+6, 0x1.df2fcf05a481ep+176 },
    { F_sinh, 0x1.8a603c577ffa8p+8, 0x1.f37231cdaaa8cp+567 },
    { F_sinh, -0x1.d6cde87ff123cp+8, -0x1.2ba2ff2247bcdp+678 },
    { F_sinh, -0x1.de5103a045268p+6, -0x1.6e2047737b9f9p+171 },
    { F_sinh, -0x1.4ccd2ee078c51p+9, -0x1.33025011633f7p+959 },
    { F_cosh, 0x1.f35f408a80dd0p-1, 0x1.83ba55cd6a277p+0 },
    { F_cosh, 0x1.1aa58ba54a274p+1, 0x1.26b03fda084e3p+2 },
    { F_cosh, -0x1.c1f69efd20134p-1, 0x1.6963cf476fb56p+0 },
    { F_cosh, 0x1.e5c8c7a7dac14p+0, 0x1.b476fc83b7a67p+1 },
    { F_cosh, 0x1.e576b06433f84p-1, 0x1.7bf5a5c695cebp+0 },
    { F_cosh, -0x1.72ea15c15a6b5p+1, 0x1.23054345acec6p+3 },
    { F_cosh, -0x1.4d4fea0b4ca50p+5, 0x1.13fd9fabc88d1p+59 },
    { F_cosh, -0x1.3dfb9151961e5p+9, 0x1.6b10f1816a8e4p+916 },
    { F_cosh, -0x1.057d369cd763cp+8, 0x1.303c8307753a8p+376 },
    { F_cosh, 0x1.a4e50bde3b668p+8, 0x1.2abbb9427a3e0p+606 },
    { F_cosh, -0x1.062d8a7ec6528p+9, 0x1.666ad4de75eb6p+755 },
    { F_cosh, 0x1.6e11c19fc5560p+6, 0x1.05abe58a32541p+131 },
    { F_tanh, -0x1.5470a02941504p+1, -0x1.fb02d7fbcd963p-1 },
    { F_tanh, -0x1.2ba76b9153cc9p+1, -0x1.f69aeb581443fp-1 },
    { F_tanh, 0x1.5b431e0b651a2p+1, 0x1.fb836a129c2adp-1 },
    { F_tanh, -0x1.35f589a4fb0dep+1, -0x1.f7fdd027ea42cp-1 },
    { F_tanh, -0x1.f48f8d799d324p+0, -0x1.ebe4e6cb6f742p-1 },
    { F_tanh, 0x1.51fa4ae4eaa7ep+1, 0x1.fad1012533be1p-1 },
    { F_tanh, -0x1.e95779b4ccbc0p+2, -0x1.fffff0ab2e171p-1 },
    { F_tanh, -0x1.6ae4626bfcf44p+3, -0x1.fffffffd92f15p-1 },
    { F_tanh, -0x1.0244b46b2a105p+4, -0x1.fffffffffff54p-1 },
    { F_tanh, -0x1.e4b829e392400p-6, -0x1.e493f90c60e71p-6 },
    { F_tanh, -0x1.1a4f448e21ab6p+4, -0x1.ffffffffffff7p-1 },
    { F_tanh, -0x1.6654e72f841cap+3, -0x1.fffffffcc61dfp-1 },
    { F_asinh, -0x1.63b03acb46c5bp+2, -0x1.3549dc8108d74p+1 },
    { F_asinh, 0x1.39c9783d8827cp+2, 0x1.25883a15a540ap+1 },
    { F_asinh, -0x1.b0792102b019bp+2, -0x1.4dfac10eb433fp+1 },
    { F_asinh, 0x1.c343df5bb2598p+0, 0x1.550b9bf317c18p+0 },
    { F_asinh, -0x1.4aa295401e62ep+2, -0x1.2c19265c5adc2p+1 },
    { F_asinh, 0x1.3c0ba7e6e1f60p+3, 0x1.7e305b3f5e6adp+1 },
    { F_acosh, 0x1.3d4dc65cf9fc4p+3, 0x1.7e0b41f9c4ae4p+1 },
    { F_acosh, 0x1.2a11e2827ebecp+3, 0x1.75ff065865af2p+1 },
    { F_acosh, 0x1.23395c07813f8p+3, 0x1.730121612d214p+1 },
    { F_acosh, 0x1.7eed80515ae32p+2, 0x1.3cce86e139c6bp+1 },
    { F_acosh, 0x1.2c161f8bd775cp+3, 0x1.76dd3def338c5p+1 },
    { F_acosh, 0x1.b08f314f66379p+2, 0x1.4c9a83530cd81p+1 },
    { F_atanh, -0x1.594bc533b523fp-1, -0x1.a337594d5c2d9p-1 },
    { F_atanh, 0x1.d7176870de998p-2, 0x1.fd4fdf702a876p-2 },
    { F_atanh, 0x1.6217b9ae43b14p-1, 0x1.b3b532dd74955p-1 },
    { F_atanh, -0x1.ec3ac91a5addep-1, -0x1.f6c1e0d1ac5a2p+0 },
    { F_atanh, -0x1.35475fa4cd704p-1, -0x1.6626e5a17fb19p-1 },
    { F_atanh, 0x1.20364f54921e4p-1, 0x1.46308da110a1bp-1 },
};

static const struct { int fn; double a, b, y; } table2[] = {
    { G_pow, 0x1.df1a8a95d4c7ep+1, -0x1.00c67c222bc1cp+1, 0x1.2208ac326d6e1p-4 },
    { G_pow, 0x1.b85be0e6870bcp+2, -0x1.91df89560b0c0p+0, 0x1.8cb4cbaba686ep-5 },
    { G_pow, 0x1.32fd2d716ef03p+0, -0x1.40ff28f8ecf97p+2, 0x1.9bc5c5d4b3bb4p-2 },
    { G_pow, 0x1.8dac798e763fep+1, 0x1.52ecbf4fbf8f0p+0, 0x1.1f0f048f16210p+2 },
    { G_pow, 0x1.cb84692ea6aefp+0, 0x1.24a68b42b28d0p+2, 0x1.d065b2d01b4f2p+3 },
    { G_pow, 0x1.366ddd11a885bp+3, -0x1.26cc466c16b7ep+1, 0x1.5dbcfe9853077p-8 },
    { G_pow, 0x1.6fc05e528f6a8p+2, 0x1.5cca6278c0788p+1, 0x1.d522f5709dad4p+6 },
    { G_pow, 0x1.000022c22b74bp+3, 0x1.4a87c941caaf8p+1, 0x1.ad96dd9764c96p+7 },
    { G_pow, 0x1.4658022324ec6p+0, 0x1.b9013bad12110p+7, 0x1.2c63c3122fd8ep+77 },
    { G_pow, 0x1.123e6d4d68a3cp-1, 0x1.b7cb01abea190p+8, 0x1.d8db6f8028b5fp-397 },
    { G_pow, 0x1.d9132ffff34bap+0, 0x1.83a2a7e7cc578p+7, 0x1.a22a2a7079af7p+171 },
    { G_pow, 0x1.9ad7ec8be02b6p-1, 0x1.f66ab5431b5f0p+6, 0x1.15007a7c6c41ep-40 },
    { G_pow, 0x1.159963a5cdc82p-1, -0x1.9933c1e47cdccp+6, 0x1.45543ed5993edp+90 },
    { G_pow, 0x1.a5675bf9df992p-1, 0x1.e9e6852204f20p+5, 0x1.bc735d974b938p-18 },
    { G_pow, 0x1.c05401f61f733p-1, -0x1.97b81ac0ff023p+8, 0x1.151fab851bb04p+78 },
    { G_pow, 0x1.b0d80509cb19ap+0, -0x1.f174f3226dfdfp+7, 0x1.73a5902e6ab9ep-189 },
    { G_atan2, 0x1.31b77283be640p+0, -0x1.3568b0a3e4a88p+3, 0x1.8264faf6f0405p+1 },
    { G_atan2, 0x1.44ed8ef480a30p+0, 0x1.723d4db49a5c6p+2, 0x1.ba54996f0bbf3p-3 },
    { G_atan2, 0x1.6cca6b3554470p+2, -0x1.b752c43bc77e4p+1, 0x1.0e704452a4a1bp+1 },
    { G_atan2, -0x1.dba492b9fbd44p+2, 0x1.184284475b068p+1, -0x1.48c73fc721a29p+0 },
    { G_atan2, -0x1.ef5740dcbc452p+1, -0x1.1227aabb5c5bcp+2, -0x1.34157342ec57dp+1 },
    { G_atan2, -0x1.730db91b6709ep+2, -0x1.1118a0991b044p+1, -0x1.ec650b6bdb329p+0 },
    { G_atan2, 0x1.d2723a39ef310p+1, -0x1.f818ff05c7128p+0, 0x1.0879829183d0cp+1 },
    { G_atan2, 0x1.76e7b38cef0c0p+1, 0x1.239d76a9ae53ap+2, 0x1.2481cc1342412p-1 },
    { G_hypot, 0x1.365812c205138p+9, 0x1.1b2a0c453c218p+7, 0x1.3e50c87fc5f5fp+9 },
    { G_hypot, 0x1.ea511809ff5e2p+9, 0x1.096a5ba783d80p+2, 0x1.ea52376255684p+9 },
    { G_hypot, 0x1.2977db4922970p+6, 0x1.3ca6335152d9cp+8, 0x1.4543c994809ffp+8 },
    { G_hypot, 0x1.d74e0d6d34814p+9, 0x1.93e4d844a3068p+8, 0x1.005fca267d07ap+10 },
    { G_hypot, 0x1.a0d56f101daf0p+9, -0x1.555658e895450p+9, 0x1.0d612e5019740p+10 },
    { G_hypot, -0x1.3801f2603f534p+7, 0x1.97070c2694fdcp+8, 0x1.b3e6564cbabc9p+8 },
    { G_hypot, 0x1.d16e7b56fd90cp+8, 0x1.4a04d6b5e7800p+9, 0x1.93d1735d05e51p+9 },
    { G_hypot, -0x1.d348fe6021288p+8, -0x1.72913834051f6p+8, 0x1.2a31534c3b5adp+9 },
    { G_hypot, 0x1.1410ac5b0eeecp+663, 0x1.067306caee6f5p+663, 0x1.7ce8aec33b9f7p+663 },
    { G_hypot, 0x1.f009c17295c2cp+660, 0x1.04b4b25f93399p+663, 0x1.0bfa548469750p+663 },
    { G_hypot, 0x1.adaf70929408ep+663, 0x1.ee9f45f56c475p+663, 0x1.4798f74aae8c3p+664 },
    { G_hypot, 0x1.33858fa4074a2p+662, 0x1.9f29c99a1183fp+663, 0x1.bab8df903d16fp+663 },
    { G_hypot, 0x1.f6676c26cfc87p+663, 0x1.a01ba833e8874p+661, 0x1.0087c886cb161p+664 },
    { G_hypot, 0x1.329192d89e7cep+658, 0x1.ac6c08e302f9ap+661, 0x1.ae21e83b98f91p+661 },
    { G_hypot, 0x1.c620b4dcac459p+663, 0x1.31743d5c5cc82p+664, 0x1.7c9ae34441623p+664 },
    { G_hypot, 0x1.0308e79c3ea56p+663, 0x1.a161fbf06212ap+662, 0x1.4ca4826edf059p+663 },
    { G_fmod, 0x1.f11f6c7e97818p+17, 0x1.fafe70814ba1bp+4, 0x1.fd0bf4967e1c0p+3 },
    { G_fmod, -0x1.c1fd5f7601da9p+19, 0x1.89a94f6933d45p+4, -0x1.1b88307e00070p+4 },
    { G_fmod, 0x1.88bddbdd39030p+17, 0x1.6eac98dc5f052p+5, 0x1.17f92c7f6cb28p+3 },
    { G_fmod, -0x1.2b0684b98394cp+18, 0x1.3a3795f421d96p+5, -0x1.260c37cfea19ep+5 },
    { G_fmod, -0x1.6260481fe7ae3p+19, 0x1.330df447c4132p+6, -0x1.3761955597708p+5 },
    { G_fmod, -0x1.ec0f73928aaa4p+17, 0x1.141d1c3d43be2p+6, -0x1.915a1e2571f3cp+5 },
    { G_fmod, 0x1.08d0106be02c8p+17, 0x1.6815ab0bde682p+6, 0x1.885919781b9e0p+3 },
    { G_fmod, 0x1.217f66b482aeep+19, 0x1.aa19dbcef5891p+3, 0x1.73392827f04c3p+3 },
};

/* The float function, where the argument is a float and the result in range. */
static int float_usable(double x, double y)
{
    return (double)(float)x == x || (fabs(x) < 1e30 && fabs(x) > 1e-30 && fabs(y) < 1e30 && fabs(y) > 1e-30);
}

static void t_table(void)
{
    int n = checks;
    long worst = 0, worstf = 0;
    const char *worst_name = "-", *worstf_name = "-";

    for (unsigned i = 0; i < sizeof(table1) / sizeof(table1[0]); i++) {
        int f = table1[i].fn;
        long limit = MAX_ULP;
        long u = ulps(fn1[f](D(table1[i].x)), table1[i].y);
        checks++;
        if (u > limit) {
            failed++;
            printf("  FAILED: %s(%a) is %ld ulp from %a\n", name1[f], table1[i].x, u, table1[i].y);
        }
        if (u > worst) { worst = u; worst_name = name1[f]; }
        if (float_usable(table1[i].x, table1[i].y)) {
            /* the float function at the float nearest x: compare with the double one there */
            float xf = (float)table1[i].x;
            double want = fn1[f](D(xf));
            if (fabs(want) < 1e30 && fabs(want) > 1e-30) {
                u = ulpsf(fn1f[f](F(xf)), (float)want);
                checks++;
                if (u > limit) {
                    failed++;
                    printf("  FAILED: %sf(%a) is %ld ulp from %a\n", name1[f], (double)xf, u, want);
                }
                if (u > worstf) { worstf = u; worstf_name = name1[f]; }
            }
        }
    }
    for (unsigned i = 0; i < sizeof(table2) / sizeof(table2[0]); i++) {
        int f = table2[i].fn;
        long u = ulps(fn2[f](D(table2[i].a), D(table2[i].b)), table2[i].y);
        checks++;
        if (u > MAX_ULP) {
            failed++;
            printf("  FAILED: %s(%a, %a) is %ld ulp from %a\n", name2[f], table2[i].a, table2[i].b, u, table2[i].y);
        }
        if (u > worst) { worst = u; worst_name = name2[f]; }
        float af = (float)table2[i].a, bf = (float)table2[i].b;
        double want = fn2[f](D(af), D(bf));
        if (fabs(want) < 1e30 && fabs(want) > 1e-30) {
            u = ulpsf(fn2f[f](F(af), F(bf)), (float)want);
            checks++;
            if (u > MAX_ULP) {
                failed++;
                printf("  FAILED: %sf(%a, %a) is %ld ulp from %a\n", name2[f], (double)af, (double)bf, u, want);
            }
            if (u > worstf) { worstf = u; worstf_name = name2[f]; }
        }
    }
    printf("mathtest: %d functions against a table: %d checks, worst error %ld ulp (%s), float %ld ulp (%sf)\n",
           F_COUNT + G_COUNT, checks - n, worst, worst_name, worstf, worstf_name);
}

/* ---- 4. text to number and back ---------------------------------------------------- */

static void t_text(void)
{
    int n = checks;
    char buf[80], *end;

    CHECK(strtod("3.14159265358979323846", &end) == M_PI && !*end && strtod("  -2.5e3x", &end) == -2500 && *end == 'x');
    CHECK(strtod("0x1.8p3", 0) == 12 && strtod("1e400", 0) == HUGE_VAL && isnan(strtod("nan", 0)) &&
          strtod("-inf", 0) == -HUGE_VAL && strtod("4.9e-324", 0) == 0x1p-1074 && atof("0.1") == 0.1);
    CHECK(strtod("9007199254740993", 0) == 9007199254740992.0 &&       /* a tie: to even */
          strtod("9007199254740993.0000000000000000000000000001", 0) == 9007199254740994.0 &&
          strtof("16777217", 0) == 16777216.0f && strtof("3.4028236e38", 0) == HUGE_VALF);
    errno = 0;
    CHECK(strtod("1e-400", 0) == 0 && errno == ERANGE && strtod("abc", &end) == 0 && !strcmp(end, "abc"));

    snprintf(buf, sizeof(buf), "%f|%.3f|%10.2f|%-8.1f|%e|%g|%g|%g", M_PI, -M_E, 2.5, 0.05, 12345.678, 0.0001, 1e21, 100.0);
    CHECK(!strcmp(buf, "3.141593|-2.718|      2.50|0.1     |1.234568e+04|0.0001|1e+21|100"));
    snprintf(buf, sizeof(buf), "%.17g %.0f %.0f %+.2e %05.1f %G", 0.1, 0.5, 1.5, 6.02214076e23, -1.5, HUGE_VAL);
    CHECK(!strcmp(buf, "0.10000000000000001 0 2 +6.02e+23 -01.5 INF"));
    snprintf(buf, sizeof(buf), "%.40f", 0x1p-40);
    CHECK(!strcmp(buf, "0.0000000000009094947017729282379150390625"));
    CHECK(snprintf(buf, sizeof(buf), "%.0f", DBL_MAX) == 309 &&
          !strcmp(buf, "1797693134862315708145274237317043567980705675258449965989174768031572607800285"));
    /* long double (IEEE quad, 113 bits): there and back, no arithmetic on it */
    long double pi = strtold("3.14159265358979323846264338327950288", 0);
    snprintf(buf, sizeof(buf), "%.34Lf %.2Lf %Lg %La", pi, pi, strtold("1.25e4000", 0), strtold("-0x1.8p-3", 0));
    CHECK(!strcmp(buf, "3.1415926535897932384626433832795028 3.14 1.25e+4000 -0x1.8p-3"));
    for (int i = 0; i < 2000; i++) {                    /* the shortest text that reads back the same */
        uint64_t bits = (uint64_t)rand() << 42 ^ (uint64_t)rand() << 21 ^ (uint64_t)rand();
        double x;
        memcpy(&x, &bits, 8);
        if (!isfinite(x))
            continue;
        snprintf(buf, sizeof(buf), "%.17g", x);
        if (strtod(buf, 0) != x) {
            failed++;
            printf("  FAILED: %a printed as %s reads back as %a\n", x, buf, strtod(buf, 0));
            break;
        }
    }
    checks++;
    printf("mathtest: strtod and printf %%f %%e %%g: %d checks; pi = %.15f, e = %g, 1/3 = %.3e\n",
           checks - n, M_PI, M_E, 1 / D(3));
}

int main(void)
{
    int note = (int)__nsk_arg[1];
    MsgSendPulse(note, 10, 1, 0);
    t_exact();
    t_constants();
    t_table();
    t_text();
    printf("mathtest: %s (%d checks, %d failed)\n", failed ? "FAILED" : "PASSED", checks, failed);
    MsgSendPulse(note, 10, failed ? 3 : 2, checks);
    return failed;
}
