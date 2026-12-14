/*
 * jtag: the CPU debug port (SWD/JTAG) for an external debugger. Built per
 * board (the only user program that sees boards/<board>.h); the shell's
 * "jtag" command runs it with I/O privilege.
 *
 *   arg0 = 0 status, 1 on, 2 off, 3 show (a picture of where the pins are,
 *          for a terminal with the kitty graphics protocol; header40.h)
 *
 * ROCK 5B (RK3588): SWD shares the SD card slot's pins. With the force_jtag
 * bit set (SYS_GRF_SOC_CON6 bit 14, at 0xfd58c318), the SoC switches those
 * pins from the SD controller to SWD while no card is in the slot (card
 * detect high). Mainline U-Boot clears the bit (CONFIG_ROCKCHIP_DISABLE_FORCE_JTAG)
 * so that SD cards work; "jtag on" sets it again. NSK runs from RAM, so the
 * boot card can be pulled once NSK is up (/sd is then gone).
 * Addresses: U-Boot grf_rk3588.h (SYS_GRF_BASE, soc_con[6]) and rk3588.c
 * (SYS_GRF_FORCE_JTAG BIT(14)); Linux rk3588-base.dtsi (sys_grf: syscon@fd58c000).
 *
 * Raspberry Pi 4 (BCM2711): JTAG only, there is no SWD on this SoC. The
 * port is GPIO 22-27 in their ALT4 function, which is what the firmware's
 * enable_jtag_gpio=1 in config.txt selects at boot. That line is needed:
 * the firmware also enables the debug port, and without it the pins alone
 * give no TAP (tested with a Black Magic Probe). It leaves the pins pulled
 * down, though, so "jtag on" selects them again (GPFSEL2) with pull-ups on
 * TRST and TMS, so that an adapter that drives neither leaves the TAP out of
 * reset and idle (gpio=22,27=pu in config.txt does the same at boot); "jtag
 * off" gives the pins back as inputs with their reset pulls (down).
 * Registers: BCM2711 ARM Peripherals, GPIO at 0x7e200000 (0xfe200000 in the
 * low peripheral mode the firmware leaves): GPFSEL2 0x08, three bits per pin,
 * ALT4 = 011; GPIO_PUP_PDN_CNTRL_REG1 0xe8 for GPIO 16-31, two bits per
 * pin, 00 none, 01 up, 10 down. Pin numbers: OpenOCD's board/rpi4b.cfg.
 *
 * Raspberry Pi 5: the firmware sets the debug port up, from config.txt
 * (enable_jtag_gpio=1); it cannot be switched on later from here.
 */
#ifdef __USAGE
%C - the CPU debug port (SWD/JTAG) for an external debugger

The shell's command: jtag [on|off|show]
Without on/off: the state now, and which pins to connect.
show: the same, with a picture of the 40-pin header and the pins marked
  (Raspberry Pi; a terminal with the kitty graphics protocol).
ROCK 5B: "jtag on" gives the SD slot's pins to SWD while no card is in.
Raspberry Pi 4: "jtag on" puts JTAG (no SWD on this SoC) on GPIO 22-27 of
  the 40-pin header; "jtag off" makes them plain inputs again.
Raspberry Pi 5: set up by the firmware (enable_jtag_gpio=1 in config.txt).
#endif
#include <stdio.h>
#include <stdint.h>
#include <sys/mman.h>
#include <nsk.h>
#include "neutrino.h"
#if defined(BOARD_rpi4) || defined(BOARD_rpi5)
#include "header40.h"
#endif

