/*
 * Acconeer A121 radar sensor on NSK: what Acconeer's library (RSS,
 * libacconeer_a121.a) and its example programs ask of the system they run
 * on. It takes the place of the SDK's acc_hal_integration_*.c,
 * acc_integration_*.c and acc_integration_log.c.
 *
 * The sensor is on SPI0 of a Raspberry Pi 4 or 5, through io-spi
 * (/dev/io-spi/spi0/dev0: "start spi" first), with two more wires:
 *
 *   sensor      header pin
 *   SPI CLK     23 (GPIO11)
 *   SPI MOSI    19 (GPIO10)
 *   SPI MISO    21 (GPIO9)
 *   SPI CS      24 (GPIO8, CE0)
 *   ENABLE      38 (GPIO20)     an output: high switches the sensor on
 *   INTERRUPT   36 (GPIO16)     an input: the sensor raises it when it is done
 *   GND         39, and its supply
 *
 * The two GPIOs are away from GPIO22-27, the Pi 4's JTAG pins. Others:
 *   runio <program> <enable gpio> <interrupt gpio>      (runio: the program maps the GPIO registers)
 * The two pins are driven and read in the GPIO registers directly, on a
 * Pi 4 only so far (BCM2711, 0xfe200000). The interrupt pin is polled.
 *
 * The A121's own pins are 1.8 V. Whether a board can be wired to the Pi's
 * 3.3 V pins depends on that board: see docs/A121.md.
 *
 * The program's own main() is the SDK example's (app_main, acconeer_main
 * or main, renamed by a121.mk); main() here runs it on a thread with a
 * larger stack than NSK's 64 KiB.
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <devctl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <nsk.h>
#include <hw/io-spi.h>

#include "acc_definitions_common.h"
#include "acc_hal_definitions_a121.h"
#include "acc_hal_integration_a121.h"
#include "acc_integration.h"
#include "acc_integration_log.h"

#define GPIO_BASE       0xfe200000ull
enum { GPFSEL0 = 0x00 / 4, GPSET0 = 0x1c / 4, GPCLR0 = 0x28 / 4, GPLEV0 = 0x34 / 4, GPPULL0 = 0xe4 / 4 };

#define STACK_BYTES     (512 * 1024)
#define SPI_HZ_DEFAULT  4000000u        /* the sensor takes up to 50 MHz; loose wires do not */

static volatile uint32_t *gpio;
static int spi = -1;
static unsigned enable_pin = 20, interrupt_pin = 16, spi_hz = SPI_HZ_DEFAULT;
static struct { spi_xchng_t x; uint8_t data[SPI_XCHNG_MAX]; } msg;

static void pin(unsigned n, unsigned function, unsigned pull)   /* 0 input, 1 output; pull 0 none, 1 up, 2 down */
{
    gpio[GPFSEL0 + n / 10] = (gpio[GPFSEL0 + n / 10] & ~(7u << (n % 10 * 3))) | function << (n % 10 * 3);
    gpio[GPPULL0 + n / 16] = (gpio[GPPULL0 + n / 16] & ~(3u << (n % 16 * 2))) | pull << (n % 16 * 2);
}

static int setup(void)
{
    static int failed;
    if (gpio)
        return 0;
    if (failed)
        return -1;                      /* said once */
    failed = 1;
#if !defined(BOARD_rpi4)
    printf("a121: the ENABLE and INTERRUPT pins are known on a Raspberry Pi 4 only\n");
    return -1;
#endif
    if ((spi = open("/dev/io-spi/spi0/dev0", O_RDWR)) < 0) {
        printf("a121: no /dev/io-spi/spi0/dev0: start spi\n");
        return -1;
    }
    spi_cfg_t cfg = { 8 | SPI_MODE_BODER_MSB, spi_hz };         /* mode 0 */
    if (devctl(spi, DCMD_SPI_SET_CONFIG, &cfg, sizeof(cfg), 0) != EOK) {
        printf("a121: SPI clock %u Hz: not possible\n", spi_hz);
        return -1;
    }
    volatile uint32_t *g = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, GPIO_BASE);
    if ((void *)g == MAP_FAILED) {
        printf("a121: cannot map the GPIO registers: start the program with runio, not run\n");
        return -1;
    }
    failed = 0;
    gpio = g;
    gpio[GPCLR0] = 1u << enable_pin;                            /* low, before the pin is an output */
    pin(enable_pin, 1, 0);
    pin(interrupt_pin, 0, 2);                                   /* pulled down: no sensor reads as no interrupt */
    return 0;
}

