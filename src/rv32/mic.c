/* ES8311 codec on I2S0, 16 kHz mono PCM16, one 20 ms descriptor at a time.
 * Codec sequence after Espressif's esp_codec_dev 1.6.2 (Apache-2.0). */
#include "kernel.h"

#ifdef MIC_DIN
#include "s31_media.h"
#include "s31_accel.h"

#define I2S(off) REG(0x20387000u + (off))
#define DMA(off) REG(0x20343000u + (off))
#define CODEC 0x19
#define BLOCKS 16                   /* 320 ms */
#define BYTES 640
#define OWNED (1u << 31)

/* DMA writes the owner bit back as 0 when a block is complete. HP SRAM is
 * not cached, so descriptors and samples need no cache maintenance. */
struct block { volatile uint32_t word; uint8_t *data; struct block *next; };
static struct block blocks[BLOCKS];
static uint8_t *samples;
static unsigned tail, offset;
static struct media_irq irq;
static int codec_ready;
unsigned mic_overruns;

static int put(unsigned reg, unsigned value)
{
    return i2c_write(0, CODEC, (uint8_t[]){reg, value}, 2);
}

static int get(unsigned reg)
{
    uint8_t r = reg, value;
    int rc = i2c_read(0, CODEC, &r, 1, &value, 1);
    return rc ? rc : value;
}

static int modify(unsigned reg, unsigned keep, unsigned set)
{
    int value = get(reg);
    return value < 0 ? value : put(reg, (value & keep) | set);
}

static int codec_init(void)
{
    static const uint8_t reset[][2] = {
        {0x0d,0xfa}, {0x44,0x08}, {0x44,0x08}, {0x01,0x30}, {0x02,0x00},
        {0x03,0x10}, {0x16,0x24}, {0x04,0x10}, {0x05,0x00}, {0x0b,0x00},
        {0x0c,0x00}, {0x10,0x1f}, {0x11,0x7f}, {0x00,0x80},
    };
    static const uint8_t start[][2] = {
        {0x13,0x10}, {0x1b,0x0a}, {0x1c,0x6a}, {0x44,0x08}, {0x05,0x00},
        {0x08,0xff}, {0x17,0xbf}, {0x0e,0x02},
        {0x14,0x1a},    /* analog microphone, 30 dB PGA */
        {0x16,0x24},    /* 24 dB digital gain */
        {0x0d,0x01}, {0x15,0x40}, {0x37,0x08}, {0x45,0x00},
    };
    int hi = get(0xfd), lo = get(0xfe);
    if (hi != 0x83 || lo != 0x11) {
        kprintf("ES8311 not found (%d %d)\n", hi, lo);
        return -ENODEV;
    }
    int rc = 0;
    for (unsigned i = 0; !rc && i < sizeof(reset)/2; ++i)
        rc = put(reset[i][0], reset[i][1]);
    /* I2S target, clocks for MCLK = 256 * 16 kHz, 16-bit Philips. */
    if (rc || (rc = modify(0x00, 0xbf, 0)) || (rc = put(0x01, 0x3f)) ||
        (rc = modify(0x02, 0x07, 0)) || (rc = modify(0x03, 0x80, 0x10)) ||
        (rc = modify(0x04, 0x80, 0x20)) || (rc = modify(0x06, 0xc0, 0x03)) ||
        (rc = modify(0x07, 0xc0, 0)) || (rc = modify(0x09, 0xbc, 0x0c)) ||
        (rc = modify(0x0a, 0xbc, 0x0c))) return rc;
    for (unsigned i = 0; !rc && i < sizeof(start)/2; ++i)
        rc = put(start[i][0], start[i][1]);
    return rc;
}

static void stop(void)
{
    I2S(0x20) &= ~(1u << 2);
    DMA(0x08) = 0;
    DMA(0x110) |= 1 << 1;
}

