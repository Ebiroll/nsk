#include "kernel.h"

#ifdef SD_SLOT0
#include "ff.h"
#include "diskio.h"

/* DesignWare SD host, slot 0, 1-bit SD bus. A single IDMAC descriptor
 * and bounce buffer in HP SRAM keep all PSRAM out of the DMA path.
 * Only the shell thread calls FatFs (static LFN workspace). */
#define REG(a) (*(volatile uint32_t *)(a))
#define SD(off) REG(0x20342000 + (off))
#define BIT(n) (1u << (n))
#define RESPONSE BIT(6)
#define SHORT (RESPONSE | BIT(8))
#define LONG (SHORT | BIT(7))
#define DATA BIT(9)
static _Alignas(64) volatile uint32_t desc[4];
static _Alignas(64) uint8_t sector[512];
static FATFS volume;
static int mounted, initialized, high_capacity;

static int wait_clear(unsigned reg, unsigned mask)
{
    uint64_t end = ClockTime() + 500000000;
    while (SD(reg) & mask)
        if (ClockTime() >= end) { kprintf("timeout %x %x\n", reg, SD(reg)); return -1; }
    return 0;
}

static int command(unsigned cmd, unsigned arg, unsigned flags)
{
    if (wait_clear(0x2c, BIT(31))) return -1;
    SD(0x44) = 0xffffffff;
    SD(0x28) = arg;
    SD(0x2c) = BIT(31) | BIT(13) | flags | cmd;
    if (flags & BIT(21)) return wait_clear(0x2c, BIT(31));
    uint64_t end = ClockTime() + 1000000000;
    unsigned done = BIT(2) | ((flags & DATA) ? BIT(3) : 0);
    for (;;) {
        unsigned status = SD(0x44);
        if ((status & 0xbfc2) || ClockTime() >= end) {
            kprintf("SD CMD%u failed (%x)\n", cmd, status);
            return -1;
        }
        if ((status & done) == done) return 0;
    }
}

static int clock_div(unsigned div)
{
    SD(0x10) = 0;
    if (command(0, 0, BIT(21))) return -1;
    SD(8) = div;
    SD(12) = 0;
    if (command(0, 0, BIT(21))) return -1;
    SD(0x10) = 1;
    return command(0, 0, BIT(21));
}

static int start_card(void)
{
    REG(0x205870c0) = 9;       /* SD bus clock, MPLL */
    REG(0x20359038) |= BIT(30);
    REG(0x20359038) &= ~BIT(30);
    REG(0x20359010) = (REG(0x20359010) | BIT(3)) & ~BIT(2);
    REG(0x205883f4) |= 1;      /* dedicated slot 0 pads */
    unsigned edges = (7 << 22) | BIT(16) | (9 << 9) | (4 << 5) | (9 << 1);
    REG(0x205870c4) = edges | 1;
    REG(0x205870c4) = edges;
    SD(0) = 7;
    if (wait_clear(0, 7)) return -1;
    SD(4) = 1;
    SD(0x14) = 0xffffffff;
    SD(0x18) = 0;
    SD(0x24) = 0;
    SD(0x4c) = (2 << 28) | (7 << 16) | 8;
    if (clock_div(64)) return -1;
    delay(5);
    if (command(0, 0, BIT(15)) || command(8, 0x1aa, SHORT) ||
        (SD(0x30) & 0xfff) != 0x1aa) return -1;
    uint64_t end = ClockTime() + 1500000000;
    do {
        if (command(55, 0, SHORT) || command(41, 0x40ff8000, RESPONSE)) return -1;
        if (ClockTime() >= end) return -1;
    } while (!(SD(0x30) & BIT(31)));
    high_capacity = !!(SD(0x30) & BIT(30));
    if (command(2, 0, LONG) || command(3, 0, SHORT)) return -1;
    unsigned rca = SD(0x30) & 0xffff0000;
    if (!rca || command(9, rca, LONG) || command(7, rca, SHORT)) return -1;
    if (!high_capacity && command(16, 512, SHORT)) return -1;
    return clock_div(2);
}

