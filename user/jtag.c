/*
 * jtag: the CPU debug port (SWD/JTAG) for an external debugger. Built per
 * board (the only user program that sees boards/<board>.h); the shell's
 * "jtag" command runs it with I/O privilege.
 *
 *   arg0 = 0 status, 1 on, 2 off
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
 * Raspberry Pi 4 / 5: the firmware sets the debug port up, from config.txt
 * (enable_jtag_gpio=1); it cannot be switched on later from here.
 */
#ifdef __USAGE
%C - the CPU debug port (SWD/JTAG) for an external debugger

The shell's command: jtag [on|off]
ROCK 5B: "jtag on" gives the SD slot's pins to SWD while no card is in.
Raspberry Pi: set up by the firmware (enable_jtag_gpio=1 in config.txt).
#endif
#include <stdio.h>
#include <stdint.h>
#include <sys/mman.h>
#include <nsk.h>
#include "neutrino.h"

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
#elif defined(BOARD_rpi4) || defined(BOARD_rpi5)
    (void)op;
    printf("jtag: on the Raspberry Pi the firmware sets the debug port up at boot; NSK cannot\n");
    printf("  switch it on later. Add this line to config.txt on the card, in [all] or before\n");
    printf("  the first [pi..] section, and reboot:\n");
    printf("    enable_jtag_gpio=1\n");
#if defined(BOARD_rpi4)
    printf("  Pi 4: JTAG on the 40-pin header, ALT4 of GPIO 22-27:\n");
    printf("    GPIO22 TRST (pin 15), GPIO23 RTCK (16), GPIO24 TDO (18),\n");
    printf("    GPIO25 TCK (22), GPIO26 TDI (37), GPIO27 TMS (13), GND e.g. pin 20.\n");
#else
    printf("  Pi 5: SWD (no JTAG). Sources disagree on the connector: SEGGER's Pi 5 page puts\n");
    printf("  SWCLK/GND/SWDIO on the 3-pin JST between the HDMI ports, which the Raspberry Pi\n");
    printf("  documents as the debug UART (UART10, this console). Check before relying on it.\n");
    printf("  OpenOCD: transport swd, DAP id 0x2ba00477, core 0 debug 0x80010000 CTI 0x80020000\n");
    printf("  (each next core +0x100000).\n");
#endif
    fflush(stdout);
    return 0;
#else
    (void)op;
    printf("jtag: nothing to switch on this board\n");
    fflush(stdout);
    return 0;
#endif
}