static void start(void)
{
    for (unsigned i = 0; i < BLOCKS; ++i)
        blocks[i] = (struct block){OWNED | BYTES, samples + i * BYTES,
                                   &blocks[(i + 1) % BLOCKS]};
    tail = offset = mic_overruns = 0;

    REG(0x2058707c) |= 1;           /* AHB DMA bus clock */
    DMA(0xa4) |= 1 << 3;
    DMA(0x100) |= 1;
    DMA(0x100) &= ~1u;
    reg_field(0x20343100, 3 << 6, 1 << 2);
    DMA(0x104) &= ~(1u << 12);      /* never stall on a late reader */
    DMA(0x138) = 1;                 /* I2S0 */
    DMA(0x114) = (uintptr_t)blocks;
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    DMA(0x0c) = ~0u;
    DMA(0x08) = 1 << 1;             /* block complete */
    DMA(0x110) = 1 | (1 << 2);      /* write back owner, start */

    I2S(0x20) |= 3;
    I2S(0x20) &= ~3u;
    I2S(0x64) = BYTES;
    I2S(0x20) |= 1 << 8;
    while (I2S(0x20) & (1 << 8)) {}
    I2S(0x20) |= 1 << 2;
}

static void i2s_init(void)
{
    CLKRST(0xe4) |= 1;
    CLKRST(0xe4) |= 2;
    CLKRST(0xe4) &= ~2u;
    /* MCLK = 40 MHz / (9 + 49/64) = 4.096 MHz. The order of the divider
     * writes avoids a hardware fault noted in ESP-IDF. */
    reg_field(0x205870e8, (3 << 1) | (255 << 3) | (1 << 11), 2 << 3);
    CLKRST(0xec) = 1 << 9;
    CLKRST(0xec) = 3 | (4 << 9) | (15 << 18) | (1 << 27);
    reg_field(0x205870e8, 255 << 3, 9 << 3);
    CLKRST(0xe8) |= 1;
    REG(0x20589008) |= 1u << 31;    /* MCLK to the pad */

    I2S(0x20) = 1;
    /* Philips master, left slot only, BCLK = MCLK / 8. */
    I2S(0x20) = (1 << 6) | (1 << 9) | (1 << 12) | (1 << 13) | (1 << 15) |
                (1 << 19) | (7 << 21);
    I2S(0x28) = 15 | (15 << 14) | (15 << 19) | (15u << 27);
    I2S(0x50) = 1 | (1 << 16);
    pin_output(MIC_MCLK, 26);
    pin_output(MIC_BCLK, 29);
    pin_output(MIC_WS, 30);
    pin_input(MIC_DIN, 28, 0);
}

static int mic_open(void)
{
    if (!codec_ready) {
        int rc = board_power();
        if (rc) return rc;
        if (irq.irq <= 0 && (rc = media_irq_attach(&irq, 36))) return rc;
        if (!samples) {
            samples = media_alloc(BLOCKS * BYTES);
            if (!samples) return -ENOMEM;
            if ((uintptr_t)samples >= PSRAM_BASE) {
                media_free(samples);
                samples = 0;
                return -ENOMEM;
            }
        }
        pin_level(SPEAKER_ENABLE, 0);
        pin_output(SPEAKER_ENABLE, SIG_GPIO);
        i2s_init();
        start();                    /* the codec needs MCLK */
        i2c_init(0, MIC_SDA, MIC_SCL);
        rc = codec_init();
        stop();
        if (rc) return rc;
        delay(50);                  /* analog settling */
        codec_ready = 1;
    }
    start();
    return 0;
}

/* A block goes back to DMA when its first bytes are handed out. Its data
 * stays valid until DMA has gone round the ring, 300 ms later. If DMA has
 * completed it again by the time the reader moves on, audio was lost. */
static int mic_read(unsigned n, const void **data)
{
    n &= ~1u;
    if (!n) return -EINVAL;
    if (offset == BYTES) {
        offset = 0;
        if (blocks[tail].word & OWNED) tail = (tail + 1) % BLOCKS;
        else {
            /* Continue with the newest block. */
            unsigned last = (struct block *)DMA(0x11c) - blocks;
            if (last >= BLOCKS) return -EIO;
            mic_overruns++;
            for (unsigned i = 0; i < BLOCKS; ++i)
                if (i != last) blocks[i].word = OWNED | BYTES;
            tail = last;
        }
    }
    if (!offset) {
        while (__atomic_load_n(&blocks[tail].word, __ATOMIC_ACQUIRE) & OWNED) {
            int rc = media_irq_wait(&irq, 400);
            DMA(0x0c) = 1 << 1;
            media_irq_rearm(&irq);
            if (rc < 0) return -EIO;
        }
        blocks[tail].word = OWNED | BYTES;
    }
    if (n > BYTES - offset) n = BYTES - offset;
    *data = blocks[tail].data + offset;
    offset += n;
    return n;
}

