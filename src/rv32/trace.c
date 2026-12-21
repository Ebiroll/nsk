/*
 * The ESP32-S31's instruction trace encoders, one per hart, and the CPU's
 * hardware triggers. Only this file touches their registers: tracecmd.c
 * decides what to do with them.
 *
 * An encoder watches its hart and writes packets (RISC-V E-Trace, 4 to 13
 * bytes each) into a buffer in memory, by itself. Register layout, values
 * and the order of the steps are those of ESP-IDF v6.3 (soc/trace_reg.h,
 * hal/riscv_trace_ll.h, esp_riscv_trace.c). esp-emu and esp32sim have no
 * encoder: its registers read 0 there, and rv_trace_setup() says -ENODEV.
 */
#include "kernel.h"
#include "s31_trace.h"

#define REG(a) (*(volatile uint32_t *)(a))
#define ENC(cpu, off) REG(0x2d000000u + 0x1000u * (cpu) + (off))
#define TRACE_CLOCK REG(0x20587024u)    /* HP_SYS_CLKRST_TRACE_CTRL0 */

enum {
    MEM_START = 0x00, MEM_END = 0x04, MEM_CURRENT = 0x08, MEM_UPDATE = 0x0c, FIFO_STATUS = 0x10,
    INTR_ENA = 0x14, INTR_RAW = 0x18, INTR_CLR = 0x1c, TRIGGER = 0x20, CONFIG = 0x24,
    FILTER = 0x28, COMPARATORS = 0x30, MATCH_P = 0x34, MATCH_S = 0x38, RESYNC = 0x3c,
    AHB = 0x40, CLOCK_GATE = 0x44, DATE = 0x3fc,
};
enum { TRIGGER_ON = 1, TRIGGER_OFF = 2, MEM_LOOP = 4, RESTART_ENA = 8 };    /* TRIGGER */
enum { DM_TRIGGER_ENA = 1, HALT_ENA = 4 };                                  /* CONFIG */

int rv_trace_setup(unsigned cpu, void *buffer, unsigned size, unsigned options)
{
    TRACE_CLOCK |= 3;                               /* the CPU's and the bus's clock to both encoders */
    TRACE_CLOCK |= 16u << cpu;                      /* reset this one */
    TRACE_CLOCK &= ~(16u << cpu);
    ENC(cpu, CLOCK_GATE) = 1;
    if (!ENC(cpu, DATE))
        return -ENODEV;
    ENC(cpu, TRIGGER) = TRIGGER_OFF;                /* and no restart */
    ENC(cpu, MEM_START) = (uint32_t)buffer;
    ENC(cpu, MEM_END) = (uint32_t)buffer + size - 4;    /* the last word it may write */
    ENC(cpu, MEM_UPDATE) = 1;
    ENC(cpu, TRIGGER) = options & RV_TRACE_LOOP ? MEM_LOOP : 0;
    ENC(cpu, RESYNC) = 128 | 2u << 24;              /* a full address every 128 packets: a wrapped
                                                       buffer can be read from any of them */
    /* Addresses as differences. HALT_ENA is about a JTAG debugger that halts
     * the hart; the gdb server here is software and never does. */
    ENC(cpu, CONFIG) = (options & RV_TRACE_SIDEBAND ? DM_TRIGGER_ENA : 0) | (options & RV_TRACE_HALT ? HALT_ENA : 0);
    ENC(cpu, AHB) = 0;                              /* single transfers: on-chip memory */
    ENC(cpu, INTR_ENA) = 0;
    ENC(cpu, INTR_CLR) = 3;
    ENC(cpu, FILTER) = 0;
    return 0;
}

/* Only instructions in [low, high). The kernel and the gdb server are
 * outside a program's range, so a capture holds the program alone. */
void rv_trace_filter(unsigned cpu, uint32_t low, uint32_t high)
{
    if (low == high) {
        ENC(cpu, FILTER) = 0;
        return;
    }
    /* primary: address >= low. secondary: address < high. Both must match. */
    ENC(cpu, COMPARATORS) = 5u << 2 | 2u << 10 | 1u << 16;
    ENC(cpu, MATCH_P) = low;
    ENC(cpu, MATCH_S) = high;
    ENC(cpu, FILTER) = 1 | 2;                       /* on, by the comparators */
}

void rv_trace_start(unsigned cpu)
{
    uint32_t loop = ENC(cpu, TRIGGER) & MEM_LOOP;
    ENC(cpu, MEM_UPDATE) = 1;                       /* from the start of the buffer */
    ENC(cpu, INTR_CLR) = 3;
    ENC(cpu, TRIGGER) = loop | RESTART_ENA;
    ENC(cpu, TRIGGER) = loop | RESTART_ENA | TRIGGER_ON;
}

void rv_trace_resume(unsigned cpu)
{
    uint32_t loop = ENC(cpu, TRIGGER) & MEM_LOOP;
    ENC(cpu, TRIGGER) = loop | RESTART_ENA;
    ENC(cpu, TRIGGER) = loop | RESTART_ENA | TRIGGER_ON;
}

