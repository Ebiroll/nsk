/* ESP32-S31 octal PSRAM. Register definitions and timing references:
 * ESP-IDF soc/esp32s31, AP Memory APS256XXN and Espressif S31 SPL.
 * Run on hart 0 from internal RAM before releasing the second hart. */
#include "kernel.h"

#define REG(a) (*(volatile uint32_t *)(a))
#define BIT(n) (1u << (n))
#define MSPI2(off) REG(0x20502000 + (off))  /* cache/AXI */
#define MSPI3(off) REG(0x20503000 + (off))  /* user transactions */
#define PLL REG(0x20587174)
#define CLOCK REG(0x20587068)
#define PAGE 65536u

void rv_psram_access(void)
{
    /* Per-hart PMA7, 64 MiB NAPOT window, read, write and execute. */
    __asm__ volatile("csrw 0xbd7, %0; csrw 0xbc7, %1"
                     :: "r"(0x147fffff), "r"(0xc000001d) : "memory");
}

unsigned rv_psram_bytes;

#define CACHE(rom, map, p, n) ((int (*)(unsigned, const void *, unsigned))(rom))(map, p, n)

/* Code was written to PSRAM: from the data cache to memory, and out of
 * both instruction caches. Each hart runs fence.i in arch_switch(). */
void rv_sync_code(const void *p, unsigned n)
{
    uintptr_t start = (uintptr_t)p & ~63u, end = ((uintptr_t)p + n + 63) & ~63u;
    uint64_t flags = irq_save();
    kernel_lock();
    CACHE(0x2f8005f0, BIT(4), (void *)start, end - start);
    CACHE(0x2f8005e8, BIT(0) | BIT(1), (void *)start, end - start);
    kernel_unlock();
    irq_restore(flags);
}

static int power_on(void)
{
    /* Integrated 1.8 V rail, followed by the 500 MHz MSPI PLL. */
    REG(0x20704218) = (REG(0x20704218) & ~0x3f9u) | (6 << 6) | (5 << 3);
    REG(0x207041e8) |= BIT(31);
    REG(0x207040f4) |= BIT(19) | BIT(23) | BIT(27) | BIT(22);
    REG(0x207040f4) |= BIT(26) | BIT(30);
    REG(0x20589000) |= BIT(31);
    REG(0x2070401c) |= 0x5dc00000;
    REG(0x2010f018) |= BIT(2);    /* analog I2C master clock */
    PLL &= ~BIT(9);
    REG(0x20701054) = (REG(0x20701054) & ~(31u << 3)) | (24 << 3);
    for (unsigned i = 0; !(PLL & BIT(8)); ++i)
        if (i == 100000)
            return -1;
    PLL |= BIT(9);
    CLOCK |= BIT(7) | BIT(0);
    CLOCK |= BIT(2) | BIT(1);
    CLOCK &= ~(BIT(2) | BIT(1));
    CLOCK = (CLOCK & ~(3u << 5)) | BIT(5);
    for (uintptr_t pin = 0x2058401c; pin <= 0x20584044; pin += 4)
        REG(pin) = (REG(pin) & ~(7u << 12)) | (2 << 12);
    REG(0x2058403c) |= 1;      /* DQS */
    return 0;
}

#ifndef ESP32SIM_RAW_PSRAM
/* Mode register transfer over CS1, octal DDR, 32 address bits. */
static int mode(unsigned reg, int value)
{
    int read = value < 0;
    MSPI3(0x04) = reg;
    MSPI3(0x18) = read ? 0xf0000000 : 0xc8000000;
    MSPI3(0x1c) = (31u << 26) | (read ? 15 : 0);
    MSPI3(0x20) = 0xf0000000 | (read ? 0x4040 : 0xc0c0);
    MSPI3(0x24) = read ? 0 : 15;
    MSPI3(0x28) = read ? 15 : 0;
    MSPI3(0x58) = read ? 0 : (unsigned)value;
    MSPI3(0x34) = (MSPI3(0x34) & ~3u) | 1;
    MSPI3(0) = BIT(18);
    for (unsigned i = 0; MSPI3(0) & BIT(18); ++i)
        if (i == 100000)
            return -1;
    MSPI3(0x34) = (MSPI3(0x34) & ~3u) | 2;
    return MSPI3(0x58) & 255;
}

