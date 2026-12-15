/*
 * A small RGB canvas with the 8 x 8 font, sent to the terminal with the
 * kitty graphics protocol. For the radar programs (radar_distance,
 * radar_motion). Define CANVAS_W and CANVAS_H before including it.
 * With the cursor moved home first, a new picture is drawn over the one
 * before it. Each picture gets the next image id and the one before is
 * deleted only after the new one is complete: sent with the same id, the
 * terminal drops the old picture when the new data starts to arrive, and
 * the place is empty for as long as the transfer takes (it flashes).
 */
#ifndef A121_CANVAS_H
#define A121_CANVAS_H
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "fbfont.h"

#define W CANVAS_W
#define H CANVAS_H
static uint8_t px[W * H * 3];
static const uint8_t BG[3] = { 250, 250, 250 }, INK[3] = { 30, 30, 30 }, GREY[3] = { 150, 150, 150 },
                     FAINT[3] = { 225, 225, 225 }, BLUE[3] = { 40, 100, 200 }, RED[3] = { 205, 50, 45 },
                     BOX[3] = { 215, 170, 110 }, WALL[3] = { 110, 110, 120 }, GREEN[3] = { 30, 140, 80 },
                     ORANGE[3] = { 230, 140, 30 };

#pragma GCC diagnostic ignored "-Wunused-function"
static void dot(int x, int y, const uint8_t *c)
{
    if (x >= 0 && y >= 0 && x < W && y < H)
        memcpy(&px[3 * (y * W + x)], c, 3);
}
static void rect(int x, int y, int w, int h, const uint8_t *c)
{
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
            dot(x + i, y + j, c);
}
static void line(int x0, int y0, int x1, int y1, const uint8_t *c)
{
    int dx = abs(x1 - x0), dy = -abs(y1 - y0), sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1, e = dx + dy;
    for (;;) {
        rect(x0, y0, 2, 2, c);
        if (x0 == x1 && y0 == y1)
            break;
        int e2 = 2 * e;
        if (e2 >= dy) { e += dy; x0 += sx; }
        if (e2 <= dx) { e += dx; y0 += sy; }
    }
}
static int text(int x, int y, const char *s, int scale, const uint8_t *c)
{
    for (; *s; s++, x += 8 * scale) {
        const unsigned ch = (unsigned char)*s;
        const unsigned char *g = fb_font[ch < FONT_NUMGLYPHS ? ch : 0];
        for (int j = 0; j < 8; j++)
            for (int i = 0; i < 8; i++)
                if (g[j] >> i & 1)
                    rect(x + i * scale, y + j * scale, scale, scale, c);
    }
    return x;
}
static void text_mid(int x, int y, const char *s, int scale, const uint8_t *c)
{
    int w = (int)strlen(s) * 8 * scale, at = x - w / 2;
    if (at < 2) at = 2;
    if (at + w > W - 2) at = W - 2 - w;
    text(at, y, s, scale, c);
}
static void send_picture(void)
{
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static char out[4096 + 128];
    static unsigned id;
    const size_t total = sizeof(px);
    id++;
    for (size_t at = 0; at < total; at += 3072) {
        const size_t len = total - at > 3072 ? 3072 : total - at;
        size_t n = !at ? (size_t)snprintf(out, 128, "\033_Ga=T,i=%u,f=24,s=%d,v=%d,q=2,m=%d;", id, W, H, at + len < total)
                       : (size_t)snprintf(out, 32, "\033_Gm=%d;", at + len < total);
        for (size_t i = 0; i < len; i += 3) {
            const uint8_t *p = px + at + i;
            const unsigned v = (unsigned)p[0] << 16 | (unsigned)p[1] << 8 | p[2];
            out[n++] = b64[v >> 18];
            out[n++] = b64[(v >> 12) & 63];
            out[n++] = b64[(v >> 6) & 63];
            out[n++] = b64[v & 63];
        }
        out[n++] = '\033';
        out[n++] = '\\';
        for (size_t done = 0; done < n;) {
            long r = write(1, out + done, n - done);
            if (r <= 0)
                return;
            done += (size_t)r;
        }
    }
    if (id > 1) {                                   /* the new one covers it now: free the old one */
        const int n = snprintf(out, 64, "\033_Ga=d,d=I,i=%u,q=2\033\\", id - 1);
        write(1, out, (size_t)n);
    }
    write(1, "\n", 1);
}
#endif
