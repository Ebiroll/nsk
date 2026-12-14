/*
 * header40.h: the Raspberry Pi's 40-pin header, as text and as a picture
 * for a terminal with the kitty graphics protocol (kitty, Ghostty, WezTerm).
 * Used by gpio (every pin and what it is now) and jtag (where the debug
 * port's pins are). Built per board, like them: the board header says
 * which board it is (BOARD_rpi4, BOARD_rpi5).
 *
 * The picture is drawn as raw RGB and sent once: about 1.4 MB of text for
 * the terminal, a second or two over ssh, minutes over a serial line.
 */
#pragma once
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include "fbfont.h"

enum { C_3V3, C_5V, C_GND, C_IN, C_OUT, C_I2C, C_UART, C_SPI, C_PWM, C_JTAG, C_PCM, C_OTHER, C_N };
static const uint8_t h40_rgb[C_N][3] = {
    { 235, 110, 60 }, { 220, 40, 40 }, { 45, 45, 45 }, { 90, 215, 140 }, { 30, 150, 80 }, { 70, 150, 240 },
    { 245, 180, 50 }, { 190, 100, 230 }, { 50, 200, 215 }, { 250, 220, 30 }, { 240, 120, 175 }, { 150, 150, 175 },
};
static const char *const h40_class_name[C_N] = {
    "3.3 V", "5 V", "GND", "input", "output", "I2C", "UART", "SPI", "PWM/clock", "JTAG", "PCM", "other",
};

/* header pin -> GPIO number; -1 3.3 V, -2 5 V, -3 ground */
static const signed char h40_gpio[41] = {
    0, -1, -2, 2, -2, 3, -3, 4, 14, -3, 15, 17, 18, 27, -3, 22, 23, -1, 24, 10, -3,
    9, 25, 11, 8, -3, 7, 0, 1, 5, -3, 6, 12, 13, -3, 19, 16, 26, 20, -3, 21,
};

struct h40_pin {
    const char *func;                   /* what the pin is now: "input", "TXD0", ...; 0 for power */
    const char *pull;                   /* "up", "down", "none"; 0: not known */
    int level;                          /* 0, 1; -1: not known */
    int cls, mark;                      /* mark: 1 marked (to connect), 2 marked as optional (an X) */
    const char *text;                   /* a label of its own in place of the usual one */
};
struct h40 {
    const char *title, *note;
    struct h40_pin pin[41];
    int any_mark;
};

__attribute__((unused)) static int h40_class_of(const char *f)
{
    if (!f) return C_OTHER;
    if (!strcmp(f, "input")) return C_IN;
    if (!strcmp(f, "output")) return C_OUT;
    if (!strncmp(f, "ARM_", 4)) return C_JTAG;
    if (!strncmp(f, "SDA", 3) || !strncmp(f, "SCL", 3)) return C_I2C;
    if (!strncmp(f, "TXD", 3) || !strncmp(f, "RXD", 3) || !strncmp(f, "CTS", 3) || !strncmp(f, "RTS", 3)) return C_UART;
    if (!strncmp(f, "SPI", 3)) return C_SPI;
    if (!strncmp(f, "PWM", 3) || !strncmp(f, "GPCLK", 5)) return C_PWM;
    if (!strncmp(f, "PCM", 3)) return C_PCM;
    return C_OTHER;
}

/* Power and ground; every GPIO as an unknown until a board fills it in. */
static void h40_init(struct h40 *h)
{
    memset(h, 0, sizeof(*h));
    for (int p = 1; p <= 40; p++) {
        const int g = h40_gpio[p];
        h->pin[p].level = -1;
        h->pin[p].cls = g == -1 ? C_3V3 : g == -2 ? C_5V : g == -3 ? C_GND : C_OTHER;
    }
}

static void h40_label(const struct h40 *h, int p, char *out, size_t size)
{
    const int g = h40_gpio[p];
    if (h->pin[p].text)
        snprintf(out, size, "%s", h->pin[p].text);
    else if (g < 0)
        snprintf(out, size, "%s", g == -1 ? "3.3V" : g == -2 ? "5V" : "GND");
    else if (h->pin[p].func)
        snprintf(out, size, "%.10s GPIO%d", h->pin[p].func, g);
    else
        snprintf(out, size, "GPIO%d", g);
}

