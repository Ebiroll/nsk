/* Partition tables: MBR (with the protective-MBR / GPT case) and GPT. */
#include <string.h>
#include "part.h"

static uint32_t pt_le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t pt_le64(const uint8_t *p) { return pt_le32(p) | (uint64_t)pt_le32(p + 4) << 32; }

int part_scan(int (*rd)(uint64_t, void *, unsigned), struct part *out, int max)
{
    static uint8_t s[512 * 4];
    int n = 0;
    if (rd(0, s, 1))
        return -1;
    if (s[510] != 0x55 || s[511] != 0xAA)
        return 0;
    int gpt = 0;
    for (int i = 0; i < 4; i++)
        if (s[446 + 16 * i + 4] == 0xEE)
            gpt = 1;
    if (!gpt) {
        for (int i = 0; i < 4 && n < max; i++) {
            const uint8_t *e = s + 446 + 16 * i;
            uint32_t start = pt_le32(e + 8), count = pt_le32(e + 12);
            if (e[4] && e[4] != 0x05 && e[4] != 0x0f && count) {    /* not empty, not an extended container */
                out[n].start = start;
                out[n].sectors = count;
                n++;
            }
        }
        return n;
    }
    if (rd(1, s, 1) || memcmp(s, "EFI PART", 8))
        return 0;
    uint64_t table = pt_le64(s + 72);
    uint32_t entries = pt_le32(s + 80), size = pt_le32(s + 84);
    if (size < 128 || size > 512 || entries > 128)
        return 0;
    for (uint32_t i = 0; i < entries && n < max; i++) {
        uint64_t off = (uint64_t)i * size;
        static uint8_t e[512];
        if (rd(table + off / 512, e, 1))                /* an entry never straddles a sector */
            return n;
        const uint8_t *p = e + off % 512;
        int empty = 1;
        for (int k = 0; k < 16; k++)
            if (p[k])
                empty = 0;
        if (empty)
            continue;
        out[n].start = pt_le64(p + 32);
        out[n].sectors = pt_le64(p + 40) - pt_le64(p + 32) + 1;
        n++;
    }
    return n;
}