/* ---- acc_hal_integration_a121.h ---------------------------------------------- */
static void transfer(acc_sensor_id_t sensor_id, uint8_t *buffer, size_t size)
{
    (void)sensor_id;
    if (size > SPI_XCHNG_MAX || spi < 0)
        return;
    msg.x.nbytes = (uint32_t)size;
    msg.x.zero = 0;
    memcpy(msg.data, buffer, size);
    int e = devctl(spi, DCMD_SPI_DATA_XCHNG, &msg, sizeof(msg.x) + size, 0);
#ifdef A121_TRACE                       /* the first transfers, and the pins as they are then */
    static int shown;
    if (shown < 12) {
        shown++;
        printf("spi %u bytes, out:", (unsigned)size);
        for (size_t i = 0; i < size && i < 12; i++) printf(" %02x", buffer[i]);
        printf("  in:");
        for (size_t i = 0; i < size && i < 12; i++) printf(" %02x", msg.data[i]);
        uint32_t lev = gpio[GPLEV0];
        printf("  (%d) ENABLE %u INTERRUPT %u MISO %u\n", e, lev >> enable_pin & 1, lev >> interrupt_pin & 1, lev >> 9 & 1);
    }
#endif
    if (e == EOK)
        memcpy(buffer, msg.data, size);
    else
        memset(buffer, 0, size);
}

void acc_hal_integration_sensor_supply_on(acc_sensor_id_t sensor_id)  { (void)sensor_id; }   /* always on */
void acc_hal_integration_sensor_supply_off(acc_sensor_id_t sensor_id) { (void)sensor_id; }

void acc_hal_integration_sensor_enable(acc_sensor_id_t sensor_id)
{
    (void)sensor_id;
    if (setup())
        return;
    gpio[GPSET0] = 1u << enable_pin;
    acc_integration_sleep_us(2000);                             /* for the sensor's crystal, as Acconeer's own do */
}

void acc_hal_integration_sensor_disable(acc_sensor_id_t sensor_id)
{
    (void)sensor_id;
    if (setup())
        return;
    gpio[GPCLR0] = 1u << enable_pin;
    acc_integration_sleep_us(2000);
}

bool acc_hal_integration_wait_for_sensor_interrupt(acc_sensor_id_t sensor_id, uint32_t timeout_ms)
{
    (void)sensor_id;
    if (setup())
        return false;
    uint64_t start = ClockTime(), limit = (uint64_t)timeout_ms * 1000000ull;
    for (;;) {
        if (gpio[GPLEV0] & 1u << interrupt_pin)
            return true;
        uint64_t waited = ClockTime() - start;
        if (waited >= limit)
            return false;
        if (waited > 2000000ull)                                /* most measurements are over within 2 ms: */
            usleep(1000);                                       /* after that, let others run */
    }
}

uint16_t acc_hal_integration_sensor_count(void) { return 1; }

const acc_hal_a121_t *acc_hal_rss_integration_get_implementation(void)
{
    static const acc_hal_a121_t hal = {
        .max_spi_transfer_size = SPI_XCHNG_MAX,
        .mem_alloc = malloc,
        .mem_free = free,
        .transfer = transfer,
        .log = acc_integration_log,
        .optimization.transfer16 = NULL,
    };
    setup();
    return &hal;
}