/* ---- Raspberry Pi 4: what the BCM2711's registers say ---- */
#if defined(BOARD_rpi4)
/* BCM2711 ARM Peripherals, the alternate functions of GPIO 0-27 (ALT0..ALT5) */
static const char *const bcm2711_alt[28][6] = {
    { "SDA0", "SA5", "PCLK", "SPI3_CE0_N", "TXD2", "SDA6" },
    { "SCL0", "SA4", "DE", "SPI3_MISO", "RXD2", "SCL6" },
    { "SDA1", "SA3", "LCD_VSYNC", "SPI3_MOSI", "CTS2", "SDA3" },
    { "SCL1", "SA2", "LCD_HSYNC", "SPI3_SCLK", "RTS2", "SCL3" },
    { "GPCLK0", "SA1", "DPI_D0", "SPI4_CE0_N", "TXD3", "SDA3" },
    { "GPCLK1", "SA0", "DPI_D1", "SPI4_MISO", "RXD3", "SCL3" },
    { "GPCLK2", "SOE_N", "DPI_D2", "SPI4_MOSI", "CTS3", "SDA4" },
    { "SPI0_CE1_N", "SWE_N", "DPI_D3", "SPI4_SCLK", "RTS3", "SCL4" },
    { "SPI0_CE0_N", "SD0", "DPI_D4", "BSCSL_CE_N", "TXD4", "SDA4" },
    { "SPI0_MISO", "SD1", "DPI_D5", "BSCSL_MISO", "RXD4", "SCL4" },
    { "SPI0_MOSI", "SD2", "DPI_D6", "BSCSL_SDA", "CTS4", "SDA5" },
    { "SPI0_SCLK", "SD3", "DPI_D7", "BSCSL_SCL", "RTS4", "SCL5" },
    { "PWM0_0", "SD4", "DPI_D8", "SPI5_CE0_N", "TXD5", "SDA5" },
    { "PWM0_1", "SD5", "DPI_D9", "SPI5_MISO", "RXD5", "SCL5" },
    { "TXD0", "SD6", "DPI_D10", "SPI5_MOSI", "CTS5", "TXD1" },
    { "RXD0", "SD7", "DPI_D11", "SPI5_SCLK", "RTS5", "RXD1" },
    { "-", "SD8", "DPI_D12", "CTS0", "SPI1_CE2_N", "CTS1" },
    { "-", "SD9", "DPI_D13", "RTS0", "SPI1_CE1_N", "RTS1" },
    { "PCM_CLK", "SD10", "DPI_D14", "SPI6_CE0_N", "SPI1_CE0_N", "PWM0_0" },
    { "PCM_FS", "SD11", "DPI_D15", "SPI6_MISO", "SPI1_MISO", "PWM0_1" },
    { "PCM_DIN", "SD12", "DPI_D16", "SPI6_MOSI", "SPI1_MOSI", "GPCLK0" },
    { "PCM_DOUT", "SD13", "DPI_D17", "SPI6_SCLK", "SPI1_SCLK", "GPCLK1" },
    { "SD0_CLK", "SD14", "DPI_D18", "SD1_CLK", "ARM_TRST", "SDA6" },
    { "SD0_CMD", "SD15", "DPI_D19", "SD1_CMD", "ARM_RTCK", "SCL6" },
    { "SD0_DAT0", "SD16", "DPI_D20", "SD1_DAT0", "ARM_TDO", "SPI3_CE1_N" },
    { "SD0_DAT1", "SD17", "DPI_D21", "SD1_DAT1", "ARM_TCK", "SPI4_CE1_N" },
    { "SD0_DAT2", "TE0", "DPI_D22", "SD1_DAT2", "ARM_TDI", "SPI5_CE1_N" },
    { "SD0_DAT3", "TE1", "DPI_D23", "SD1_DAT3", "ARM_TMS", "SPI6_CE1_N" },
};

__attribute__((unused)) static volatile uint32_t *h40_map_pi4(void)
{
    volatile uint32_t *gpio = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0,
                                                 PERIPH_BASE + 0x200000);
    return (void *)gpio == MAP_FAILED ? 0 : gpio;
}

/* GPFSELn: three bits a pin, 000 input, 001 output, 100..111 ALT0..ALT3,
 * 011 ALT4, 010 ALT5. GPIO_PUP_PDN_CNTRL_REGn (0xe4): two bits a pin,
 * 00 none, 01 up, 10 down. GPLEV0 (0x34): the levels. */
