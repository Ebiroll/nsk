/*
 * gpio: the 40-pin header of a Raspberry Pi: every pin, and what it is now
 * (input, output or which alternate function, its pull and level), read
 * from the GPIO registers. As a table, or as a picture of the header in a
 * terminal with the kitty graphics protocol, with the pins asked about
 * marked. Built per board (header40.h); the shell's "gpio" runs it with
 * I/O privilege. It only reads: nothing is switched.
 */
#ifdef __USAGE
%C - the 40-pin header: every pin and what it is now; a picture in a kitty terminal

gpio [show] [jtag|uart|i2c|spi|pwm|pcm|<GPIO number>...] [--cols <n>]
    (nothing)  a table of the 40 pins: function now, pull, level
    show       the header as a picture (kitty, Ghostty, WezTerm); the pins
               named after it are marked, e.g. "gpio show uart" or
               "gpio show 22 23"
    --cols     the picture's width in terminal cells (default: its own size)
Raspberry Pi 4: functions read from the BCM2711's registers.
Raspberry Pi 5: the pins only; RP1's function registers are not read yet.
"jtag show" draws the debug port's pins.
gpio show spi-pins   where to connect an SPI device ("spi show"), whether SPI is on or not
gpio show radar      where to connect an Acconeer A121 board ("spi show radar"; docs/A121.md)
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <nsk.h>
#include "neutrino.h"
#include "header40.h"

/* Where to connect: fixed pins, marked and named whatever the pins are set to now. */
struct wire { int pin, cls; const char *text; };
static const struct wire spi_wires[] = {
    { 19, C_SPI, "MOSI GPIO10" }, { 21, C_SPI, "MISO GPIO9" }, { 23, C_SPI, "SCLK GPIO11" },
    { 24, C_SPI, "CE0 dev0 GPIO8" }, { 26, C_SPI, "CE1 dev1 GPIO7" }, { 25, C_GND, "GND" }, { 0, 0, 0 },
};
static const struct wire radar_wires[] = {      /* a121_nsk.c's pins; the names are the LILYGO T-Radar's pads */
    { 17, C_3V3, "radar 3V3" }, { 19, C_SPI, "radar MOSI" }, { 21, C_SPI, "radar MISO" },
    { 23, C_SPI, "radar CLK" }, { 24, C_SPI, "radar CS" }, { 36, C_IN, "radar INTERRUPT" },
    { 38, C_OUT, "radar ENABLE" }, { 39, C_GND, "radar GND" }, { 0, 0, 0 },
};

static void wires(struct h40 *h, const struct wire *w, const char *title, const char *note)
{
    printf("%s\n", title);
    for (; w->pin; w++) {
        h->pin[w->pin].text = w->text;
        h->pin[w->pin].cls = w->cls;
        h->pin[w->pin].mark = 1;
        if (h40_gpio[w->pin] >= 0)
            printf("  pin %2d  %-16s GPIO%d\n", w->pin, w->text, h40_gpio[w->pin]);
        else
            printf("  pin %2d  %s\n", w->pin, w->text);
    }
    printf("%s\n", note);
    h->any_mark = 1;
    h->title = title;
    h->note = note;
}

int main(void)
{
    static char line[256];
    static struct h40 h;
    char *words[24];
    int n = 0, show = 0, cols = 0, text = 1;
    if (nsk_cmdline(line, sizeof(line)) < 0)
        line[0] = 0;
    for (char *w = strtok(line, " \t"); w && n < 24; w = strtok(0, " \t"))
        words[n++] = w;

    h40_init(&h);
#if defined(BOARD_rpi4)
    volatile uint32_t *gpio = h40_map_pi4();
    if (!gpio) {
        printf("gpio: cannot map the GPIO registers (start it with runio)\n");
        return 1;
    }
    h40_read_pi4(&h, gpio);
    h.title = "Raspberry Pi 4: the 40-pin header now";
#elif defined(BOARD_rpi5)
    h.title = "Raspberry Pi 5: the 40-pin header";
    h.note = "What each pin is now is not read on the Pi 5 yet (RP1).";
#else
    printf("gpio: this board has no Raspberry Pi header table\n");
    return 1;
#endif

    for (int i = 1; i < n; i++) {
        const char *w = words[i];
        int cls = !strcmp(w, "jtag") ? C_JTAG : !strcmp(w, "uart") ? C_UART : !strcmp(w, "i2c") ? C_I2C :
                  !strcmp(w, "spi") ? C_SPI : !strcmp(w, "pwm") ? C_PWM : !strcmp(w, "pcm") ? C_PCM : -1;
        if (!strcmp(w, "show")) {
            show = 1;
        } else if (!strcmp(w, "spi-pins")) {
            wires(&h, spi_wires, "SPI0 on the 40-pin header (start spi)",
                  "dev0 uses CE0, dev1 CE1. None of these is a JTAG pin (GPIO22-27).");
            text = 0;
        } else if (!strcmp(w, "radar")) {
            wires(&h, radar_wires, "Acconeer A121 board (LILYGO T-Radar) on SPI0",
                  "8 wires. No JTAG pin (GPIO22-27) is used. Check the board takes 3.3 V signals.");
            text = 0;
        } else if (!strcmp(w, "--cols") && i + 1 < n) {
            cols = atoi(words[++i]);
        } else if (cls >= 0 || (*w >= '0' && *w <= '9')) {
            const int g = cls < 0 ? atoi(w) : -1;
            int found = 0;
            for (int p = 1; p <= 40; p++)
                if (h40_gpio[p] >= 0 && (cls >= 0 ? h.pin[p].cls == cls : h40_gpio[p] == g))
                    h.pin[p].mark = found = 1;
            if (!found)
                printf("gpio: no pin of the header is %s %s now\n", cls >= 0 ? "set to" : "GPIO", w);
            h.any_mark |= found;
        } else {
            printf("usage: gpio [show] [jtag|uart|i2c|spi|pwm|pcm|<GPIO number>...] [--cols <n>]\n");
            return 2;
        }
    }
    if (show)
        h40_draw(&h, cols);
    else if (text)
        h40_print(&h);
    return 0;
}
