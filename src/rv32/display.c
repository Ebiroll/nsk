#include "kernel.h"

#ifdef LCD_RESET
#include "../../user/fbfont.h"
#include "s31_media.h"
/* Mosaico CO5300 on SPI2, driven as Espressif's esp_lcd drives a QSPI panel:
 * a frame (the time chip select is low) opens with four bytes on one line,
 * 0x02 or 0x32, 0, the command, 0. After 0x02 the parameters follow on that
 * line; after 0x32 the pixels follow on four lines, RGB565. The four bytes
 * go out as data, not as the controller's command and address phases: the
 * wire carries the same, but a model of the panel sees them only this way. */
#define SPI(off) REG(0x2038f000u + (off))

static int launch(unsigned bit)
{
    SPI(0) = bit;
    for (unsigned i = 0; i < 100000; ++i)
        if (!(SPI(0) & bit)) return 0;
    return -1;
}

/* One transfer of up to 64 bytes, on one line or on four. With keep the
 * panel stays selected, and the next transfer goes on in the same frame. */
static int transfer(const uint8_t *bytes, unsigned count, int quad, int keep)
{
    SPI(0x10) = (1u << 27) | (quad ? 1u << 13 : 0);
    SPI(0x1c) = 8 * count - 1;
    SPI(0x20) = 0x3e | (keep ? 1u << 30 : 0);
    for (unsigned i = 0; i < count; i += 4) {
        uint32_t word = 0;
        memcpy(&word, bytes+i, count-i < 4 ? count-i : 4);
        SPI(0x98+i) = word;
    }
    if (launch(1u << 23) || launch(1u << 24)) {
        SPI(0x20) = 0x3e;
        return -1;
    }
    return 0;
}

/* A command with up to four bytes of parameters: one frame. */
static int send(unsigned cmd, const uint8_t *bytes, unsigned count)
{
    uint8_t frame[8] = {0x02, 0, (uint8_t)cmd, 0};
    for (unsigned i = 0; i < count && i < 4; ++i) frame[4+i] = bytes[i];
    return transfer(frame, 4 + count, 0, 0);
}

static int init(void)
{
    REG(0x2058706c) |= 3;
    pin_output(LCD_CLK, 53);
    pin_output(LCD_CS, 62);
    pin_output(LCD_D0, 55);
    pin_output(LCD_D1, 54);
    pin_output(LCD_D2, 57);
    pin_output(LCD_D3, 56);
    pin_level(LCD_POWER_N, 0);
    pin_output(LCD_POWER_N, SIG_GPIO);
    pin_level(LCD_RESET, 0);
    pin_output(LCD_RESET, SIG_GPIO);
    delay(20);
    pin_level(LCD_RESET, 1);
    delay(120);
    SPI(0xc) = (3 << 12) | (1 << 6) | 3;
    SPI(0x20) = 0x3e;
    if (send(0x11, 0, 0)) return -1;
    delay(120);
    return send(0x3a, (uint8_t[]){0x55}, 1) ||
           send(0x51, (uint8_t[]){0x90}, 1) || send(0x29, 0, 0);
}

/* Select the whole panel. Then send 480 rows, top to bottom. */
static unsigned rows;

int panel_begin(void)
{
    static int ready;
    if (!ready && init()) return -1;
    ready = 1;
    rows = 0;
    const uint8_t range[] = {0, 0, 1, 223};
    return send(0x2a, range, 4) || send(0x2b, range, 4) ? -1 : 0;
}

int panel_row(const uint8_t *rgb565be)
{
    /* A row is a frame: the memory write (its continuation after the
     * first row), then the pixels, the panel selected up to the last. */
    const uint8_t head[4] = {0x32, 0, rows ? 0x3c : 0x2c, 0};
    if (transfer(head, 4, 0, 1)) return -1;
    for (unsigned i = 0; i < 960; i += 64)
        if (transfer(rgb565be + i, 64, 1, i + 64 < 960)) return -1;
    rows++;
    return 0;
}

/* The picture: a background, a text and some lines. There is no frame
 * buffer, so every change sends the whole of it again, row by row. */
#define LINES 8
#define THICK 1                         /* pixels on each side of a line's middle */
struct line { int16_t x0, y0, x1, y1; uint16_t rgb; };
static struct line lines[LINES];
static unsigned nlines, background;
static uint8_t cells[16][18];
static int has_text;

static int rounded(int a, int b)        /* a / b to the nearest, b > 0 */
{
    return a >= 0 ? (a + b/2) / b : -((-a + b/2) / b);
}