DSTATUS disk_initialize(BYTE drive)
{
    initialized = !drive && !start_card();
    return initialized ? 0 : STA_NOINIT;
}

DSTATUS disk_status(BYTE drive) { return !drive && initialized ? 0 : STA_NOINIT; }

static int block(unsigned lba, int write)
{
    if (wait_clear(0x48, BIT(9))) return -1;
    SD(0) = 6;   /* reset FIFO and DMA */
    if (wait_clear(0, 6)) return -1;
    SD(0x80) = 0;
    desc[0] = BIT(31) | BIT(3) | BIT(2) | BIT(4);
    desc[1] = 512;
    desc[2] = (uintptr_t)sector;
    desc[3] = 0;
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    SD(0x8c) = 0xffffffff;
    SD(0x88) = (uintptr_t)desc;
    SD(0x80) = BIT(7) | BIT(1);
    SD(0x1c) = SD(0x20) = 512;
    if (command(write ? 24 : 17, high_capacity ? lba : lba * 512,
                SHORT | DATA | (write ? BIT(10) : 0))) return -1;
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    if (desc[0] & BIT(31) || (SD(0x8c) & 0x234) || (SD(0x30) & 0xfdffe008))
        return -1;
    return wait_clear(0x48, BIT(9));
}

DRESULT disk_read(BYTE drive, BYTE *buf, LBA_t lba, UINT count)
{
    if (disk_status(drive)) return RES_NOTRDY;
    for (; count; count--, lba++, buf += 512) {
        if (block(lba, 0)) return RES_ERROR;
        memcpy(buf, sector, 512);
    }
    return RES_OK;
}

DRESULT disk_write(BYTE drive, const BYTE *buf, LBA_t lba, UINT count)
{
    if (disk_status(drive)) return RES_NOTRDY;
    for (; count; count--, lba++, buf += 512) {
        memcpy(sector, buf, 512);
        if (block(lba, 1)) return RES_ERROR;
    }
    return RES_OK;
}

DRESULT disk_ioctl(BYTE drive, BYTE cmd, void *p)
{
    if (disk_status(drive)) return RES_NOTRDY;
    if (cmd != CTRL_SYNC) return RES_PARERR;
    return wait_clear(0x48, BIT(9)) ? RES_ERROR : RES_OK;
}

DWORD get_fattime(void) { return (46u << 25) | (1 << 21) | (1 << 16); }

int sd_command(const char *op, const char *path, const char *value)
{
    FRESULT r;
    if (!mounted) {
        r = f_mount(&volume, "", 1);
        if (r) {
            kprintf("SD mount failed (%d)\n", r);
            return -EIO;
        }
        mounted = 1;
        kprintf("SD mounted FAT%u\n", volume.fs_type == FS_FAT32 ? 32 :
                volume.fs_type == FS_FAT16 ? 16 : 12);
    }
    if (!strcmp(op, "ls")) {
        DIR d;
        FILINFO info;
        if (f_opendir(&d, *path ? path : "/")) return -EIO;
        while (!(r = f_readdir(&d, &info)) && *info.fname)
            kprintf("%s%s\n", info.fname, info.fattrib & AM_DIR ? "/" : "");
        f_closedir(&d);
    } else {
        FIL f;
        UINT n;
        int write = !strcmp(op, "write");
        if (!write && strcmp(op, "cat")) return -EINVAL;
        if (f_open(&f, path, write ? FA_WRITE | FA_CREATE_ALWAYS : FA_READ)) return -EIO;
        if (write) {
            r = f_write(&f, value, strlen(value), &n);
            if (n != strlen(value)) r = FR_DISK_ERR;
        } else {
            char buf[256];
            while (!(r = f_read(&f, buf, sizeof(buf), &n)) && n)
                for (unsigned i = 0; i < n; ++i) uart_putc(buf[i]);
            uart_putc('\n');
        }
        if (f_close(&f)) r = FR_DISK_ERR;
    }
    if (r) mounted = 0;
    return r ? -EIO : 0;
}
#else
int sd_command(const char *op, const char *path, const char *value) { return -ENODEV; }
#endif
