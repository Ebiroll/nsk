#pragma once
/* The little of <math.h> the WebRTC program needs. It is built with FP
   registers; the C library is not, so these are here and not in user/include. */
static inline double fabs(double x) { return __builtin_fabs(x); }
static inline double floor(double x) { return __builtin_floor(x); }
static inline double ceil(double x) { return __builtin_ceil(x); }
#define isnan(x) __builtin_isnan(x)
#define isinf(x) __builtin_isinf(x)
#define HUGE_VAL __builtin_huge_val()
#define NAN      __builtin_nan("")
#define INFINITY __builtin_inf()

double strtod(const char *s, char **end);
