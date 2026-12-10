/*
 * rp1diag: why the Pi 5's RP1 chip did not answer, and the repairs Linux
 * would make. init runs it (with I/O privilege) when the probe of the
 * Ethernet MAC at 0x1f_0010_0000 fails, then probes again.
 *
 * It prints what the firmware left in the BCM2712's PCIe controller for RP1
 * (the link, the bus numbers, outbound window 0) and RP1's own configuration
 * space (IDs, command register, BARs), then where the CPU should see RP1's
 * BAR1 and whether RP1 answers there. Every line is flushed before the next
 * access, so if one faults, the last line says which.
 *
 * Repairs: the firmware (2025/08) scans PCIe but leaves the root port's bus
 * numbers at 0, so no configuration request reaches RP1; this sets primary 0,
 * secondary and subordinate 1, as Linux does. It also turns memory decoding
 * and bus mastering on, in the root port and in RP1, if they are off.
 *
 * arg0 = the address init probed (only printed).
 */
#ifdef __USAGE
%C - Raspberry Pi 5: why RP1 does not answer, with Linux's repairs

runio %C [address probed]
Prints the PCIe controller's state and RP1's configuration space.
#endif
#include <stdio.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/mman.h>
#include <nsk.h>
#include "neutrino.h"

#define RC_BASE             0x1000120000UL
#define RC_CFG_COMMAND      0x04
#define RC_CFG_BUSES        0x18
#define RC_CFG_MEM_WINDOW   0x20        /* bridge memory base/limit */
#define RC_WIN0_PCI_LO      0x400c
#define RC_WIN0_PCI_HI      0x4010
#define RC_STATUS           0x4068      /* bit 4 PHY link up, bit 5 data link active, bit 7 root complex */
#define RC_WIN0_BASE_LIMIT  0x4070
#define RC_WIN0_BASE_HI     0x4080
#define RC_WIN0_LIMIT_HI    0x4084
#define RC_EXT_CFG_DATA     0x8000
#define RC_EXT_CFG_INDEX    0x9000
#define GEM_OFF             0x100000    /* the Ethernet MAC in RP1's BAR1 */
#define GEM_MID             0xfc        /* module ID register */
#define RP1_CHIP_ID         0x20001927u /* SYSINFO at the start of BAR1, as the firmware log shows */

static volatile uint32_t *rc;

static void say(const char *s) { printf("rp1diag: %s\n", s); fflush(stdout); }

static uint32_t cfg_rd(uint32_t index, uint32_t reg)
{
    rc[RC_EXT_CFG_INDEX / 4] = index;
    return rc[(RC_EXT_CFG_DATA + (reg & 0xffc)) / 4];
}

static void cfg_wr(uint32_t index, uint32_t reg, uint32_t v)
{
    rc[RC_EXT_CFG_INDEX / 4] = index;
    rc[(RC_EXT_CFG_DATA + (reg & 0xffc)) / 4] = v;
}

static uint32_t read_at(uint64_t phys)
{
    volatile uint32_t *p = mmap_device_memory(0, 0x1000, PROT_READ | PROT_NOCACHE, 0, phys & ~0xfffUL);
    if ((void *)p == MAP_FAILED)
        return 0xbad0bad0u;
    return p[(phys & 0xfff) / 4];
}