/* The restart goes first: with it the encoder would start again by itself
 * after the stop. A few packets may still be on their way to the buffer:
 * rv_trace_stop() waits for them. */
void rv_trace_freeze(unsigned cpu)
{
    uint32_t loop = ENC(cpu, TRIGGER) & MEM_LOOP;
    ENC(cpu, TRIGGER) = loop;
    ENC(cpu, TRIGGER) = loop | TRIGGER_OFF;
}

int rv_trace_stop(unsigned cpu)
{
    rv_trace_freeze(cpu);
    if (!ENC(cpu, DATE))
        return 0;
    for (int tries = 0; !(ENC(cpu, FIFO_STATUS) & 1); ++tries) {    /* Espressif allows it 2 ms */
        if (tries == 4)
            return -ETIMEDOUT;
        delay(1);
    }
    return 0;
}

void rv_trace_status(unsigned cpu, struct rv_trace_status *st)
{
    st->start = ENC(cpu, MEM_START);
    st->end = ENC(cpu, MEM_END);
    st->current = ENC(cpu, MEM_CURRENT);
    st->fifo = ENC(cpu, FIFO_STATUS);
    st->intr = ENC(cpu, INTR_RAW);
    st->config = ENC(cpu, CONFIG);
    st->date = ENC(cpu, DATE);
    st->fifo_empty = st->fifo & 1;
    st->work = (st->fifo >> 1) & 3;
    st->overflow = st->intr & 1;
    st->full = (st->intr >> 1) & 1;
    st->loop = !!(ENC(cpu, TRIGGER) & MEM_LOOP);
}

/* ---- the CPU's triggers ---- */

/* tdata1 of an address match (mcontrol): machine and user mode, on execution.
 * Bits 15:12 say what a match does: 0 a breakpoint exception, before the
 * instruction runs; 2 and 3 tell the trace encoder to start and stop. */
#define MATCH_EXECUTE (2u << 28 | 1u << 6 | 1u << 3 | 1u << 2)
#define ACTION(n) ((uint32_t)(n) << 12)
#define TCONTROL_ON (1u << 7 | 1u << 3)     /* triggers fire in machine mode, also after the next mret */

#define CSR_WRITE(csr, value) __asm__ volatile("csrw " #csr ", %0" :: "r"((uint32_t)(value)))
#define CSR_READ(csr) ({ uint32_t v_; __asm__ volatile("csrr %0, " #csr : "=r"(v_)); v_; })

unsigned rv_trig_wanted, rv_trig_seen[MAX_CPUS];
static struct { uint32_t address; uint8_t action; } trig[RV_TRIGGERS];

static uint32_t tdata1_of(int action)
{
    return action == RV_TRIG_OFF ? 0 :
           MATCH_EXECUTE | ACTION(action == RV_TRIG_TRACE_ON ? 2 : action == RV_TRIG_TRACE_OFF ? 3 : 0);
}

/* What the last trigger can do, with nothing in it. tdata1 keeps only what
 * the CPU has. */
int rv_trig_probe(void)
{
    static int can = -1;
    if (can >= 0)
        return can;
    uint64_t flags = irq_save();
    CSR_WRITE(0x7a0, RV_TRIGGERS - 1);
    if (CSR_READ(0x7a0) != RV_TRIGGERS - 1) {
        can = 0;
    } else {
        CSR_WRITE(0x7a1, 0);
        CSR_WRITE(0x7a2, 0);
        CSR_WRITE(0x7a1, tdata1_of(RV_TRIG_TRACE_ON));
        uint32_t got = CSR_READ(0x7a1);
        CSR_WRITE(0x7a1, 0);
        can = (got & MATCH_EXECUTE) != MATCH_EXECUTE ? 0 :
              RV_TRIG_CAN_TRAP | ((got & ACTION(15)) == ACTION(2) ? RV_TRIG_CAN_TRACE : 0);
    }
    irq_restore(flags);
    return can;
}

void rv_trig_set(unsigned slot, uint32_t address, int action)
{
    trig[slot].address = address;
    trig[slot].action = action;
    ++rv_trig_wanted;
}

void rv_trig_load(void)
{
    for (unsigned i = 0; i < RV_TRIGGERS; ++i) {
        CSR_WRITE(0x7a0, i);
        CSR_WRITE(0x7a1, 0);
        CSR_WRITE(0x7a2, trig[i].address);
        CSR_WRITE(0x7a1, tdata1_of(trig[i].action));
    }
    CSR_WRITE(0x7a5, TCONTROL_ON);
    rv_trig_seen[cpu_id()] = rv_trig_wanted;
}

/* A hart loads its triggers when it next enters the kernel: see rv_trap().
 * From a thread: make both do that now, and wait for it. */
void rv_trig_kick(void)
{
    for (int tries = 0; tries < 50; ++tries) {
        unsigned behind = 0;
        for (unsigned i = 0; i < MAX_CPUS; ++i)
            if ((online_cpus & 1u << i) && rv_trig_seen[i] != rv_trig_wanted)
                behind |= 1u << i;
        if (!behind)
            return;
        gic_resched(behind);
        delay(1);
    }
}
