/*
 * kitty: draws a test pattern in the terminal with the kitty graphics
 * protocol. Works in terminals that implement it (kitty, Ghostty, WezTerm,
 * Konsole); others ignore the sequence and show only the text.
 *
 * The image goes out as raw 24-bit RGB, base64 encoded, in chunks of at
 * most 4096 characters:
 *
 *     ESC _G f=24,s=<width>,v=<height>,a=T,m=1 ; <base64> ESC \
 *     ESC _G m=1 ; <base64> ESC \          ... more chunks ...
 *     ESC _G m=0 ; <base64> ESC \          last chunk
 *
 * Everything is written to descriptor 1, the serial port, by ordinary
 * write() calls; nothing here is special to the kernel.
 *
 * Under QEMU this is instant. On a real 115200 baud line the 320x240
 * pattern (about 300 kB of base64) takes around half a minute.
 */
#ifdef __USAGE
%C - a test picture, drawn with the kitty graphics protocol

%C
Needs a terminal that speaks it (kitty, Ghostty, WezTerm, Konsole).
Over a 115200 baud serial line the picture takes about half a minute.
#endif
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define W       320
#define H       240
#define RAW     3072                /* bytes per chunk: 4096 base64 characters */

static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static unsigned char raw[RAW];
static unsigned raw_len;
static int first = 1;

/* Send what is in raw[] as one chunk. */
static void flush(int last)
{
    static char out[64 + RAW / 3 * 4 + 4];
    int n = first ? snprintf(out, 64, "\033_Gf=24,s=%d,v=%d,a=T,m=%d;", W, H, !last)
                  : snprintf(out, 64, "\033_Gm=%d;", !last);
    first = 0;
    for (unsigned i = 0; i < raw_len; i += 3) {
        unsigned left = raw_len - i;
        unsigned v = raw[i] << 16 | (left > 1 ? raw[i + 1] << 8 : 0) | (left > 2 ? raw[i + 2] : 0);
        out[n++] = b64[v >> 18];
        out[n++] = b64[(v >> 12) & 63];
        out[n++] = left > 1 ? b64[(v >> 6) & 63] : '=';
        out[n++] = left > 2 ? b64[v & 63] : '=';
    }
    out[n++] = '\033';
    out[n++] = '\\';
    write(1, out, (size_t)n);
    raw_len = 0;
}

static void pixel(unsigned r, unsigned g, unsigned b)
{
    if (raw_len == RAW)             /* only now, so the last chunk is never empty */
        flush(0);
    raw[raw_len++] = (unsigned char)r;
    raw[raw_len++] = (unsigned char)g;
    raw[raw_len++] = (unsigned char)b;
}

/* The pattern: a white frame, eight colour bars, a grey staircase and
 * ramp, red/green/blue ramps, and a checkerboard to judge sharpness. */
static void pattern(int x, int y, unsigned *r, unsigned *g, unsigned *b)
{
    static const unsigned char bars[8][3] = {
        { 255, 255, 255 }, { 255, 255, 0 }, { 0, 255, 255 }, { 0, 255, 0 },
        { 255, 0, 255 },   { 255, 0, 0 },   { 0, 0, 255 },   { 0, 0, 0 },
    };
    unsigned ramp = (unsigned)x * 255 / (W - 1);

    if (x == 0 || y == 0 || x == W - 1 || y == H - 1) {
        *r = *g = *b = 255;
    } else if (y < 120) {
        const unsigned char *c = bars[x * 8 / W];
        *r = c[0]; *g = c[1]; *b = c[2];
    } else if (y < 140) {
        *r = *g = *b = (unsigned)(x * 16 / W) * 17;         /* 16 grey steps */
    } else if (y < 160) {
        *r = *g = *b = ramp;
    } else if (y < 175) {
        *r = ramp; *g = *b = 0;
    } else if (y < 190) {
        *g = ramp; *r = *b = 0;
    } else if (y < 205) {
        *b = ramp; *r = *g = 0;
    } else {
        int cell = x < W / 2 ? 1 : 8;                       /* fine left, coarse right */
        *r = *g = *b = ((x / cell + y / cell) & 1) ? 255 : 0;
    }
}

int main(void)
{
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            unsigned r, g, b;
            pattern(x, y, &r, &g, &b);
            pixel(r, g, b);
        }
    flush(1);
    printf("\nkitty: sent a %dx%d test pattern (pid %d). No picture? Then this terminal\n"
           "does not speak the kitty graphics protocol.\n", W, H, getpid());
    return 0;
}