/* The pixels of row y that a line covers: from..to, or nothing (0). */
static int span(const struct line *l, int y, int *from, int *to)
{
    int x0 = l->x0, y0 = l->y0, x1 = l->x1, y1 = l->y1;
    int dx = x1 - x0, dy = y1 - y0;
    if ((dy < 0 ? -dy : dy) >= (dx < 0 ? -dx : dx)) {   /* steep: one place a row */
        if (dy < 0) { x0 = x1; y0 = y1; dx = -dx; dy = -dy; }
        if (y < y0 || y > y0 + dy) return 0;
        int x = x0 + (dy ? rounded((y - y0) * dx, dy) : 0);
        *from = x - THICK;
        *to = x + THICK;
        return 1;
    }
    if (dx < 0) { x0 = x1; y0 = y1; dx = -dx; dy = -dy; }
    if (y < (dy < 0 ? y0 + dy : y0) - THICK || y > (dy < 0 ? y0 : y0 + dy) + THICK) return 0;
    int found = 0;
    for (int x = x0; x <= x0 + dx; ++x) {               /* flat: a run of them */
        int at = y0 + rounded((x - x0) * dy, dx) - y;
        if (at < -THICK || at > THICK) continue;
        if (!found) *from = x;
        *to = x;
        found = 1;
    }
    return found;
}

/* The font of the console in 24x24 cells with four pixels of leading:
 * 16 rows of 18 characters. The lines are under the text. Most rows have
 * neither, and go out as they are. */
static int redraw(void)
{
    if (panel_begin()) return -1;
    uint8_t blank[960], data[960];
    for (unsigned x = 0; x < 480; ++x) {
        blank[2*x] = background >> 8;
        blank[2*x+1] = background;
    }
    for (unsigned y = 0; y < 480; ++y) {
        int from[LINES], to[LINES], on[LINES], any = 0;
        for (unsigned i = 0; i < nlines; ++i)
            any |= on[i] = span(&lines[i], y, &from[i], &to[i]);
        const uint8_t *text = 0;                /* the characters of this row, if it has some */
        unsigned part = 0;
        if (has_text && y >= 16 && y < 464 && (y-16)%28 < 24) {
            text = cells[(y-16)/28];
            part = (y-16)%28/3;
            unsigned used = 0;
            for (unsigned i = 0; i < 18; ++i) used |= text[i];
            if (!used) text = 0;
        }
        if (!any && !text) {
            if (panel_row(blank)) return -1;
            continue;
        }
        memcpy(data, blank, sizeof(data));
        for (unsigned i = 0; i < nlines; ++i)
            for (int x = on[i] ? (from[i] < 0 ? 0 : from[i]) : 480; x <= to[i] && x < 480; ++x) {
                data[2*x] = lines[i].rgb >> 8;
                data[2*x+1] = lines[i].rgb;
            }
        for (unsigned x = 24; text && x < 456; ++x)
            if (fb_font[text[(x-24)/24]][part] & (1 << ((x-24)%24/3)))
                data[2*x] = data[2*x+1] = 0xff;
        if (panel_row(data)) return -1;
    }
    return 0;
}

/* A text takes the place of the one before it, on its own background, and
 * the lines stay. Without a text: one colour all over, and no lines. */
int panel_draw(unsigned rgb, const char *text, unsigned len)
{
    unsigned row = 0, col = 0;
    memset(cells, 0, sizeof(cells));
    background = rgb;
    has_text = text != 0;
    if (!text) nlines = 0;
    for (unsigned i = 0; i < len && row < 16; ++i) {
        unsigned c = (uint8_t)text[i];
        if (c == '\n') {
            row++;
            col = 0;
        } else {
            cells[row][col++] = c < FONT_NUMGLYPHS ? c : '?';
            if (col == 18) { row++; col = 0; }
        }
    }
    return redraw();
}

/* One more line, three pixels thick, from one point of the 480 x 480 to another. */
int panel_line(unsigned x0, unsigned y0, unsigned x1, unsigned y1, unsigned rgb)
{
    if (x0 > 479 || y0 > 479 || x1 > 479 || y1 > 479) return -EINVAL;
    if (nlines == LINES) return -ENOSPC;
    lines[nlines++] = (struct line){ x0, y0, x1, y1, rgb };
    return redraw() ? -EIO : 0;
}
#else
int panel_draw(unsigned rgb, const char *text, unsigned len) { return -ENODEV; }
int panel_line(unsigned x0, unsigned y0, unsigned x1, unsigned y1, unsigned rgb) { return -ENODEV; }
#endif
