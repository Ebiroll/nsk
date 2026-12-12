#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <stddef.h>

void  *memcpy(void *dst, const void *src, size_t n);
void  *memset(void *dst, int c, size_t n);
int    memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
int    strcmp(const char *a, const char *b);
void  *memmove(void *dst, const void *src, size_t n);
int    strncmp(const char *a, const char *b, size_t n);
char  *strchr(const char *s, int c);
char  *strstr(const char *s, const char *find);
void  *memchr(const void *s, int c, size_t n);
char  *strcpy(char *dst, const char *src);
char  *strncpy(char *dst, const char *src, size_t n);
char  *strcat(char *dst, const char *src);
char  *strncat(char *dst, const char *src, size_t n);
char  *strrchr(const char *s, int c);
size_t strnlen(const char *s, size_t max);
size_t strspn(const char *s, const char *accept);
size_t strcspn(const char *s, const char *reject);
char  *strpbrk(const char *s, const char *accept);
char  *strtok_r(char *s, const char *delim, char **save);
char  *strtok(char *s, const char *delim);  /* not for threads: one position for the process */
char  *stpcpy(char *dst, const char *src);
char  *stpncpy(char *dst, const char *src, size_t n);
size_t strlcpy(char *dst, const char *src, size_t n);    /* BSD, not POSIX */
size_t strlcat(char *dst, const char *src, size_t n);
char  *strdup(const char *s);               /* from malloc() */
char  *strerror(int err);
int    strerror_r(int err, char *buf, size_t len);  /* POSIX's: 0, or ERANGE if it did not fit */
#ifdef __cplusplus
}
#endif
