/* ESP-Mosaico camera module: OV3640 or SC101IOT, 640x480 UYVY over DVP.
 * Each open of /dev/camera captures one new frame into PSRAM. */
#include "kernel.h"

#ifdef CAM_DATA
#include "s31_media.h"

typedef struct { uint16_t reg; uint8_t val; } ov3640_reginfo_t;
typedef struct { uint8_t reg, val; } sc101iot_reginfo_t;
#define OV3640_REGLIST_TAIL 0
#define SC101IOT_YUV422_FMT_UYVY 2
#include "../../third_party/esp-cam-sensor/ov3640_dvp_8bit_24Minput_640x480_yuv422_uyvy_30fps.h"
#include "../../third_party/esp-cam-sensor/sc101iot_dvp_8bit_20Minput_640x480_yuv422_uyvy_15fps.h"

#define CAM(off) REG(0x20396000u + (off))
#define DMA(off) REG(0x20348000u + (off))
#define WIDTH 640u
#define HEIGHT 480u
#define FRAME (WIDTH * HEIGHT * 2)
#define CHUNK 4032u                 /* multiple of the 64-byte cache line */
#define LINKS ((FRAME + CHUNK - 1) / CHUNK)
#define DONE (1u << 1)              /* DMA end of frame */

/* 16 bytes each, in uncached SRAM. */
struct link { volatile uint32_t word; uint8_t *data; struct link *next; uint32_t pad; };
static struct link *links;
static uint8_t *frame;
static struct media_irq done;
static const char *sensor;
static unsigned position;

static int ov_put(unsigned reg, unsigned value)
{
    return i2c_write(1, 0x3c, (uint8_t[]){reg >> 8, reg, value}, 3);
}

static int ov_get(unsigned reg)
{
    uint8_t value;
    int rc = i2c_read(1, 0x3c, (uint8_t[]){reg >> 8, reg}, 2, &value, 1);
    return rc ? rc : value;
}

static int sc_put(unsigned reg, unsigned value)
{
    return i2c_write(1, 0x68, (uint8_t[]){reg, value}, 2);
}

/* 16-bit address: the high byte selects a register page. */
static int sc_get(unsigned reg)
{
    uint8_t value, low = reg;
    int rc = sc_put(0xf0, reg >> 8);
    if (!rc) rc = i2c_read(1, 0x68, &low, 1, &value, 1);
    return rc ? rc : value;
}

static int ov3640_init(void)
{
    /* White balance values for this module, from esp-mosaico-bsp. */
    static const ov3640_reginfo_t balance[] = {
        {0x3317,0x04}, {0x3316,0xf8}, {0x3312,0x26}, {0x3314,0x42},
        {0x3313,0x2b}, {0x3315,0x42}, {0x3310,0xd0}, {0x3311,0xbd},
        {0x330c,0x18}, {0x330d,0x18}, {0x330e,0x56}, {0x330f,0x5c},
        {0x330b,0x1c}, {0x3306,0x5c}, {0x3307,0x11}, {0x3308,0x25},
    };
    const ov3640_reginfo_t *table = ov3640_dvp_8bit_24Minput_640x480_yuv422_uyvy_30fps;
    int rc;
    for (; table->reg != OV3640_REGLIST_TAIL; ++table)
        if ((rc = ov_put(table->reg, table->val))) return rc;
    delay(10);
    for (unsigned i = 0; i < sizeof(balance)/sizeof(*balance); ++i)
        if ((rc = ov_put(balance[i].reg, balance[i].val))) return rc;
    rc = ov_get(0x332b);
    return rc < 0 ? rc : ov_put(0x332b, rc & ~8);
}

static int sc101iot_init(void)
{
    const sc101iot_reginfo_t *table = sc101iot_dvp_8bit_20Minput_640x480_yuv422_uyvy_15fps;
    unsigned n = sizeof(sc101iot_dvp_8bit_20Minput_640x480_yuv422_uyvy_15fps) / sizeof(*table);
    int rc;
    for (unsigned i = 0; i < n; ++i) {
        if (table[i].reg == 0xfe) delay(table[i].val);
        else if ((rc = sc_put(table[i].reg, table[i].val))) return rc;
    }
    rc = sc_get(0x3640);            /* no PCLK delay */
    if (rc < 0 || (rc = sc_put(0x40, rc & ~3))) return rc;
    rc = sc_get(0x3100);            /* leave sleep mode */
    return rc < 0 ? rc : sc_put(0, rc | 1);
}