static void h40_read_pi4(struct h40 *h, volatile const uint32_t *gpio)
{
    static const char *const pulls[4] = { "none", "up", "down", "?" };
    static const int alt_of[8] = { -1, -1, 5, 4, 0, 1, 2, 3 };
    const uint32_t lev = gpio[0x34 / 4];
    for (int p = 1; p <= 40; p++) {
        const int g = h40_gpio[p];
        if (g < 0)
            continue;
        const unsigned fsel = (gpio[g / 10] >> (g % 10 * 3)) & 7;
        struct h40_pin *q = &h->pin[p];
        q->func = fsel == 0 ? "input" : fsel == 1 ? "output" : bcm2711_alt[g][alt_of[fsel]];
        q->pull = pulls[(gpio[0xe4 / 4 + g / 16] >> (g % 16 * 2)) & 3];
        q->level = (int)(lev >> g & 1);
        q->cls = h40_class_of(q->func);
    }
}
#endif

/* ---- as text ---- */

__attribute__((unused)) static void h40_print(const struct h40 *h)
{
    printf("%s\n", h->title);
    if (h->note)
        printf("%s\n", h->note);
    for (int r = 0; r < 20; r++) {
        char l[40], rt[40], extra_l[24] = "", extra_r[24] = "";
        const int a = 2 * r + 1, b = a + 1;
        h40_label(h, a, l, sizeof(l));
        h40_label(h, b, rt, sizeof(rt));
        if (h->pin[a].pull)
            snprintf(extra_l, sizeof(extra_l), "%s %d", h->pin[a].pull, h->pin[a].level);
        if (h->pin[b].pull)
            snprintf(extra_r, sizeof(extra_r), "%s %d", h->pin[b].pull, h->pin[b].level);
        const uint8_t *ca = h40_rgb[h->pin[a].cls], *cb = h40_rgb[h->pin[b].cls];
        printf("%s%6s %17s\033[0m \033[30;48;2;%d;%d;%dm%2d\033[0m \033[30;48;2;%d;%d;%dm%2d\033[0m %s%-17s %s\033[0m\n",
               h->pin[a].mark == 1 ? "\033[1;31m" : "", extra_l, l, ca[0], ca[1], ca[2], a, cb[0], cb[1], cb[2], b,
               h->pin[b].mark == 1 ? "\033[1;31m" : "", rt, extra_r);
    }
    fflush(stdout);
}

/* ---- as a picture ---- */

#define H40_S       2                   /* the 8 x 8 font, twice as big */
#define H40_ROW     28
#define H40_LABEL   (17 * 8 * H40_S)    /* each side's labels */
#define H40_GAP     12
#define H40_STRIP   92
#define H40_TOP     54
#define H40_W       (2 * H40_LABEL + 2 * H40_GAP + H40_STRIP)
#define H40_H       (H40_TOP + 20 * H40_ROW + 72)
static uint8_t h40_px[H40_W * H40_H * 3];
static const uint8_t h40_bg[3] = { 246, 246, 246 }, h40_ink[3] = { 30, 30, 30 }, h40_grey[3] = { 165, 165, 165 };

static void h40_dot(int x, int y, const uint8_t *c)
{
    if (x >= 0 && y >= 0 && x < H40_W && y < H40_H)
        memcpy(&h40_px[3 * (y * H40_W + x)], c, 3);
}

static void h40_rect(int x, int y, int w, int hgt, const uint8_t *c)
{
    for (int j = 0; j < hgt; j++)
        for (int i = 0; i < w; i++)
            h40_dot(x + i, y + j, c);
}

static void h40_circle(int cx, int cy, int r, const uint8_t *c)
{
    for (int j = -r; j <= r; j++)
        for (int i = -r; i <= r; i++)
            if (i * i + j * j <= r * r + r)
                h40_dot(cx + i, cy + j, c);
}

static int h40_text(int x, int y, const char *s, int scale, const uint8_t *c)
{
    for (; *s; s++, x += 8 * scale) {
        const unsigned ch = (unsigned char)*s;
        const unsigned char *g = fb_font[ch < FONT_NUMGLYPHS ? ch : 0];
        for (int j = 0; j < 8; j++)
            for (int i = 0; i < 8; i++)
                if (g[j] >> i & 1)
                    h40_rect(x + i * scale, y + j * scale, scale, scale, c);
    }
    return x;
}

