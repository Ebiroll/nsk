#include "kernel.h"

#ifdef LCD_RESET
#include "../../user/fbfont.h"
/* Mosaico CO5300, 8-bit opcode, 24-bit address, quad RGB565 payload. */
#define REG(a) (*(volatile uint32_t *)(a))
#define SPI(off) REG(0x2038f000u + (off))
#define GPIO(off) REG(0x20583000u + (off))

static void output(unsigned pin, unsigned signal)
{
    REG(0x20582000 + pin * 4) = (1 << 12) | (2 << 10);
    GPIO(0xaf4 + pin * 4) = signal | (signal == 256 ? 1 << 10 : 0);
    GPIO(pin < 32 ? 0x38 : 0x44) = 1u << (pin % 32);
}

static void level(unsigned pin, int high)
{
    GPIO((pin < 32 ? 8 : 0x14) + (high ? 0 : 4)) = 1u << (pin % 32);
}

static int launch(unsigned bit)
{
    SPI(0) = bit;
    for (unsigned i = 0; i < 100000; ++i)
        if (!(SPI(0) & bit)) return 0;
    return -1;
}

static int send(unsigned cmd, const uint8_t *bytes, unsigned count)
{
    int quad = cmd == 0x2c || cmd == 0x3c;
    SPI(4) = cmd << 16;
    SPI(0x10) = 0xc0000000 | (count ? 1u << 27 : 0) | (quad ? 1u << 13 : 0);
    SPI(0x14) = 23u << 27;
    SPI(0x18) = (7u << 28) | (quad ? 0x32 : 2);
    SPI(0x1c) = count ? 8 * count - 1 : 0;
    for (unsigned i = 0; i < count; i += 4) {
        uint32_t word = 0;
        memcpy(&word, bytes+i, count-i < 4 ? count-i : 4);
        SPI(0x98+i) = word;
    }
    return launch(1u << 23) || launch(1u << 24);
}

static int init(void)
{
    REG(0x2058706c) |= 3;
    output(LCD_CLK, 53);
    output(LCD_CS, 62);
    output(LCD_D0, 55);
    output(LCD_D1, 54);
    output(LCD_D2, 57);
    output(LCD_D3, 56);
    level(LCD_POWER_N, 0);
    output(LCD_POWER_N, 256);
    level(LCD_RESET, 0);
    output(LCD_RESET, 256);
    delay(20);
    level(LCD_RESET, 1);
    delay(120);
    SPI(0xc) = (3 << 12) | (1 << 6) | 3;
    SPI(0x20) = 0x3e;
    if (send(0x11, 0, 0)) return -1;
    delay(120);
    return send(0x3a, (uint8_t[]){0x55}, 1) ||
           send(0x51, (uint8_t[]){0x90}, 1) || send(0x29, 0, 0);
}

/* A text write replaces the screen. Scale the existing NSK font to
 * 24x24 cells with four pixels of leading. No full frame buffer needed. */
int panel_draw(unsigned rgb, const char *text, unsigned len)
{
    static int ready;
    if (!ready && init()) return -1;
    ready = 1;
    const uint8_t range[] = {0, 0, 1, 223};
    if (send(0x2a, range, 4) || send(0x2b, range, 4)) return -1;
    uint8_t cells[16][18] = {0};
    unsigned row = 0, col = 0;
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
    uint8_t data[64];
    for (unsigned y = 0; y < 480; ++y) {
        for (unsigned x = 0; x < 480; ++x) {
            unsigned pixel = rgb;
            if (text && x >= 24 && x < 456 && y >= 16 && y < 464 && (y-16)%28 < 24) {
                unsigned c = cells[(y-16)/28][(x-24)/24];
                if (fb_font[c][(y-16)%28/3] & (1 << ((x-24)%24/3))) pixel = 0xffff;
            }
            unsigned i = (x % 32) * 2;
            data[i] = pixel >> 8;
            data[i+1] = pixel;
            if (i == 62 && send(y || x > 31 ? 0x3c : 0x2c, data, sizeof(data)))
                return -1;
        }
    }
    return 0;
}
#else
int panel_draw(unsigned rgb, const char *text, unsigned len) { return -ENODEV; }
#endif