int main(void)
{
    printf("rp1diag: init probed 0x%lx\n", (unsigned long)__nsk_arg[0]);
    say("reading the PCIe controller at 0x1000120000");
    rc = mmap_device_memory(0, 0xa000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, RC_BASE);
    if ((void *)rc == MAP_FAILED) {
        say("cannot map the PCIe controller");
        return 1;
    }
    uint32_t st = rc[RC_STATUS / 4], buses = rc[RC_CFG_BUSES / 4], rccmd = rc[RC_CFG_COMMAND / 4];
    printf("rp1diag: status %08x: phy link %s, data link %s, %s\n", st,
           st & 0x10 ? "up" : "DOWN", st & 0x20 ? "active" : "INACTIVE",
           st & 0x80 ? "root complex" : "NOT root complex");
    uint32_t bl = rc[RC_WIN0_BASE_LIMIT / 4];
    uint64_t win_cpu = (uint64_t)(rc[RC_WIN0_BASE_HI / 4] & 0xff) << 32 | (uint64_t)((bl & 0xfff0) >> 4) << 20;
    uint64_t win_end = (uint64_t)(rc[RC_WIN0_LIMIT_HI / 4] & 0xff) << 32 | (uint64_t)(bl >> 20) << 20 | 0xfffff;
    uint64_t win_pci = (uint64_t)rc[RC_WIN0_PCI_HI / 4] << 32 | rc[RC_WIN0_PCI_LO / 4];
    printf("rp1diag: root port: command %08x, buses %08x (secondary %u), memory window %08x\n",
           rccmd, buses, (buses >> 8) & 0xff, rc[RC_CFG_MEM_WINDOW / 4]);
    printf("rp1diag: outbound window 0: CPU 0x%lx-0x%lx -> PCI 0x%lx\n",
           (unsigned long)win_cpu, (unsigned long)win_end, (unsigned long)win_pci);
    fflush(stdout);

    if (!(st & 0x20)) {
        say("the link is down: the firmware reset PCIe (is pciex4_reset=0 in config.txt?)");
        return 2;
    }
    uint32_t bus = (buses >> 8) & 0xff;
    if (!bus) {
        say("repair: root port bus numbers set to primary 0, secondary 1, subordinate 1");
        rc[RC_CFG_BUSES / 4] = (buses & 0xff000000u) | 0x00010100u;
        bus = 1;
    }
    if ((rccmd & 6) != 6) {
        say("repair: memory decoding and bus mastering on in the root port");
        rc[RC_CFG_COMMAND / 4] = rccmd | 6;
    }
    uint32_t index = bus << 20;
    say("reading RP1's configuration space");
    uint32_t id = cfg_rd(index, 0), cmd = cfg_rd(index, 4);
    uint32_t bar0 = cfg_rd(index, 0x10), bar1 = cfg_rd(index, 0x14), bar2 = cfg_rd(index, 0x18);
    printf("rp1diag: id %08x (RP1 is 00011de4), command %08x (memory %s, bus master %s)\n",
           id, cmd, cmd & 2 ? "on" : "OFF", cmd & 4 ? "on" : "off");
    printf("rp1diag: BAR0 %08x BAR1 %08x BAR2 %08x\n", bar0, bar1, bar2);
    fflush(stdout);
    if (id != 0x00011de4u)
        return 3;
    if ((cmd & 6) != 6) {
        say("repair: memory decoding and bus mastering on in RP1");
        cfg_wr(index, 4, (cmd & 0xffff) | 6);
        printf("rp1diag: RP1 command now %08x\n", cfg_rd(index, 4));
        fflush(stdout);
    }

    uint32_t b1 = bar1 & ~0xfu;
    if (b1 < win_pci || !win_cpu) {
        say("BAR1 is not inside outbound window 0");
        return 4;
    }
    uint64_t gem = win_cpu + (b1 - win_pci) + GEM_OFF;
    uint64_t bar1_cpu = win_cpu + (b1 - win_pci);
    printf("rp1diag: so RP1's BAR1 is at CPU 0x%lx and the MAC at 0x%lx (NSK expects 0x1f00100000)\n",
           (unsigned long)bar1_cpu, (unsigned long)gem);
    fflush(stdout);
    say("reading RP1's chip ID and the MAC's module ID there");
    uint32_t chip = read_at(bar1_cpu);
    printf("rp1diag: chip ID %08x (expected %08x), MAC module ID %08x\n", chip, RP1_CHIP_ID, read_at(gem + GEM_MID));
    fflush(stdout);
    if (gem != 0x1f00100000UL)
        say("the MAC is not where NSK looks: GEM_BASE in boards/rpi5.h must change");
    return chip == RP1_CHIP_ID ? 0 : 5;
}
