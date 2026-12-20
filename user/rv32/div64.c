/* 64-bit division, which the compiler expects from its runtime library. */
#include <stdint.h>

static uint64_t divide(uint64_t n, uint64_t d, uint64_t *rest)
{
    uint64_t quotient = 0, r = 0;
    for (int i = 63; i >= 0; i--) {
        uint64_t carry = r >> 63;
        r = r << 1 | (n >> i & 1);
        if (carry || r >= d) {
            r -= d;
            quotient |= 1ull << i;
        }
    }
    *rest = r;
    return quotient;
}

uint64_t __udivdi3(uint64_t n, uint64_t d) { uint64_t r; return divide(n, d, &r); }
uint64_t __umoddi3(uint64_t n, uint64_t d) { uint64_t r; divide(n, d, &r); return r; }

static uint64_t size(int64_t v) { return v < 0 ? -(uint64_t)v : (uint64_t)v; }

int64_t __divdi3(int64_t n, int64_t d)
{
    uint64_t r, q = divide(size(n), size(d), &r);
    return (n ^ d) < 0 ? -q : q;
}

int64_t __moddi3(int64_t n, int64_t d)
{
    uint64_t r;
    divide(size(n), size(d), &r);
    return n < 0 ? -r : r;
}