static const struct media_device device = {
    "/dev/mic", "io-mic", mic_open, mic_read, stop,
};

int mic_start(void) { return media_start(&device); }

static unsigned root(uint64_t v)
{
    unsigned r = 0;
    for (unsigned bit = 1 << 15; bit; bit >>= 1)
        if ((uint64_t)(r | bit) * (r | bit) <= v) r |= bit;
    return r;
}

/* Record for a while and report the level. */
int mic_command(unsigned seconds)
{
    int fd = io_open("/dev/mic");
    if (fd < 0) return fd;
    int16_t pcm[BYTES / 2];
    unsigned count = 0, want = seconds * 16000;
    int rc = 0, peak = 0;
    int64_t sum = 0;
    uint64_t squares = 0, begin = 0, end = 0;
    while (count < want) {
        rc = io_read(fd, pcm, sizeof(pcm));
        if (rc <= 0) break;
        end = ClockTime();
        if (!begin) begin = end;
        for (unsigned i = 0; i < (unsigned)rc / 2; ++i) {
            int v = pcm[i];
            if (v > peak) peak = v;
            if (-v > peak) peak = -v;
            sum += v;
            squares += (int64_t)v * v;
        }
        count += rc / 2;
    }
    io_close(fd);
    if (rc < 0) return rc;
    if (!count) return -EIO;
    unsigned ms = (end - begin) / 1000000;
    kprintf("mic %u samples in %u ms, peak %d, rms %u, mean %d, overruns %u\n",
            count, ms + 20, peak, root(squares / count),
            sum < 0 ? -(int)((uint64_t)-sum / count) : (int)((uint64_t)sum / count),
            mic_overruns);
    return 0;
}

#ifdef NSK_TFLM
/* Listen for "yes" and "no". The model runs every 100 ms on the last
 * second of audio. Report a word when five runs average 90%. The bundled noise
 * clip alone reaches 86% for yes. */
int speech_command(unsigned seconds)
{
    static const char *const names[] = {"silence", "unknown", "yes", "no"};
    uint8_t scores[4], recent[5][4] = {{0}};
    int rc = accel_speech(0, 0, scores);
    if (rc < 0) return rc;
    int fd = io_open("/dev/mic");
    if (fd < 0) return fd;
    kprintf("listening for yes and no\n");
    int16_t pcm[BYTES / 2];
    unsigned count = 0, runs = 0, quiet = 0;
    uint64_t busy = 0, longest = 0;
    while (count < seconds * 16000) {
        rc = io_read(fd, pcm, sizeof(pcm));
        if (rc <= 0) break;
        count += rc / 2;
        uint64_t begin = ClockTime();
        rc = accel_speech(pcm, rc / 2, scores);
        uint64_t took = ClockTime() - begin;
        busy += took;
        if (took > longest) longest = took;
        if (rc < 0) break;
        if (!rc) continue;
        memcpy(recent[runs++ % 5], scores, 4);
        if (quiet) { quiet--; continue; }
        for (int w = 2; w < 4; ++w) {
            unsigned mean = 0;
            for (int r = 0; r < 5; ++r) mean += recent[r][w];
            mean /= 5;
            if (mean < 230) continue;
            kprintf("heard %s at %u ms, score %u%%\n", names[w], count / 16,
                    mean * 100 / 255);
            quiet = 15;             /* the word stays in the window */
            memset(recent, 0, sizeof(recent));
        }
    }
    io_close(fd);
    if (rc < 0) return rc;
    if (!count) return -EIO;
    unsigned audio = count / 16;
    kprintf("speech %u ms audio, %u inferences, %u ms busy, longest %u ms, overruns %u\n",
            audio, runs, (unsigned)(busy / 1000000), (unsigned)(longest / 1000000),
            mic_overruns);
    return 0;
}
#endif
#endif