static unsigned configure_die(void)
{
    static const unsigned char mib[8] = {0, 4, 0, 8, 0, 16, 64, 32};
    MSPI3(8) = (MSPI3(8) & ~0x01904ff0u) | 0x2270;
    MSPI3(0xd4) = (MSPI3(0xd4) & ~BIT(4)) | 1;
    MSPI3(0x3c) |= 2;
    int density = mode(2, -1);
    kprintf("PSRAM MR2 %x\n", density);
    if (density <= 0 || density == 255 || !mib[density & 7])
        return 0;
    int refresh = mode(4, -1);
    if (refresh < 0 || mode(0, 0x38) < 0 || mode(4, (refresh & 31) | 0x60) < 0 ||
        mode(8, 0x0b) < 0)
        return 0;
    return mib[density & 7] << 20;
}

#endif

unsigned rv_psram_init(void)
{
    rv_psram_access();
    if (power_on())
        return 0;
    REG(0x20587038) |= BIT(1) | BIT(4) | BIT(7) | BIT(10);
    /* 125 MHz, CS setup/hold four clocks, split on 2 KiB boundaries. */
    MSPI2(0x1a0) = BIT(31) | (2 << 25) | (3 << 7) | (3 << 2) | 3;
    MSPI2(0x174) |= 3 << 18;
    MSPI2(0x50) = MSPI3(0x14) = 0x30103;
    MSPI2(0x190) |= BIT(5);
    MSPI2(0x180) |= BIT(5);
#ifdef ESP32SIM_RAW_PSRAM
    /* esp32sim 0.4.0 supplies memory backing without a mode-register die. */
    unsigned bytes = 16u << 20;
#else
    unsigned bytes = configure_die();
#endif
    if (!bytes)
        return 0;

    /* Synchronous read/write with 34/16 dummy edges and octal data. */
    MSPI2(0x48) = 0xf0000000;
    MSPI2(0x4c) = 0xf0008080;
    MSPI2(0x40) = (15 << 22) | (3 << 20) | (31 << 14) | (33 << 6) | 0x39;
    MSPI2(0x44) = (MSPI2(0x44) & ~(3u << 26)) | (15 << 18) | BIT(23);
    MSPI2(0xd8) = 3;
    MSPI2(0x3c) = (MSPI2(0x3c) & ~BIT(31)) | 1;
    MSPI2(0x0c) |= BIT(25) | BIT(26);

    /* ROM cache functions. The instruction caches share the MMU table. */
    ((void (*)(void))0x2f8006ac)();
    MSPI2(0x384) &= ~(3u << 3);
    for (unsigned i = 0; i < 1024; ++i) {
        MSPI2(0x380) = i;
        MSPI2(0x37c) = i < bytes / PAGE ? 0xc00 | i : 0;
    }
    ((int (*)(unsigned))0x2f8005f8)(BIT(4));
    ((void (*)(unsigned))0x2f8006b0)(0);
    ((int (*)(unsigned))0x2f8005f8)(BIT(0) | BIT(1));
    ((void (*)(unsigned))0x2f800690)(0);
    ((void (*)(unsigned))0x2f8006a0)(0);
    __asm__ volatile("fence rw, rw" ::: "memory");

    /* Write all tags before checking any, to catch aliased pages. */
    volatile unsigned *ram = (void *)PSRAM_BASE;
    for (unsigned off = 0; off < bytes; off += PAGE) {
        ram[off / 4] = off ^ 0x55aa55aa;
        ram[(off + PAGE) / 4 - 1] = ~off;
    }
    for (unsigned off = 0; off < bytes; off += PAGE)
        if (ram[off / 4] != (off ^ 0x55aa55aa) || ram[(off + PAGE) / 4 - 1] != ~off)
            return 0;
    return bytes;
}
