#include "kernel.h"

struct cpu cpus[MAX_CPUS];
unsigned online_cpus = 3;

#define REG(addr) (*(volatile uint32_t *)(addr))
#define UART0 0x2038a000
#define SYS(off) REG(0x20399000 + (off))
#define SYS_CLOCK REG(0x20587120)
#define CLIC(id) REG(0x10801000 + 4 * (id))
#define TICKS_MS 16000u     /* XTAL / 2.5 */

void uart_putc(char c)
{
    while (((REG(UART0 + 0x1c) >> 16) & 0xff) >= 127) {}
    REG(UART0) = (unsigned char)c;
}

#define IPI(cpu) REG(0x20586010 + 4 * (cpu))
#define MATRIX(cpu, src) REG(0x20585000 + 0x800 * (cpu) + 4 * (src))

void gic_resched(unsigned targets)
{
    for (unsigned i = 0; i < MAX_CPUS; i++)
        if (targets & (1u << i))
            IPI(i) = 1;
}

/* From start.S: a trap while the kernel ran (in the handler, or at boot before the first thread). It cannot
 * be handled. Without kprintf(): its lock may be held by the code that faulted. The other hart keeps going
 * until it wants the kernel lock, if this one held it. */
void rv_kernel_fault(uint32_t cause, uint32_t pc, uint32_t addr, uint32_t sp)
{
    static uint8_t again[MAX_CPUS];
    static const char *const name[] = { "\n*** kernel fault on CPU ", ": mcause ", " mepc ", " mtval ", " sp " };
    const uint32_t value[] = { cpu_id(), cause, pc, addr, sp };
    if (again[cpu_id() % MAX_CPUS]++)
        return;                         /* start.S parks the hart */
    for (unsigned i = 0; i < 5; i++) {
        for (const char *s = name[i]; *s; s++)
            uart_putc(*s);
        for (int shift = i ? 28 : 0; shift >= 0; shift -= 4)
            uart_putc("0123456789abcdef"[value[i] >> shift & 15]);
    }
    uart_putc('\n');
}

/* Only the owning hart can write its local CLIC. If a driver migrates,
 * send any unmask/detach work back to the original hart under the lock. */
struct input {
    unsigned irq, hart, pending;
};
static struct input inputs[48];

void rv_ack_ipi(void)
{
    unsigned cpu = cpu_id();
    IPI(cpu) = 0;
    for (unsigned id = 18; id < 48; id++) {
        struct input *in = &inputs[id];
        if (!in->pending || in->hart != cpu)
            continue;
        if (in->irq)
            CLIC(id) |= 1u << 8;
        else
            CLIC(id) = 0;
        in->pending = 0;
    }
}

static void local_interrupts(void)
{
    REG(0x10800000) = 3 << 1;  /* CLIC, three level bits */
    __asm__ volatile("csrw 0x347, zero" ::: "memory"); /* mintthresh */
    unsigned cpu = cpu_id();
    cpus[cpu].gic_target = 1u << cpu;
    IPI(cpu) = 0;
    MATRIX(cpu, 65 + cpu) = 0x200 | IPI_IRQ;
    CLIC(IPI_IRQ) = 0x7f000100;
    MATRIX(cpu, 33 + 2 * cpu) = 0x200 | TIMER_IRQ;
    CLIC(TIMER_IRQ) = 0x7f000100;
}

static unsigned ready;
extern void rv_secondary(void);

void rv_secondary_boot(void)
{
    rv_psram_access();
    local_interrupts();
    __atomic_store_n(&ready, 1, __ATOMIC_RELEASE);
    kernel_lock();
    kernel_start();
}

int rv_start_secondary(void)
{
    REG(0x20700164) = (uintptr_t)rv_secondary;
    REG(0x207041ec) = (REG(0x207041ec) & ~0xff0000u) | 0xff0000;
    REG(0x20587020) = 7;   /* enable core and CLIC clocks, assert reset */
    REG(0x20587020) = 3;
    uint64_t start = timer_count();
    while (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE))
        if (timer_count() - start > 100 * TICKS_MS)
            return 0;
    return 1;
}