int main(void)
{
    long op = (long)__nsk_arg[0];

#if defined(BOARD_rock5b)
    enum { SYS_GRF = 0xfd58c000, SOC_CON6 = 0x318, FORCE_JTAG = 1u << 14 };
    volatile uint32_t *grf = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, SYS_GRF);
    if ((void *)grf == MAP_FAILED) {
        printf("jtag: cannot map the system GRF\n");
        return 1;
    }
    if (op == 3)
        printf("jtag: no picture for this board; the pins are on the SD slot (below)\n");
    if (op == 1)
        grf[SOC_CON6 / 4] = FORCE_JTAG << 16 | FORCE_JTAG;      /* high half: which bits to write */
    else if (op == 2)
        grf[SOC_CON6 / 4] = FORCE_JTAG << 16;
    uint32_t con6 = grf[SOC_CON6 / 4];
    printf("jtag: SYS_GRF_SOC_CON6 %08x: force_jtag %s\n", con6, con6 & FORCE_JTAG ? "ON" : "off");
    if (con6 & FORCE_JTAG) {
        printf("  SWD is on the SD slot's pins while no card is in it. Pull the card (NSK runs\n");
        printf("  from RAM; /sd goes away) and plug in an SD breakout:\n");
        printf("    SD contact 1 (DAT2) = SWCLK (JTAG_TCK_M0)\n");
        printf("    SD contact 2 (DAT3) = SWDIO (JTAG_TMS_M0)\n");
        printf("    GND from the 40-pin header (pin 6). The pins are 3.3 V.\n");
        printf("  A card put back in takes the pins for the SD controller again.\n");
    } else {
        printf("  the SD slot is an SD slot only. \"jtag on\" to let it carry SWD when empty.\n");
    }
    fflush(stdout);
    return 0;
#elif defined(BOARD_rpi4)
    enum { GPFSEL2 = 0x08 / 4, PULL1 = 0xe8 / 4, FIRST = 22, LAST = 27, ALT4 = 3 };
    /* pin's pull: 0 none, 1 up, 2 down. Up on TRST and TMS (see above). */
    static const unsigned pull_on[6] = { 1, 0, 0, 0, 0, 1 };
    /* optional: the adapter works without the wire (TRST then has to be pulled up, RTCK is for adaptive clocking) */
    static const struct { const char *name, *what; int header, optional; } pins[6] = {
        { "TRST", "test reset, active low", 15, 1 },
        { "RTCK", "returned clock (adaptive clocking)", 16, 1 },
        { "TDO", "data out of the Pi", 18, 0 },
        { "TCK", "clock", 22, 0 },
        { "TDI", "data into the Pi", 37, 0 },
        { "TMS", "mode select", 13, 0 },
    };
    volatile uint32_t *gpio = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0,
                                                 PERIPH_BASE + 0x200000);
    if ((void *)gpio == MAP_FAILED) {
        printf("jtag: cannot map the GPIO registers\n");
        return 1;
    }
    if (op == 1 || op == 2) {
        uint32_t fsel = gpio[GPFSEL2], pull = gpio[PULL1];
        for (int g = FIRST; g <= LAST; g++) {
            const unsigned f = (unsigned)(g - 20) * 3, u = (unsigned)(g - 16) * 2;
            fsel = (fsel & ~(7u << f)) | (op == 1 ? (unsigned)ALT4 << f : 0);
            pull = (pull & ~(3u << u)) | (op == 1 ? pull_on[g - FIRST] : 2u) << u;
        }
        gpio[PULL1] = pull;                     /* the pulls first, so TRST never floats low */
        gpio[GPFSEL2] = fsel;
    }
    const uint32_t fsel = gpio[GPFSEL2], pull = gpio[PULL1];
    int alt4 = 0;
    for (int g = FIRST; g <= LAST; g++)
        alt4 += ((fsel >> ((g - 20) * 3)) & 7) == ALT4;
    if (op == 3) {
        /* the header with the six JTAG pins marked, named as JTAG whether on or not */
        static struct h40 h;
        h40_init(&h);
        h40_read_pi4(&h, gpio);
        for (int p = 1; p <= 40; p++)
            if (h40_gpio[p] >= FIRST && h40_gpio[p] <= LAST) {
                h.pin[p].func = bcm2711_alt[h40_gpio[p]][4];
                h.pin[p].cls = C_JTAG;
                h.pin[p].mark = pins[h40_gpio[p] - FIRST].optional ? 2 : 1;
                h.any_mark = 1;
            }
        /* and besides: ground, and 3.3 V as a reference for the adapters that sense it */
        h.pin[1].text = "VTref 3.3V";
        h.pin[20].text = "GND";
        h.pin[1].mark = 2;
        h.pin[20].mark = 1;
        h.title = "Raspberry Pi 4: JTAG pins (no SWD)";
        h.note = alt4 == 6 ? "JTAG is ON. Red: connect (TMS TDO TCK TDI GND). X: optional (TRST RTCK VTref)."
                           : "JTAG is OFF (\"jtag on\"). Red: connect (TMS TDO TCK TDI GND). X: optional.";
        h40_draw(&h, 0);
    }
    printf("jtag: Raspberry Pi 4, GPIO 22-27 %s (GPFSEL2 %08x, pulls %08x)\n",
           alt4 == 6 ? "are JTAG (ALT4): ON" : alt4 ? "are partly JTAG" : "are not JTAG: off", fsel, pull);
    if (alt4 != 6) {
        printf("  \"jtag on\" switches the port on. The Pi 4 has JTAG only, no SWD.\n");
        fflush(stdout);
        return 0;
    }
    static const char *const pull_name[4] = { "none", "up", "down", "?" };
    printf("  JTAG only: the BCM2711 has no SWD. On the 40-pin header, 3.3 V levels:\n");
    printf("    signal  GPIO  pin  pull  wire\n");
    for (int g = FIRST; g <= LAST; g++)
        printf("    %-6s  %4d  %3d  %-5s %-9s %s\n", pins[g - FIRST].name, g, pins[g - FIRST].header,
               pull_name[(pull >> ((g - 16) * 2)) & 3], pins[g - FIRST].optional ? "optional" : "needed",
               pins[g - FIRST].what);
    if (((pull >> ((FIRST - 16) * 2)) & 3) != 1)
        printf("  TRST is not pulled up: the TAP stays in reset unless the adapter drives TRST.\n"
               "  (enable_jtag_gpio=1 leaves the pulls down.) \"jtag on\" pulls TRST and TMS up.\n");
    printf("    GND           20        needed    (or 6, 9, 14, 25, 30, 34, 39)\n");
    printf("    VTref 3.3 V    1        optional  (or 17) only for an adapter that senses the target's\n");
    printf("                                      voltage (J-Link, buffered FT2232H); not a supply\n");
    printf("  Five wires are enough: TMS, TDO, TCK, TDI and GND.\n");
    printf("    TRST may stay open if it is pulled up (\"jtag on\" does that): the TAP is then\n");
    printf("    reset over TMS. RTCK is only for adaptive clocking; a fixed clock needs none.\n");
    printf("  No system reset line. OpenOCD: reset_config trst_only with TRST wired, else none.\n");
    printf("  On the PC, e.g.\n");
    printf("    openocd -f interface/<your adapter>.cfg -f board/rpi4b.cfg\n");
    printf("  then gdb: target extended-remote :3333 (one gdb port per core, 3333-3336).\n");
    printf("  Needs enable_jtag_gpio=1 in config.txt at boot: the firmware also enables the\n");
    printf("  debug port, the pins alone give no TAP. \"jtag off\" gives the pins back.\n");
    fflush(stdout);
    return 0;
