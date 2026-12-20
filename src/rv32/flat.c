#include "kernel.h"

/* All threads are trusted and share the kernel's address space. */
int user_ok(struct thread *t, const void *p, size_t n, int write)
{
    return !n || (p && n <= UINTPTR_MAX - (uintptr_t)p);
}

int xcopy(struct thread *dt, void *dst, struct thread *st, const void *src, size_t n)
{
    if (!user_ok(dt, dst, n, 1) || !user_ok(st, src, n, 0))
        return -EFAULT;
    if (n)
        memcpy(dst, src, n);
    return 0;
}
int copy_in_str(struct thread *t, char *dst, const char *src, size_t max)
{
    for (size_t i = 0; i < max; i++) {
        if (xcopy(0, dst + i, t, src + i, 1))
            return -EFAULT;
        if (!dst[i])
            return (int)i;
    }
    dst[max - 1] = 0;
    return (int)max - 1;
}

size_t page_free_count(void) { return 0; }

/* Compiler runtime for 64-bit time and printf division on RV32. */
uint64_t __udivdi3(uint64_t n, uint64_t d)
{
    if (!d)
        return UINT64_MAX;
    uint64_t bit = 1, quotient = 0;
    while (d <= (n >> 1)) {
        d <<= 1;
        bit <<= 1;
    }
    while (bit) {
        if (n >= d) {
            n -= d;
            quotient |= bit;
        }
        bit >>= 1;
        d >>= 1;
    }
    return quotient;
}