void timer_init(void)
{
    SYS_CLOCK = 0x13;       /* reset, enable bus and XTAL */
    SYS_CLOCK = 0x11;
    SYS(0) = 1u << 30;      /* unit 0 */
    SYS(0x34) = (1u << 30) | TICKS_MS;
    SYS(0x50) = 1;          /* load comparator 0 */
    SYS(0x3c) = (1u << 30) | TICKS_MS;
    SYS(0x58) = 1;          /* comparator 2 for core 1 */
    SYS(0x6c) = 5;
    SYS(0x64) = 5;
    local_interrupts();
    SYS(0) |= (1u << 24) | (1u << 22);
}

uint64_t timer_count(void)
{
    SYS(4) = 1u << 30;
    while (!(SYS(4) & (1u << 29))) {}
    return ((uint64_t)SYS(0x40) << 32) | SYS(0x44);
}

uint64_t timer_ticks(void) { return timer_count() / TICKS_MS; }
uint64_t timer_ns(void) { return timer_count() * 125 / 2; }
void timer_rearm(void) { SYS(0x6c) = 1u << (2 * cpu_id()); }

/* NSK reserves IRQs 0..31. Assign a CLIC input to each attached source. */

int gic_num_irqs(void) { return 32 + 169; }

int rv_attach(int irq, int edge)
{
    if (irq == 32 + 33 || irq == 32 + 35 || irq == 32 + 65 || irq == 32 + 66)
        return -EBUSY;
    for (int id = 18; id < 48; id++) {
        if (inputs[id].irq || inputs[id].pending)
            continue;
        inputs[id] = (struct input){ .irq = irq, .hart = cpu_id() };
        MATRIX(cpu_id(), irq - 32) = 0x200 | id;
        CLIC(id) = 0x7f000100 | (edge ? 1u << 17 : 0);
        return 0;
    }
    return -EAGAIN;
}

static void update_irq(unsigned irq, int detach)
{
    for (unsigned id = 18; id < 48; id++) {
        struct input *in = &inputs[id];
        if (in->irq != irq)
            continue;
        if (detach) {
            MATRIX(in->hart, irq - 32) = 0;
            in->irq = 0;
        }
        if (in->hart != cpu_id()) {
            in->pending = 1;
            gic_resched(1u << in->hart);
        } else if (detach) {
            CLIC(id) = 0;
        } else {
            CLIC(id) |= 1u << 8;
        }
        return;
    }
}

void gic_enable(int irq) { update_irq(irq, 0); }
void gic_disable(int irq) { update_irq(irq, 1); }

int rv_mask_irq(unsigned id)
{
    if (id < 18 || id >= 48 || inputs[id].hart != cpu_id()) {
        /* Not one this hart attached. Turn it off here, or a level interrupt comes again at once. */
        if (id < 48 && id != IPI_IRQ && id != TIMER_IRQ)
            CLIC(id) &= ~(1u << 8);
        return 0;
    }
    CLIC(id) &= ~(1u << 8);
    if (CLIC(id) & (1u << 17)) {
        /* Non-vectored edges require explicit acknowledgement. Also
         * clear the pending bit on implementations with writable IP. */
        CLIC(id) |= 1;
        CLIC(id) &= ~1u;
    }
    return inputs[id].irq ? (int)inputs[id].irq : -1;
}

/* Target 1 is reserved only for the boot test. */
void rv_test_alarm(int enable)
{
    uint64_t flags = irq_save();
    kernel_lock();
    SYS(0) &= ~(1u << 23);
    SYS(0x64) &= ~2u;
    SYS(0x6c) = 2;
    if (enable) {
        uint64_t deadline = timer_count() + 2 * TICKS_MS;
        SYS(0x38) = 0;
        SYS(0x24) = deadline >> 32;
        SYS(0x28) = deadline;
        SYS(0x54) = 1;
        SYS(0x64) |= 2;
        SYS(0) |= 1u << 23;
    }
    kernel_unlock();
    irq_restore(flags);
}