static int sensor_init(void)
{
    pin_open_drain(CAM_FLASH_N, SIG_GPIO);
    pin_level(CAM_RESET_N, 0);
    pin_output(CAM_RESET_N, SIG_GPIO);
    pin_level(CAM_SLEEP, 1);
    pin_output(CAM_SLEEP, SIG_GPIO);
    delay(10);
    pin_level(CAM_SLEEP, 0);
    delay(20);
    pin_level(CAM_RESET_N, 1);
    delay(20);
    i2c_init(1, CAM_SDA, CAM_SCL);

    int hi = ov_get(0x300a), lo = hi < 0 ? hi : ov_get(0x300b);
    if (hi == 0x36 && (lo == 0x4c || lo == 0x41)) {
        sensor = "OV3640";
        return ov3640_init();
    }
    int hi2 = sc_get(0x31f7), lo2 = hi2 < 0 ? hi2 : sc_get(0x31f8);
    if (hi2 == 0xda && lo2 == 0x4a) {
        sensor = "SC101IOT";
        return sc101iot_init();
    }
    kprintf("No camera module (OV3640 %d %d, SC101IOT %d %d)\n", hi, lo, hi2, lo2);
    return -ENODEV;
}

static void receiver_init(void)
{
    static const uint8_t data[] = CAM_DATA;
    /* D2 is also a USB Serial/JTAG pad. NSK has no driver for it. */
    CLKRST(0x144) |= 1;
    REG(0x20391018) &= ~(1u << 14);
    for (unsigned i = 0; i < 8; ++i) pin_input(data[i], 162 + i, 0);
    pin_input(CAM_PCLK, 158, 0);
    pin_input(CAM_DE, 159, 0);
    pin_input(CAM_VSYNC, 161, 1);

    /* 480 MHz PLL, for the 120 and 160 MHz reference clocks. */
    REG(0x207040f4) |= (1 << 20) | (1 << 24) | (1 << 28);
    REG(0x20589000) |= 1 << 30;
    REG(0x2070401c) |= (1 << 24) | (1 << 28);
    CLKRST(0x180) |= 1 << 8;
    CLKRST(0x184) |= 1 << 8;
    CLKRST(0x14c) |= 1 | (1 << 2);
    CLKRST(0x14c) |= (1 << 1) | (1 << 3);
    CLKRST(0x14c) &= ~((1u << 1) | (1u << 3));
    CLKRST(0x154) = 1 | (1 << 2);
    CLKRST(0x158) = 1 | (1 << 2) | (7 << 3);

    CAM(0x0c) = 0;                  /* no colour conversion */
    CAM(0x04) = 1 << 8;             /* VSYNC ends the DMA transfer */
    CAM(0x08) = FRAME / HEIGHT - 1;

    CLKRST(0x78) |= 1;
    CLKRST(0x78) |= 2;
    CLKRST(0x78) &= ~2u;
    DMA(0x2a8) |= 1 << 3;
    DMA(0x27c) = 0x2f000000;
    DMA(0x280) = 0x2f07ffff;
    DMA(0x284) = 0x40000000;
    DMA(0x288) = 0x53ffffff;
    DMA(0x44) = 0;                  /* channel 0 from the camera */
}

static void cache(uintptr_t rom, void *p, unsigned n)
{
    ((int (*)(unsigned, uintptr_t, unsigned))rom)(1 << 4, (uintptr_t)p, n);
    __asm__ volatile("fence iorw, iorw" ::: "memory");
}

static void halt(void)
{
    CAM(0x08) &= ~(1u << 29);
    CAM(0x04) |= 1 << 4;
    DMA(0x08) = 0;
    DMA(0x20) |= 1 << 1;
}

/* Receive until the next VSYNC. Returns the byte count, which is less than
 * FRAME if this began in the middle of a frame. */
static int receive(void)
{
    halt();
    for (unsigned i = 0; i < LINKS; ++i) {
        unsigned size = FRAME - i * CHUNK < CHUNK ? FRAME - i * CHUNK : CHUNK;
        links[i] = (struct link){1u << 31 | size, frame + i * CHUNK, &links[i+1], 0};
    }
    /* Room for a late end-of-frame marker, after a complete frame. */
    links[LINKS] = (struct link){1u << 31 | 64, frame + FRAME, 0, 0};

    DMA(0x10) |= 1;
    DMA(0x10) &= ~1u;
    reg_field(0x20348010, 7 << 4, (3 << 4) | (1 << 9));
    DMA(0x24) = (uintptr_t)links;
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    DMA(0x0c) = ~0u;
    DMA(0x08) = DONE;
    DMA(0x20) |= 1 << 2;
    CAM(0x08) |= (1u << 30) | (1u << 31);   /* core and FIFO reset */
    CAM(0x04) |= 1 << 4;
    CAM(0x08) |= 1 << 29;

    /* A pulse from an earlier capture only causes another pass. */
    while (!(DMA(0) & DONE)) {
        media_irq_rearm(&done);
        if (media_irq_wait(&done, 500) < 0 && !(DMA(0) & DONE)) {
            halt();
            return -ETIMEDOUT;
        }
    }
    unsigned bytes = 0;
    for (unsigned i = 0; i <= LINKS; ++i) {
        uint32_t word = links[i].word;
        if (word >> 31) break;              /* not reached */
        bytes += word >> 12 & 0xfff;
        if (word >> 30 & 1) break;
    }
    return bytes;
}

