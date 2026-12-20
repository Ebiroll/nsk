/* The few C library functions that TFLM needs beyond the kernel's own. */
#include <stddef.h>
#include <stdlib.h>

void *memmove(void *to, const void *from, size_t n)
{
    unsigned char *d = to;
    const unsigned char *s = from;
    if (d < s) while (n--) *d++ = *s++;
    else while (n--) d[n] = s[n];
    return to;
}

void *bsearch(const void *key, const void *base, size_t count, size_t size,
              int (*compare)(const void *, const void *))
{
    const char *low = base;
    while (count) {
        const char *middle = low + count / 2 * size;
        int c = compare(key, middle);
        if (!c) return (void *)middle;
        if (c > 0) {
            low = middle + size;
            --count;
        }
        count /= 2;
    }
    return NULL;
}

/* libm reports range errors here. Only the accelerator thread uses it. */
int *__errno(void)
{
    static int value;
    return &value;
}

/* Linked for text numbers in FlexBuffers, which the models do not have. */
long long strtoll(const char *text, char **end, int base)
{
    abort();
}
