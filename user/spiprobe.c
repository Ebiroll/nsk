/*
 * spiprobe: is anything answering on the Pi 4's SPI0 pins? A wiring check
 * for an Acconeer A121 board (docs/A121.md), with the pins as plain GPIOs:
 * no SPI controller, no library. Stop spi-bcm2835 first or start it again
 * afterwards: this takes its pins.
 *
 *   runio spiprobe [enable gpio] [interrupt gpio]      (default 20 and 16)
 *
 * It raises ENABLE, then clocks the A121's "read register 0" command
 * (30 00 00 00 00 00, what Acconeer's library sends first) slowly, in SPI
 * mode 0, four times: with MISO pulled down and pulled up, and the same
 * with MOSI and MISO exchanged, and then with the four SPI wires in every
 * other order on GPIO8-11. A sensor that answers gives the same bytes
 * whatever the pull; a line nobody drives follows the pull (00 or ff).
 */
#ifdef __USAGE
%C - wiring check for an SPI device on a Raspberry Pi 4's header (an Acconeer A121 board)

runio %C [enable gpio] [interrupt gpio]     (default 20 and 16)
Bit-bangs one read command with MISO pulled down and up, and with MOSI and MISO exchanged.
Takes the SPI pins from spi-bcm2835: "slay spi-bcm2835" and "start spi" afterwards.
#endif
#include <stdio.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/mman.h>
#include <nsk.h>

enum { GPFSEL0 = 0x00 / 4, GPSET0 = 0x1c / 4, GPCLR0 = 0x28 / 4, GPLEV0 = 0x34 / 4, GPPULL0 = 0xe4 / 4 };
static volatile uint32_t *gpio;

static void pin(unsigned n, unsigned function, unsigned pull)   /* 0 in, 1 out; pull 0 none, 1 up, 2 down */
{
    gpio[GPFSEL0 + n / 10] = (gpio[GPFSEL0 + n / 10] & ~(7u << (n % 10 * 3))) | function << (n % 10 * 3);
    gpio[GPPULL0 + n / 16] = (gpio[GPPULL0 + n / 16] & ~(3u << (n % 16 * 2))) | pull << (n % 16 * 2);
}
static void set(unsigned n, int high) { gpio[high ? GPSET0 : GPCLR0] = 1u << n; }
static int get(unsigned n) { return gpio[GPLEV0] >> n & 1; }
static void wait_us(unsigned us) { uint64_t t = ClockTime(); while (ClockTime() - t < us * 1000ull) ; }

static uint8_t in[6];
static void exchange(unsigned cs, unsigned clk, unsigned mosi, unsigned miso, unsigned pull, const char *what)
{
    static const uint8_t out[6] = { 0x30, 0, 0, 0, 0, 0 };
    set(cs, 1);
    set(clk, 0);
    pin(cs, 1, 0);
    pin(clk, 1, 0);
    pin(mosi, 1, 0);
    pin(miso, 0, pull);
    wait_us(2000);
    int idle = get(miso);
    set(cs, 0);
    wait_us(50);
    for (int i = 0; i < 6; i++) {
        uint8_t b = 0;
        for (int bit = 7; bit >= 0; bit--) {
            set(mosi, out[i] >> bit & 1);
            wait_us(10);
            set(clk, 1);                    /* mode 0: both sides take the bit on the rising edge */
            b = (uint8_t)(b << 1 | get(miso));
            wait_us(10);
            set(clk, 0);
        }
        in[i] = b;
    }
    wait_us(50);
    set(cs, 1);
    if (what)
    printf("  %-34s MISO idle %d, in: %02x %02x %02x %02x %02x %02x\n", what, idle,
           in[0], in[1], in[2], in[3], in[4], in[5]);
}

int main(void)
{
    unsigned enable = __nsk_arg[0] ? (unsigned)__nsk_arg[0] : 20, irq = __nsk_arg[1] ? (unsigned)__nsk_arg[1] : 16;
    gpio = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, 0xfe200000ull);
    if ((void *)gpio == MAP_FAILED) {
        printf("spiprobe: cannot map the GPIO registers (runio spiprobe, on a Raspberry Pi 4)\n");
        return 1;
    }
    set(enable, 0);
    pin(enable, 1, 0);
    pin(irq, 0, 2);
    wait_us(20000);
    printf("ENABLE (GPIO%u) low:  INTERRUPT (GPIO%u) reads %d\n", enable, irq, get(irq));
    set(enable, 1);
    wait_us(100000);
    printf("ENABLE high: INTERRUPT reads %d (pulled down)", get(irq));
    pin(irq, 0, 1);
    wait_us(2000);
    printf(", %d (pulled up): %s\n", get(irq), get(irq) ? "nobody drives it low" : "driven low");
    pin(irq, 0, 2);
    printf("command 30 00 00 00 00 00 (read register 0), CS GPIO8, CLK GPIO11:\n");
    exchange(8, 11, 10, 9, 2, "as wired (MISO GPIO9), pull-down");
    exchange(8, 11, 10, 9, 1, "as wired (MISO GPIO9), pull-up");
    exchange(8, 11, 9, 10, 2, "exchanged (MISO GPIO10), pull-down");
    exchange(8, 11, 9, 10, 1, "exchanged (MISO GPIO10), pull-up");
    /* every way the four SPI wires can sit on GPIO8-11: does any give an answer that ignores the pull? */
    static const unsigned pins[4] = { 8, 9, 10, 11 };
    int found = 0;
    for (unsigned c = 0; c < 4; c++)
        for (unsigned k = 0; k < 4; k++)
            for (unsigned o = 0; o < 4; o++) {
                const unsigned i = 6 - c - k - o;
                if (c == k || c == o || k == o)
                    continue;
                uint8_t down[6];
                exchange(pins[c], pins[k], pins[o], pins[i], 2, 0);
                for (int n = 0; n < 6; n++) down[n] = in[n];
                exchange(pins[c], pins[k], pins[o], pins[i], 1, 0);
                int same = 1, plain = 1;
                for (int n = 0; n < 6; n++) {
                    same &= down[n] == in[n];
                    plain &= in[n] == 0 || in[n] == 0xff;
                }
                if (same && !plain) {
                    found = 1;
                    printf("  ANSWER with CS GPIO%u, CLK GPIO%u, MOSI GPIO%u, MISO GPIO%u: %02x %02x %02x %02x %02x %02x\n",
                           pins[c], pins[k], pins[o], pins[i], in[0], in[1], in[2], in[3], in[4], in[5]);
                } else if (same) {
                    printf("  GPIO%u as MISO is held at %d (CS GPIO%u, CLK GPIO%u, MOSI GPIO%u)\n",
                           pins[i], in[0] & 1, pins[c], pins[k], pins[o]);
                }
            }
    if (!found)
        printf("All 24 ways to assign CS, CLK, MOSI, MISO to GPIO8-11 tried: no answer.\n");
    set(enable, 0);
    for (unsigned n = 8; n <= 11; n++)
        pin(n, 0, 2);
    printf("A sensor's answer is the same with either pull. 00 with pull-down and ff with pull-up: the line is open.\n");
    return 0;
}