#elif defined(BOARD_rpi5)
    (void)op;
    printf("jtag: on the Raspberry Pi 5 the firmware sets the debug port up at boot; NSK cannot\n");
    printf("  switch it on later. Add this line to config.txt on the card, in [all] or before\n");
    printf("  the first [pi..] section, and reboot:\n");
    printf("    enable_jtag_gpio=1\n");
    if (op == 3) {
        static struct h40 h;
        h40_init(&h);
        h.title = "Raspberry Pi 5: no SWD on this header";
        h.note = "See the text below: a 3-pin connector between the HDMI ports.";
        h40_draw(&h, 0);
    }
    printf("  Pi 5: SWD (no JTAG). Sources disagree on the connector: SEGGER's Pi 5 page puts\n");
    printf("  SWCLK/GND/SWDIO on the 3-pin JST between the HDMI ports, which the Raspberry Pi\n");
    printf("  documents as the debug UART (UART10, this console). Check before relying on it.\n");
    printf("  OpenOCD: transport swd, DAP id 0x2ba00477, core 0 debug 0x80010000 CTI 0x80020000\n");
    printf("  (each next core +0x100000).\n");
    fflush(stdout);
    return 0;
#else
    (void)op;
    printf("jtag: nothing to switch on this board\n");
    fflush(stdout);
    return 0;
#endif
}
