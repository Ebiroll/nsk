/* campic.h -- what detect and skeleton share: pictures from the USB
 * camera driver, and the picture with drawings on it to the terminal.
 *
 * The driver (user/devusb.c, mode 6) serves 640 x 480 pictures on a TCP
 * port, 8 bit grey ("Y8  ") or YUY2. The picture for the terminal is half
 * that size, sent with the kitty graphics protocol and drawn over the one
 * before. Include once, in the program's one source file. */
#pragma once
#pragma GCC diagnostic ignored "-Wunused-function"     /* each program uses its part */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "fbfont.h"

#define CAM_W   640
#define CAM_H   480
#define OUT_W   (CAM_W / 2)             /* the picture for the terminal */
#define OUT_H   (CAM_H / 2)
#define LINES   6                       /* of text under the picture */

struct frame_header {                   /* as the camera driver sends it (user/devusb.c) */
    char        magic[4];               /* "Y8  " or "YUY2" */
    uint32_t    header_bytes;
    uint16_t    width, height;
    uint32_t    number, bytes, damaged;
    uint64_t    time_us;
};

static uint8_t raw[CAM_W * CAM_H * 2];
static uint8_t rgb[CAM_W * CAM_H * 3];
static uint8_t small[OUT_W * OUT_H * 3];

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000;
}

static void *read_file(const char *path, size_t *size)
{
    int fd = open(path, O_RDONLY);
    size_t room = 1 << 16, n = 0;
    char *buf = fd < 0 ? 0 : malloc(room);
    while (buf) {
        if (n + 1 >= room) {
            char *bigger = realloc(buf, room *= 2);
            if (!bigger) {
                free(buf);
                buf = 0;
                break;
            }
            buf = bigger;
        }
        long r = read(fd, buf + n, room - n - 1);
        if (r < 0) {
            free(buf);
            buf = 0;
        }
        if (r <= 0)
            break;
        n += (size_t)r;
    }
    if (fd >= 0)
        close(fd);
    if (buf)
        buf[n] = 0;
    *size = n;
    return buf;
}

static int read_all(int fd, void *buf, size_t size)
{
    size_t done = 0;
    while (done < size) {
        long r = recv(fd, (char *)buf + done, size - done, 0);
        if (r <= 0)
            return -1;
        done += (size_t)r;
    }
    return 0;
}

static void write_all(const char *buf, size_t size)
{
    while (size) {
        long r = write(1, buf, size > 4096 ? 4096 : size);
        if (r <= 0)
            return;
        buf += r;
        size -= (size_t)r;
    }
}

static int clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

/* The camera's picture as RGB. Grey: stretched so that the darkest and the
 * brightest hundredth of the pixels end at black and white. */
static void to_rgb(int grey)
{
    if (grey) {
        unsigned hist[256] = { 0 }, sum = 0, lo = 0, hi = 255;
        for (unsigned i = 0; i < CAM_W * CAM_H; i += 7)
            hist[raw[i]]++;
        const unsigned total = (CAM_W * CAM_H + 6) / 7;
        for (lo = 0, sum = 0; lo < 255 && (sum += hist[lo]) < total / 100; lo++)
            ;
        for (hi = 255, sum = 0; hi > lo && (sum += hist[hi]) < total / 100; hi--)
            ;
        if (hi < lo + 16)
            hi = lo + 16;
        uint8_t map[256];
        for (unsigned v = 0; v < 256; v++)
            map[v] = (uint8_t)clamp8(((int)v - (int)lo) * 255 / (int)(hi - lo));
        for (unsigned i = 0; i < CAM_W * CAM_H; i++)
            rgb[3 * i] = rgb[3 * i + 1] = rgb[3 * i + 2] = map[raw[i]];
        return;
    }
    for (unsigned i = 0; i < CAM_W * CAM_H / 2; i++) {          /* YUY2: Y0 U Y1 V, BT.601 */
        const int u = raw[4 * i + 1] - 128, v = raw[4 * i + 3] - 128;
        for (unsigned k = 0; k < 2; k++) {
            const int y = raw[4 * i + 2 * k];
            uint8_t *p = rgb + 3 * (2 * i + k);
            p[0] = (uint8_t)clamp8(y + (1436 * v >> 10));
            p[1] = (uint8_t)clamp8(y - ((352 * u + 731 * v) >> 10));
            p[2] = (uint8_t)clamp8(y + (1815 * u >> 10));
        }
    }
}

/* The picture at the model's size: every pixel the mean of the four camera
 * pixels around its place. The picture is squeezed, not cut: boxes come
 * back as fractions of the picture, so nothing has to be undone. */
