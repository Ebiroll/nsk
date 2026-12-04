/*
 * The only file built WITHOUT -mgeneral-regs-only: code here uses FP/SIMD
 * registers, so it may only run in a thread that has an FP context.
 */
#include <stdint.h>

/* Sum of i * seed for i = 1..n, in double precision. Every partial sum is
 * an integer below 2^53, so the result is exact: seed * n * (n + 1) / 2.
 * Any FP register corrupted by a context switch shows up as a wrong sum. */
uint64_t fp_work(unsigned seed, unsigned n)
{
    volatile double s = (double)seed;
    double acc = 0.0;
    for (unsigned i = 1; i <= n; i++)
        acc += (double)i * s;
    return (uint64_t)acc;
}
