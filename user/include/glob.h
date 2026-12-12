/* glob(): the names that match a pattern. The wildcards * and ? are for the
 * last part of the path only ("/dev/serusb*"), not for a directory; no brackets, no
 * flags. The result is sorted. */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <stddef.h>

typedef struct {
    size_t  gl_pathc;
    char  **gl_pathv;
    size_t  gl_offs;
} glob_t;

#define GLOB_NOSPACE    1
#define GLOB_ABORTED    2
#define GLOB_NOMATCH    3

int  glob(const char *pattern, int flags, int (*errfunc)(const char *path, int err), glob_t *g);
void globfree(glob_t *g);
#ifdef __cplusplus
}
#endif
