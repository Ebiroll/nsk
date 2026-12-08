/*
 * What mbedTLS needs from NSK: entropy and timers.
 *
 * Entropy comes from /dev/random, the board's hardware RNG (user/random.c on
 * the Pi 5, the kernel's on other boards). mbedTLS mixes it into its own
 * DRBG, so it is read only to seed that.
 */
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "neutrino.h"
#include "mbedtls/build_info.h"
#include "mbedtls/timing.h"
#include "mbedtls/platform_time.h"

int mbedtls_hardware_poll(void *data, unsigned char *output, size_t len, size_t *olen)
{
    static int fd = -1;
    (void)data;
    *olen = 0;
    if (fd < 0 && (fd = open("/dev/random", O_RDONLY)) < 0) {
        printf("webrtc: no /dev/random (errno %d): no entropy for TLS\n", errno);
        return -1;
    }
    while (*olen < len) {
        long n = read(fd, output + *olen, len - *olen);
        if (n <= 0)
            return -1;
        *olen += (size_t)n;
    }
    return 0;
}

/* ---- timers (MBEDTLS_TIMING_ALT) ----------------------------------------- */

unsigned long mbedtls_timing_get_timer(struct mbedtls_timing_hr_time *val, int reset)
{
    uint64_t now = ClockTime();
    if (reset) {
        val->start = now;
        return 0;
    }
    return (unsigned long)((now - val->start) / 1000000);
}

void mbedtls_timing_set_delay(void *data, uint32_t int_ms, uint32_t fin_ms)
{
    mbedtls_timing_delay_context *ctx = data;
    ctx->int_ms = int_ms;
    ctx->fin_ms = fin_ms;
    if (fin_ms != 0)
        (void)mbedtls_timing_get_timer(&ctx->timer, 1);
}

/* -1: cancelled, 0: none passed, 1: the intermediate one, 2: the final one */
int mbedtls_timing_get_delay(void *data)
{
    mbedtls_timing_delay_context *ctx = data;
    if (ctx->fin_ms == 0)
        return -1;
    unsigned long ms = mbedtls_timing_get_timer(&ctx->timer, 0);
    if (ms >= ctx->fin_ms)
        return 2;
    if (ms >= ctx->int_ms)
        return 1;
    return 0;
}

uint32_t mbedtls_timing_get_final_delay(const mbedtls_timing_delay_context *data)
{
    return data->fin_ms;
}

mbedtls_ms_time_t mbedtls_ms_time(void)
{
    return (mbedtls_ms_time_t)(ClockTime() / 1000000);
}