/* The first VSYNC ends a partial frame. Start again at once, while the
 * sensor is still in vertical blanking. */
static int capture(void)
{
    int rc = 0;
    /* Stale lines must not be written back over DMA data. */
    cache(0x2f8005f4, frame, FRAME + 64);
    for (int i = 0; i < 5 && rc >= 0 && rc != FRAME; ++i) rc = receive();
    halt();
    if (rc == FRAME) {
        cache(0x2f8005e8, frame, FRAME + 64);
        return 0;
    }
    if (rc < 0) kprintf("%s sends no frames\n", sensor);
    else kprintf("%s sent %d of %u bytes\n", sensor, rc, FRAME);
    return rc < 0 ? rc : -EIO;
}

static int camera_open(void)
{
    static int ready;
    int rc;
    if (!ready) {
        if ((rc = board_power())) return rc;
        if (done.irq <= 0 && (rc = media_irq_attach(&done, 48))) return rc;
        if (!frame) {
            uint8_t *p = media_alloc(FRAME + 64 + 63);
            if (!p || (uintptr_t)p < PSRAM_BASE) {
                media_free(p);
                return -ENOMEM;
            }
            links = media_alloc((LINKS + 1) * sizeof(*links));
            if (!links || (uintptr_t)links >= PSRAM_BASE) {
                media_free(links);
                media_free(p);
                return -ENOMEM;
            }
            receiver_init();
            frame = (uint8_t *)(((uintptr_t)p + 63) & ~63u);
        }
        if ((rc = sensor_init())) return rc;
        delay(500);                 /* exposure and white balance */
        ready = 1;
    }
    position = 0;
    return capture();
}

static int camera_read(unsigned n, const void **data)
{
    if (n > FRAME - position) n = FRAME - position;
    *data = frame + position;
    position += n;
    return n;
}

static void camera_close(void) { }

static const struct media_device device = {
    "/dev/camera", "io-cam", camera_open, camera_read, camera_close,
};

int camera_start(void) { return media_start(&device); }

static unsigned clip(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

/* Show the 480 columns in the middle of each frame on the panel. */
int camera_command(unsigned frames)
{
    uint8_t line[WIDTH * 2], row[960];
    unsigned luma = 0, low = 255, high = 0;
    uint64_t start = 0;
    for (unsigned f = 0; f < frames; ++f) {
        int fd = io_open("/dev/camera");
        if (fd < 0) return fd;
        if (!f) start = ClockTime();
        int rc = panel_begin() ? -EIO : 0;
        luma = 0;
        low = 255;
        high = 0;
        for (unsigned y = 0; !rc && y < HEIGHT; ++y) {
            if (io_read(fd, line, sizeof(line)) != sizeof(line)) rc = -EIO;
            for (unsigned x = 0; x < 480; x += 2) {
                const uint8_t *p = line + 160 + 2 * x;
                int u = p[0] - 128, v = p[2] - 128;
                int r = (359 * v) >> 8, g = (88 * u + 183 * v) >> 8, b = (454 * u) >> 8;
                for (unsigned k = 0; k < 2; ++k) {
                    unsigned l = p[1 + 2 * k];
                    luma += l;
                    if (l < low) low = l;
                    if (l > high) high = l;
                    unsigned px = (clip(l + r) >> 3) << 11 |
                                  (clip(l - g) >> 2) << 5 | clip(l + b) >> 3;
                    row[2 * (x + k)] = px >> 8;
                    row[2 * (x + k) + 1] = px;
                }
            }
            if (!rc && panel_row(row)) rc = -EIO;
        }
        io_close(fd);
        if (rc) return rc;
    }
    kprintf("camera %s %ux%u UYVY, %u frames in %u ms, luma %u..%u mean %u\n",
            sensor, WIDTH, HEIGHT, frames, (unsigned)((ClockTime() - start) / 1000000),
            low, high, luma / (480 * 480));
    return 0;
}
#endif