static void to_model(uint8_t *out, int w, int h)
{
    for (int y = 0; y < h; y++) {
        int sy = y * CAM_H / h;
        if (sy > CAM_H - 2)
            sy = CAM_H - 2;
        for (int x = 0; x < w; x++) {
            int sx = x * CAM_W / w;
            if (sx > CAM_W - 2)
                sx = CAM_W - 2;
            const uint8_t *p = rgb + 3 * (sy * CAM_W + sx);
            for (int c = 0; c < 3; c++)
                out[3 * (y * w + x) + c] = (uint8_t)((p[c] + p[3 + c] + p[3 * CAM_W + c] + p[3 * CAM_W + 3 + c] + 2) >> 2);
        }
    }
}

static void to_small(void)
{
    for (int y = 0; y < OUT_H; y++)
        for (int x = 0; x < OUT_W; x++) {
            const uint8_t *p = rgb + 3 * (2 * y * CAM_W + 2 * x);
            for (int c = 0; c < 3; c++)
                small[3 * (y * OUT_W + x) + c] = (uint8_t)((p[c] + p[3 + c] + p[3 * CAM_W + c] + p[3 * CAM_W + 3 + c] + 2) >> 2);
        }
}

static void dot(int x, int y, const uint8_t *colour)
{
    if (x >= 0 && x < OUT_W && y >= 0 && y < OUT_H)
        memcpy(small + 3 * (y * OUT_W + x), colour, 3);
}

/* A frame two pixels thick; the corners are given as fractions of the picture. */
static void draw_box(const float *b, const uint8_t *colour)
{
    int y0 = (int)(b[0] * OUT_H), x0 = (int)(b[1] * OUT_W), y1 = (int)(b[2] * OUT_H), x1 = (int)(b[3] * OUT_W);
    y0 = y0 < 0 ? 0 : y0, x0 = x0 < 0 ? 0 : x0;
    y1 = y1 > OUT_H - 1 ? OUT_H - 1 : y1, x1 = x1 > OUT_W - 1 ? OUT_W - 1 : x1;
    for (int t = 0; t < 2; t++) {
        for (int x = x0; x <= x1; x++)
            dot(x, y0 + t, colour), dot(x, y1 - t, colour);
        for (int y = y0; y <= y1; y++)
            dot(x0 + t, y, colour), dot(x1 - t, y, colour);
    }
}

/* The name of the thing, in the 8 x 8 font, dark on a bar of the box's
 * colour: above the box, or inside its top when there is no room above. */
static void draw_label(const float *b, const char *name, int percent, const uint8_t *colour)
{
    static const uint8_t dark[3] = { 0, 0, 0 };
    char text[40];
    const int n = snprintf(text, sizeof(text), "%s %d%%", name, percent);
    const int w = n * FONT_WIDTH + 4, h = FONT_HEIGHT + 2;
    int x0 = (int)(b[1] * OUT_W), y0 = (int)(b[0] * OUT_H) - h;
    x0 = x0 < 0 ? 0 : x0 + w > OUT_W ? OUT_W - w : x0;
    y0 = y0 < 0 ? (int)(b[0] * OUT_H) < 0 ? 0 : (int)(b[0] * OUT_H) : y0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            dot(x0 + x, y0 + y, colour);
    for (int i = 0; i < n; i++) {
        const unsigned char ch = (unsigned char)text[i];
        const unsigned char *g = fb_font[ch < FONT_NUMGLYPHS ? ch : 0];
        for (int y = 0; y < FONT_HEIGHT; y++)
            for (int x = 0; x < FONT_WIDTH; x++)
                if (g[y] >> x & 1)
                    dot(x0 + 2 + i * FONT_WIDTH + x, y0 + 1 + y, dark);
    }
}

/* The small picture to the terminal: kitty graphics protocol, raw RGB in
 * base64, in chunks. Image 1, placement 1: it takes the place of the one
 * before. C=1: the cursor stays; q=2: the terminal sends no answer (it
 * would arrive as typing). */
static void send_picture(int cols, int rows)
{
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static char out[OUT_W * OUT_H * 4 + OUT_W * OUT_H / 16 + 4096];
    size_t n = 0;
    const size_t total = sizeof(small);
    for (size_t at = 0; at < total; at += 3072) {
        const size_t len = total - at > 3072 ? 3072 : total - at;
        const int more = at + len < total;
        if (!at)
            n += (size_t)snprintf(out + n, 128, "\033_Ga=T,f=24,s=%d,v=%d,i=1,p=1,c=%d,r=%d,C=1,q=2,m=%d;",
                                  OUT_W, OUT_H, cols, rows, more);
        else
            n += (size_t)snprintf(out + n, 32, "\033_Gm=%d;", more);
        for (size_t i = 0; i < len; i += 3) {
            const uint8_t *p = small + at + i;
            const unsigned v = (unsigned)p[0] << 16 | (unsigned)p[1] << 8 | p[2];      /* the size is a multiple of 3 */
            out[n++] = b64[v >> 18];
            out[n++] = b64[(v >> 12) & 63];
            out[n++] = b64[(v >> 6) & 63];
            out[n++] = b64[v & 63];
        }
        out[n++] = '\033';
        out[n++] = '\\';
    }
    write_all(out, n);
}