/* Take over from the ROM without an IDF second-stage bootloader. Clear
 * the automatic flash-boot watchdog modes, preserving other settings. */
void rv_end_flashboot(void)
{
    const unsigned key = 0x50d83aa1;
    REG(0x20801018) = key;
    REG(0x20801000) &= ~(1u << 12);
    REG(0x20801018) = 0;

    REG(0x20587114) |= 1;      /* timer group 0 bus clock */
    REG(0x20580064) = key;
    REG(0x20580048) = (REG(0x20580048) & ~(1u << 14)) | (1u << 22);
    REG(0x20580064) = 0;
}

/* The ROM leaves the CPU on the 40 MHz crystal. Go to 320 MHz, memory 160,
 * system 107 and peripheral bus 53 MHz, as ESP-IDF and Espressif's S31 SPL
 * do. UART, timers and SPI stay on the crystal. Returns MHz. */
unsigned rv_cpu_320mhz(void)
{
    REG(0x207040f4) |= (1 << 19) | (1 << 23) | (1 << 27);  /* CPLL power */
    REG(0x20589000) |= 1 << 29;
    REG(0x2070401c) |= (1 << 23) | (1 << 27);
    REG(0x2010f018) |= 1 << 2;                     /* analog I2C clock */
    REG(0x2070104c) = (REG(0x2070104c) & ~0xfffu) | (8 << 4) | 1;
    REG(0x20587174) &= ~(1u << 3);                 /* calibrate */
    /* The system timer is not set up yet. Each register read takes at
     * least a few 40 MHz cycles. */
    for (unsigned i = 0; !(REG(0x20587174) & (1 << 2)); ++i)
        if (i == 100000)
            return 40;
    for (volatile unsigned i = 0; i < 200; ++i) {}  /* 10 us */
    REG(0x20587174) |= 1 << 3;
    REG(0x20587004) &= ~0xffu;                     /* CPU / 1 */
    REG(0x20587008) |= 1;                          /* memory / 2 */
    REG(0x2058700c) = (REG(0x2058700c) & ~0xffu) | 2;
    REG(0x20587010) = (REG(0x20587010) & ~0xffu) | 1;
    REG(0x20587000) = (REG(0x20587000) & ~3u) | 1;
    REG(0x20587014) |= 1;
    while (REG(0x20587014) & 1) {}
    return 320;
}

void rv_uart_rx_enable(void)
{
    REG(UART0 + 0x24) = (REG(UART0 + 0x24) & ~0xffu) | 1;
    REG(UART0 + 0x98) = 1;
    while (REG(UART0 + 0x98) & 1) {}
    REG(UART0 + 0x0c) = 1;     /* RX FIFO threshold */
}

/* Keystrokes that arrived while a program ran in the foreground. */
static char typed[256];
static volatile unsigned typed_in, typed_out;

static int fifo_read(void)
{
    if (REG(UART0 + 0x1c) & 0xff)
        return REG(UART0) & 0xff;
    REG(UART0 + 0x10) = 1;
    return -1;
}

/* One reader at a time: the server behind /dev/ser1. */
int rv_uart_read(void)
{
    uint64_t flags = irq_save();
    kernel_lock();
    int c = typed_out != typed_in ? (uint8_t)typed[typed_out++ % sizeof(typed)] : fifo_read();
    kernel_unlock();
    irq_restore(flags);
    return c;
}

/* Keep what is typed. 1 if it was Ctrl-C, which also discards the rest. */
int rv_uart_poll(void)
{
    int c, stop = 0;
    uint64_t flags = irq_save();
    kernel_lock();
    while ((c = fifo_read()) >= 0) {
        if (c == 3) {
            stop = 1;
            typed_out = typed_in;
        } else if (typed_in - typed_out < sizeof(typed)) {
            typed[typed_in++ % sizeof(typed)] = (char)c;
        }
    }
    kernel_unlock();
    irq_restore(flags);
    return stop;
}
