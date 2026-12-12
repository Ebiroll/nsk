/* memfill: take memory in 64 MiB pieces, write a pattern through all of it,
 * then read it all back. A test of the page pool: "memfill 2048" for 2 GiB. */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <nsk.h>

#define PIECE (64UL << 20)

int main(void)
{
    static char line[64];
    static uint64_t *piece[64];
    if (nsk_cmdline(line, sizeof(line)) < 0)
        line[0] = 0;
    char *arg = line;
    while (*arg && *arg != ' ')
        arg++;
    unsigned long mib = strtoul(arg, 0, 0), n = 0, bad = 0;
    if (!mib)
        mib = 1024;
    for (; n < mib / 64 && n < 64; n++) {
        piece[n] = malloc(PIECE);
        if (!piece[n])
            break;
        for (unsigned long i = 0; i < PIECE / 8; i++)
            piece[n][i] = (uint64_t)(uintptr_t)&piece[n][i] * 0x9e3779b97f4a7c15UL + n;
    }
    for (unsigned long k = 0; k < n; k++)
        for (unsigned long i = 0; i < PIECE / 8; i++)
            bad += piece[k][i] != (uint64_t)(uintptr_t)&piece[k][i] * 0x9e3779b97f4a7c15UL + k;
    printf("memfill: %lu MiB written and read back, %lu words wrong%s\n", n * 64, bad,
           n < mib / 64 ? " (no more memory)" : "");
    for (unsigned long k = 0; k < n; k++)
        free(piece[k]);
    return bad != 0;
}
