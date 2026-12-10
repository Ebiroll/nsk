/*
 * libctest: runs tests from musl's libc-test suite (MIT licence, fetched at
 * build time, not part of this repository) against NSK's C library. Built
 * into the image only with "make LIBCTEST=1"; then: run /proc/boot/libctest
 *
 * Each test is a program of its own in the suite. Here they are linked into
 * one, their main() renamed, and called in turn. This file is the suite's
 * small support library (t_printf, t_status) and the loop.
 */
#ifdef __USAGE
%C - musl's libc-test suite against NSK's C library (make LIBCTEST=1)

%C
#endif
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <nsk.h>

volatile int t_status;

int t_printf(const char *s, ...)        /* a test reports a failure with this */
{
    va_list ap;
    t_status = 1;
    va_start(ap, s);
    printf("    ");
    int n = vprintf(s, ap);
    va_end(ap);
    return n;
}

#define T(name) int lt_##name(void);
#include "lt_list.h"
#undef T
#define T(name) { #name, lt_##name },
static const struct { const char *name; int (*run)(void); } tests[] = {
#include "lt_list.h"
};

int main(void)
{
    int failed = 0, count = (int)(sizeof(tests) / sizeof(tests[0]));
    printf("libctest: %d tests from musl's libc-test\n", count);
    for (int i = 0; i < count; i++) {
        t_status = 0;
        int r = tests[i].run();
        printf("  %s %s\n", r || t_status ? "FAIL" : "pass", tests[i].name);
        failed += r || t_status;
    }
    printf("libctest: %d of %d passed\n", count - failed, count);
    return failed;
}
