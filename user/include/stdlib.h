#pragma once

void exit(int status) __attribute__((noreturn));    /* ends every thread of the process */
#include <stddef.h>
long strtol(const char *s, char **end, int base);
int  atoi(const char *s);
long atol(const char *s);
unsigned long strtoul(const char *s, char **end, int base);
long long strtoll(const char *s, char **end, int base);
unsigned long long strtoull(const char *s, char **end, int base);
int  abs(int v);
long labs(long v);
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
void  abort(void) __attribute__((noreturn));