/* A line two pixels thick between two places in the small picture. */
static void draw_line(int x0, int y0, int x1, int y1, const uint8_t *colour)
{
    const int dx = x1 > x0 ? x1 - x0 : x0 - x1, dy = y1 > y0 ? y1 - y0 : y0 - y1;
    const int steps = dx > dy ? dx : dy;
    if (steps > 4 * (OUT_W + OUT_H))
        return;
    for (int i = 0; i <= steps; i++) {
        const int x = steps ? x0 + (x1 - x0) * i / steps : x0, y = steps ? y0 + (y1 - y0) * i / steps : y0;
        dot(x, y, colour);
        if (dx > dy)
            dot(x, y + 1, colour);
        else
            dot(x + 1, y, colour);
    }
}

static void draw_spot(int x, int y, const uint8_t *colour)
{
    for (int j = -2; j <= 2; j++)
        for (int i = -2; i <= 2; i++)
            if (i * i + j * j <= 5)
                dot(x + i, y + j, colour);
}

/* The camera driver's port, or a file with one picture; -1 with a message. */
static int camera_open(const char *program, const char *camera, int port)
{
    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons((uint16_t)port);
    to.sin_addr.s_addr = inet_addr(camera);
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0 || connect(sock, (struct sockaddr *)&to, sizeof(to)) < 0) {
        printf("%s: no camera driver at %s port %d (error %d). Start it first:\n"
               "        runio /proc/boot/devusb 0xfc880000 6\n", program, camera, port, errno);
        return -1;
    }
    return sock;
}

/* The next picture into raw[], from the driver or (sock < 0) the file.
 * Returns 1 for grey, 0 for YUY2, -1 with a message when there is none. */
static int camera_read(const char *program, int sock, const char *file, unsigned *number)
{
    if (sock < 0) {
        size_t n;
        uint8_t *data = read_file(file, &n);
        if (!data || (n != CAM_W * CAM_H && n != CAM_W * CAM_H * 2)) {
            printf("%s: %s is not a raw %d x %d picture (8 bit grey or YUY2)\n", program, file, CAM_W, CAM_H);
            free(data);
            return -1;
        }
        memcpy(raw, data, n);
        free(data);
        return n == CAM_W * CAM_H;
    }
    struct frame_header h;
    if (read_all(sock, &h, sizeof(h))) {
        printf("%s: the camera driver closed the connection\n", program);
        return -1;
    }
    const int grey = !memcmp(h.magic, "Y8  ", 4);
    if ((!grey && memcmp(h.magic, "YUY2", 4)) || h.width != CAM_W || h.height != CAM_H ||
        h.header_bytes != sizeof(h) || h.bytes != (grey ? 1u : 2u) * CAM_W * CAM_H) {
        printf("%s: not a %d x %d grey or YUY2 picture from the camera driver\n", program, CAM_W, CAM_H);
        return -1;
    }
    if (read_all(sock, raw, h.bytes)) {
        printf("%s: the camera driver closed the connection\n", program);
        return -1;
    }
    *number = h.number;
    return grey;
}

/* The small picture and LINES lines of text under it, over what was shown
 * before (first: the first time, room is made). With text_only, just the
 * first `used` lines. */
static void show(char lines[LINES][160], int used, int text_only, int first, int cols, int rows)
{
    char move[64];
    if (!text_only) {
        /* One update for the terminal (synchronized output), and lines
         * too long for the window are cut, not wrapped: a wrapped line
         * would scroll the picture's place away. */
        write_all("\033[?2026h\033[?7l", 13);
        if (first)
            for (int i = 0; i < rows + LINES; i++)
                write_all("\n", 1);
        int n = snprintf(move, sizeof(move), "\033[%dA\r", rows + LINES);
        write_all(move, (size_t)n);
        send_picture(cols, rows);
        n = snprintf(move, sizeof(move), "\033[%dB\r", rows);
        write_all(move, (size_t)n);
    }
    for (int i = 0; i < (text_only ? used : LINES); i++) {
        if (!text_only)
            write_all("\033[2K", 4);
        write_all(lines[i], strlen(lines[i]));
        write_all("\n", 1);
    }
    if (!text_only)
        write_all("\033[?7h\033[?2026l", 13);
}