static void h40_send(int cols)
{
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static char out[4096 + 128];
    const size_t total = sizeof(h40_px);
    for (size_t at = 0; at < total; at += 3072) {
        const size_t len = total - at > 3072 ? 3072 : total - at;
        size_t n;
        char cols_opt[16] = "";
        if (cols > 0)
            snprintf(cols_opt, sizeof(cols_opt), ",c=%d", cols);
        if (!at)
            n = (size_t)snprintf(out, 128, "\033_Ga=T,f=24,s=%d,v=%d,q=2%s,m=%d;", H40_W, H40_H, cols_opt,
                                 at + len < total);
        else
            n = (size_t)snprintf(out, 32, "\033_Gm=%d;", at + len < total);
        for (size_t i = 0; i < len; i += 3) {
            const uint8_t *p = h40_px + at + i;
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
    write(1, "\n", 1);
}

/* The header as seen from above, pin 1 top left: odd pins on the left,
 * even on the right, each pin in the colour of what it is now. With marks,
 * the marked pins have a red ring and the others are faded; a pin marked
 * as optional has a grey ring and an X across it instead. cols: the
 * picture's width in terminal cells (0: its own size). */
static void h40_draw(const struct h40 *h, int cols)
{
    for (int i = 0; i < H40_W * H40_H; i++)
        memcpy(&h40_px[3 * i], h40_bg, 3);
    h40_text(10, 8, h->title, 2, h40_ink);
    if (h->note)
        h40_text(10, 32, h->note, 1, h40_ink);
    h40_text(10, 42, "Pin 1: the square pad, at the header's end away from the USB ports.", 1,
             h40_grey);

    const int x0 = H40_LABEL + H40_GAP;
    static const uint8_t strip[3] = { 205, 205, 205 }, ring[3] = { 220, 30, 30 }, glow[3] = { 255, 236, 140 };
    static const uint8_t opt[3] = { 90, 90, 90 };
    h40_rect(x0, H40_TOP - 6, H40_STRIP, 20 * H40_ROW + 12, strip);
    for (int p = 1; p <= 40; p++) {
        const struct h40_pin *q = &h->pin[p];
        const int r = (p - 1) / 2, right = !(p & 1);
        const int cx = x0 + (right ? 66 : 26), cy = H40_TOP + r * H40_ROW + H40_ROW / 2;
        uint8_t c[3];
        memcpy(c, h40_rgb[q->cls], 3);
        if (h->any_mark && !q->mark)
            for (int k = 0; k < 3; k++)
                c[k] = (uint8_t)((c[k] * 35 + h40_bg[k] * 65) / 100);
        if (q->mark)
            h40_circle(cx, cy, 14, q->mark == 2 ? opt : ring);
        if (p == 1)
            h40_rect(cx - 11, cy - 11, 23, 23, c);
        else
            h40_circle(cx, cy, 11, c);
        char num[4];
        snprintf(num, sizeof(num), "%d", p);
        const int dark = c[0] * 3 + c[1] * 6 + c[2] < 1400;
        static const uint8_t white[3] = { 255, 255, 255 };
        h40_text(cx - (int)strlen(num) * 4, cy - 4, num, 1, dark ? white : h40_ink);
        if (q->mark == 2)                       /* optional: an X across the pin, into the ring */
            for (int d = -13; d <= 13; d++)
                for (int t = -1; t <= 1; t++) {
                    h40_dot(cx + d + t, cy + d, opt);
                    h40_dot(cx + d + t, cy - d, opt);
                }

        char label[40];
        h40_label(h, p, label, sizeof(label));
        const int w = (int)strlen(label) * 8 * H40_S;
        const int lx = right ? x0 + H40_STRIP + 8 : x0 - 8 - w, ly = cy - 4 * H40_S;
        if (q->mark == 1)
            h40_rect(lx - 4, ly - 4, w + 8, 8 * H40_S + 8, glow);
        h40_text(lx, ly, label, H40_S, q->mark == 1 ? ring : q->mark ? opt : h->any_mark ? h40_grey : h40_ink);
    }

    /* the legend: six to a row */
    const int ly = H40_TOP + 20 * H40_ROW + 18, step = H40_W / 6;
    for (int k = 0; k < C_N; k++) {
        const int x = 10 + (k % 6) * step, y = ly + (k / 6) * 22;
        h40_rect(x, y, 14, 14, h40_rgb[k]);
        h40_text(x + 20, y + 3, h40_class_name[k], 1, h40_ink);
    }
    h40_send(cols);
}
