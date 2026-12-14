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
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <nsk.h>
#include "neutrino.h"
#include "header40.h"

int main(void)
{
    static char line[256];
    static struct h40 h;
    char *words[24];
    int n = 0, show = 0, cols = 0;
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
    else
        h40_print(&h);
    return 0;
}