/* ---- acc_integration.h --------------------------------------------------------- */
void acc_integration_sleep_us(uint32_t time_usec)
{
    uint64_t start = ClockTime(), ns = (uint64_t)time_usec * 1000ull;
    if (time_usec >= 3000)
        usleep(time_usec - 2000);       /* usleep() wakes at a tick, which may be early: the loop makes up for it */
    while (ClockTime() - start < ns)
        ;
}

void acc_integration_sleep_ms(uint32_t time_msec) { acc_integration_sleep_us(time_msec * 1000u); }
uint32_t acc_integration_get_time(void) { return (uint32_t)(ClockTime() / 1000000ull); }
void *acc_integration_mem_alloc(size_t size) { return malloc(size); }
void *acc_integration_mem_calloc(size_t nmemb, size_t size) { return calloc(nmemb, size); }
void acc_integration_mem_free(void *ptr) { free(ptr); }

/* ---- acc_integration_log.h -------------------------------------------------------- */
void acc_integration_log(acc_log_level_t level, const char *module, const char *format, ...)
{
    char text[200];
    va_list ap;
    va_start(ap, format);
    vsnprintf(text, sizeof(text), format, ap);
    va_end(ap);
    uint32_t ms = acc_integration_get_time();
    printf("%02u:%02u:%02u.%03u (%c) (%s) %s\n", ms / 3600000, ms / 60000 % 60, ms / 1000 % 60, ms % 1000,
           level <= ACC_LOG_LEVEL_DEBUG ? "EWIVD"[level] : '?', module, text);
}

/* ---- complex numbers: what the libraries and examples call (complex.h here) ------ */
float crealf(float _Complex z) { return __real__ z; }
float cimagf(float _Complex z) { return __imag__ z; }
float cabsf(float _Complex z) { return hypotf(__real__ z, __imag__ z); }
float cargf(float _Complex z) { return atan2f(__imag__ z, __real__ z); }

float _Complex conjf(float _Complex z)
{
    float _Complex r;
    __real__ r = __real__ z;
    __imag__ r = -__imag__ z;
    return r;
}

float _Complex cexpf(float _Complex z)
{
    float _Complex r;
    const float e = expf(__real__ z);
    __real__ r = e * cosf(__imag__ z);
    __imag__ r = e * sinf(__imag__ z);
    return r;
}

/* The compiler's call for a product of two complex floats (a + ib)(c + id).
 * Without C's Annex G repair of infinities: radar samples are finite. */
float _Complex __mulsc3(float a, float b, float c, float d)
{
    float _Complex r;
    __real__ r = a * c - b * d;
    __imag__ r = a * d + b * c;
    return r;
}

/* ---- the program -------------------------------------------------------------------- */
int a121_app_main(int argc, char *argv[]);

static void *run(void *arg)
{
    static char name[] = "a121";
    char *argv[] = { name, NULL };
    (void)arg;
    return (void *)(long)a121_app_main(1, argv);
}

int main(void)
{
    if (__nsk_arg[0] > 27) {
        /* not a GPIO: the program's own numbers (a121_iq: a range in cm) */
    } else if (__nsk_arg[0] || __nsk_arg[1]) {
        enable_pin = (unsigned)__nsk_arg[0];
        interrupt_pin = (unsigned)__nsk_arg[1];
        if (enable_pin > 27 || interrupt_pin > 27 || enable_pin == interrupt_pin) {
            printf("usage: runio <program> [<enable gpio> <interrupt gpio>]   (0-27; default 20 and 16)\n");
            return 1;
        }
    }
    printf("a121: SPI0 dev0 (pins 19, 21, 23, 24) at %u Hz, ENABLE GPIO%u, INTERRUPT GPIO%u\n",
           spi_hz, enable_pin, interrupt_pin);
    pthread_attr_t attr;
    pthread_t t;
    void *result = 0;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, STACK_BYTES);
    if (pthread_create(&t, &attr, run, 0))
        return 1;
    pthread_join(t, &result);
    return (int)(long)result;
}
