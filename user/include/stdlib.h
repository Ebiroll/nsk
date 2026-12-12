#pragma once
#ifdef __cplusplus
extern "C" {
#endif

/* exit() runs the atexit() functions and the destructors of C++ objects,
 * then ends every thread of the process. _Exit() and abort() only end it. */
void exit(int status) __attribute__((noreturn));
void _Exit(int status) __attribute__((noreturn));
int  atexit(void (*fn)(void));                      /* 0, or -1 without memory */
#include <stddef.h>
long strtol(const char *s, char **end, int base);
int  atoi(const char *s);
long atol(const char *s);
unsigned long strtoul(const char *s, char **end, int base);
long long strtoll(const char *s, char **end, int base);
unsigned long long strtoull(const char *s, char **end, int base);
int  abs(int v);
long labs(long v);
long long llabs(long long v);
long long atoll(const char *s);
typedef struct { int quot, rem; } div_t;
typedef struct { long quot, rem; } ldiv_t;
typedef struct { long long quot, rem; } lldiv_t;
div_t   div(int num, int den);
ldiv_t  ldiv(long num, long den);
lldiv_t lldiv(long long num, long long den);
void qsort(void *base, size_t count, size_t size, int (*cmp)(const void *, const void *));
void *bsearch(const void *key, const void *base, size_t count, size_t size,
              int (*cmp)(const void *, const void *));
int  rand(void);                    /* 0 .. RAND_MAX, the same sequence after the same srand() */
void srand(unsigned seed);
#define RAND_MAX 0x7fffffff
char *getenv(const char *name);     /* there is no environment: always NULL */
#define EXIT_SUCCESS 0
#define EXIT_FAILURE 1

/* The heap. Thread safe; memory comes from mmap(). */
#include <stddef.h>
void *malloc(size_t size);
void *calloc(size_t count, size_t size);
void *realloc(void *ptr, size_t size);
void  free(void *ptr);
/* Memory at a multiple of `align`, a power of two; free() takes it back. */
void *aligned_alloc(size_t align, size_t size);
int   posix_memalign(void **ptr, size_t align, size_t size);    /* 0, EINVAL or ENOMEM */
void  abort(void) __attribute__((noreturn));

/* Text to floating point, correctly rounded; "inf", "nan" and hexadecimal
 * (0x1.8p3) too. ERANGE on overflow and underflow. Only for programs built
 * with floating point (not -mgeneral-regs-only): see docs/CXX.md. */
#ifdef __ARM_FP
double      strtod(const char *s, char **end);
float       strtof(const char *s, char **end);
long double strtold(const char *s, char **end);
double      atof(const char *s);
#endif
#ifdef __cplusplus
}
#endif
