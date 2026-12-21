/*
 * Instruction traces, as commands of the debug server (gdb.c): from gdb
 * with "monitor trace ...", on the console with "trace ...".
 *
 *     trace start [loop|nonloop] [all]     capture now, or when the stopped program goes on
 *     trace stop                           and no more: the buffers can be read
 *     trace off                            stop, and give the buffers' memory back
 *     trace status | info                  info: where the buffers are, and how to save them
 *     trace on-enter <function>            start when it is entered ...
 *     trace on-exit <function>             ... when it returns ...
 *     trace on-at <0xaddress>              ... when this instruction is reached
 *     trace stop-on-enter, stop-on-exit, stop-at       the same, to stop
 *     trace triggers | clear | arm         arm: once more, after they have fired
 *     trace mode auto|trap|soft|sideband   how triggers are watched: see set_mode()
 *
 * The hardware writes the packets; trace.c has its registers. Each hart has
 * an encoder and a buffer of its own. Unless "all" is given the encoders
 * take only the program's addresses, so the kernel, the network process
 * and this server are not in a capture. On top of that a capture pauses
 * while the program is stopped for the debugger, from the trap that stops
 * it, and nothing reads a buffer that an encoder may still write.
 *
 * A stopped capture is described by a snapshot block in the layout of
 * Espressif's esp_riscv_trace component ("RVTS"), so that their decoder
 * can be used: tools/s31trace.py reads the block and the buffers through
 * gdb and writes a .esptrace file for esp-riscv-trace.
 *
 * All of this runs in the server's thread, except rv_debug_trap() and
 * rv_debug_stopped(), which the kernel calls from a trap with its lock.
 * What those share with the thread is changed under that lock.
 */
#include "kernel.h"
#include "s31_trace.h"

#ifdef NSK_DEBUG_SERVER

#define BUFFER 16384u               /* bytes, per hart */
#define TRIGGERS 8
#define CODE_LOW PROGRAM_BASE       /* where a trigger can be */
#define CODE_HIGH (PROGRAM_BASE + PROGRAM_SIZE)

enum { OFF, READY, CAPTURING, PAUSED, STOPPED };
enum { ENTER, EXIT, AT };
enum { AUTO, TRAP, SIDEBAND, SOFT };
enum { RESOLVED, WANTED, ASKED };   /* trigger.name: is its address known? */

struct trigger {
    uint8_t used, kind, stops, method, slot, armed, name;
    uint8_t phase;                  /* EXIT: 1 once the function is entered and the return is awaited */
    uint32_t address, back;         /* back: that return address */
    unsigned hits;
    char what[36];
};

/* Espressif's snapshot, version 1.0: esp_riscv_trace_snapshot.h */
struct snapshot {
    struct {
        uint32_t magic, write_seq, cores_addr, sha256_addr, params_addr;
        uint16_t target_id, chip_revision;
        uint8_t abi_major, abi_minor, desc_size, core_desc_size, core_count, capture_reason,
                sha256_size, params_size;
    } desc;
    struct {
        uint32_t buffer_addr, capacity, head_offset, resync_threshold, fifo_status_raw, intr_status_raw;
        uint8_t core_id, state, memory_mode, packet_format, address_mode, resync_mode, reserved0,
                head_valid, fifo_empty, memory_full, fifo_overflow, reserved1;
    } core[MAX_CPUS];
    uint8_t params[28];
};
_Static_assert(sizeof(struct snapshot) == 32 + 36 * MAX_CPUS + 28, "snapshot layout");

static struct trigger trig[TRIGGERS];
static struct snapshot snap;
static uint8_t *buffer[MAX_CPUS];
static uint8_t state, loop = 1, everything, mode, pending, present, settled;

static const char *const state_names[] = { "off", "ready", "capturing", "paused", "stopped" };

static uint64_t lock(void)
{
    uint64_t flags = irq_save();
    kernel_lock();
    return flags;
}

static void unlock(uint64_t flags)
{
    kernel_unlock();
    irq_restore(flags);
}

/* ---- with the kernel lock, also from a trap ---- */

static void begin_capture(void)
{
    if (state != READY) return;
    for (unsigned cpu = 0; cpu < MAX_CPUS; ++cpu) rv_trace_start(cpu);
    state = CAPTURING;
    pending = 0;
}

static void pause_capture(void)
{
    if (state != CAPTURING) return;
    for (unsigned cpu = 0; cpu < MAX_CPUS; ++cpu) rv_trace_freeze(cpu);
    state = PAUSED;
    settled = 0;
}

static void end_capture(void)
{
    if (state == OFF || state == STOPPED) return;
    if (state == CAPTURING)
        for (unsigned cpu = 0; cpu < MAX_CPUS; ++cpu) rv_trace_freeze(cpu);
    state = STOPPED;
    settled = pending = 0;
}

static uint32_t place(const struct trigger *t) { return t->phase ? t->back : t->address; }

static void watch(struct trigger *t, int on)
{
    if (t->method != TRAP && t->method != SIDEBAND) return;
    rv_trig_set(t->slot, on ? place(t) : 0,
                !on ? RV_TRIG_OFF : t->method == TRAP ? RV_TRIG_TRAP : t->stops ? RV_TRIG_TRACE_OFF : RV_TRIG_TRACE_ON);
}

/* The program is at the trigger's place. ra: its return address register. */
static void fire(struct trigger *t, uint32_t ra)
{
    ra &= ~1u;
    if (t->kind == EXIT && !t->phase && ra >= CODE_LOW && ra < CODE_HIGH) {
        t->phase = 1;                               /* entered: the same trigger now waits where it returns to */
        t->back = ra;
        watch(t, 1);
        return;
    }
    if (t->kind != EXIT || t->phase) {
        t->hits++;
        if (t->stops) end_capture();
        else begin_capture();
    }
    t->armed = t->phase = 0;                        /* once. "trace arm" for another time */
    watch(t, 0);
}

/* A breakpoint exception in a program. 1: it was a trigger of ours, and the
 * program goes on as if nothing had happened. */
int rv_debug_trap(struct frame *f)
{
    uint32_t pc = f->elr;
    for (struct trigger *t = trig; t < trig + TRIGGERS; ++t)
        if (t->used && t->armed && t->method == TRAP && place(t) == pc) {
            fire(t, f->x[30]);
            rv_trig_load();
            return 1;
        }
    /* No breakpoint instruction here: a trigger that this hart still had after it
     * was taken away or moved. rv_trap() has loaded the present ones by now. */
    const uint16_t *code = (const uint16_t *)pc;
    return !(code[0] == 0x9002 || (code[0] == 0x0073 && code[1] == 0x0010));
}

/* The program stops for its debugger, here and now. What the server does
 * next is not part of the capture. */
void rv_debug_stopped(void)
{
    pause_capture();
}

/* ---- the server's thread ---- */

/* Wait until the encoders have written what they had taken in, then
 * describe the capture. Only then may a buffer be read. */
static void settle(void)
{
    static const uint8_t params[28] = {
        [0] = 1, [1] = 28,                  /* version, size */
        [8] = 6,                            /* ecause_width */
        [12] = 1, [13] = 1, [14] = 1,       /* filter_excint, _privilege, _tval */
        [15] = 1, [16] = 32, [17] = 1,      /* iaddress_lsb, iaddress_width, iretire_width */
        [19] = 3, [20] = 1, [21] = 1,       /* itype_width, nocontext, notime */
        [22] = 2, [23] = 1, [26] = 1,       /* privilege_width, retires, taken_branches */
    };
    if ((state != PAUSED && state != STOPPED) || settled)
        return;
    int drained = 1;
    for (unsigned cpu = 0; cpu < MAX_CPUS && present; ++cpu)
        drained &= !rv_trace_stop(cpu);
    snap.desc.write_seq++;                          /* odd: do not trust it now */
    snap.desc.magic = 0x53545652;                   /* "RVTS" */
    snap.desc.cores_addr = (uint32_t)snap.core;
    snap.desc.params_addr = (uint32_t)snap.params;
    snap.desc.target_id = 0x20;                     /* the chip id of an ESP32-S31 image */
    snap.desc.abi_major = 1;
    snap.desc.desc_size = sizeof(snap.desc);
    snap.desc.core_desc_size = sizeof(snap.core[0]);
    snap.desc.core_count = MAX_CPUS;
    snap.desc.capture_reason = 1;                   /* stopped on request */
    snap.desc.params_size = sizeof(snap.params);
    memcpy(snap.params, params, sizeof(params));
    for (unsigned cpu = 0; cpu < MAX_CPUS; ++cpu) {
        struct rv_trace_status st;
        rv_trace_status(cpu, &st);
        uint32_t head = st.current - (uint32_t)buffer[cpu];
        int valid = !present || head <= BUFFER;     /* without an encoder: an empty buffer */
        memset(&snap.core[cpu], 0, sizeof(snap.core[cpu]));
        snap.core[cpu].buffer_addr = (uint32_t)buffer[cpu];
        snap.core[cpu].capacity = BUFFER;
        snap.core[cpu].head_offset = present && valid ? head : 0;
        snap.core[cpu].resync_threshold = 128;
        snap.core[cpu].fifo_status_raw = st.fifo;
        snap.core[cpu].intr_status_raw = st.intr;
        snap.core[cpu].core_id = cpu;
        snap.core[cpu].state = state == STOPPED ? 3 : 4;    /* stopped, frozen */
        snap.core[cpu].memory_mode = loop ? 2 : 1;
        snap.core[cpu].packet_format = 200;         /* E-Trace 2.0 */
        snap.core[cpu].address_mode = 1;            /* differences */
        snap.core[cpu].resync_mode = 2;             /* by packet count */
        snap.core[cpu].head_valid = valid;
        snap.core[cpu].fifo_empty = !present || (st.fifo_empty && drained);
        snap.core[cpu].memory_full = st.full;
        snap.core[cpu].fifo_overflow = st.overflow;
    }
    snap.desc.write_seq++;
    settled = 1;
}

/* The program has stopped for the debugger. Before the server touches the
 * program's code. */
void trace_stopped(void)
{
    uint64_t flags = lock();
    pause_capture();                                /* the kernel has, at the trap. This is for a stop without one. */
    unlock(flags);
    settle();
}

/* The program is about to run again. */
void trace_resumed(void)
{
    uint64_t flags = lock();
    if (state == PAUSED) {
        for (unsigned cpu = 0; cpu < MAX_CPUS; ++cpu) rv_trace_resume(cpu);
        state = CAPTURING;
    } else if (pending) {
        begin_capture();
    }
    unlock(flags);
}

/* 0: this memory is a buffer that an encoder may write at any moment. */
int trace_reading(uint32_t address, uint32_t n)
{
    for (unsigned cpu = 0; cpu < MAX_CPUS; ++cpu)
        if (buffer[cpu] && address < (uint32_t)buffer[cpu] + BUFFER && address + n > (uint32_t)buffer[cpu]) {
            if (state == READY || state == CAPTURING)
                return 0;
            settle();
            return 1;
        }
    return 1;
}

unsigned trace_soft(uint32_t *addresses, unsigned max)
{
    unsigned n = 0;
    for (struct trigger *t = trig; t < trig + TRIGGERS; ++t)
        if (t->used && t->armed && t->method == SOFT && n < max)
            addresses[n++] = place(t);
    return n;
}

int trace_soft_hit(int pid, int tid, uint32_t pc)
{
    for (struct trigger *t = trig; t < trig + TRIGGERS; ++t)
        if (t->used && t->armed && t->method == SOFT && place(t) == pc) {
            struct nsk_dbg_regs r;
            uint32_t ra = nsk_debug(NSK_DBG_GETREGS, pid, tid, (long)&r, 0) ? 0 : r.x[1];
            uint64_t flags = lock();
            fire(t, ra);
            unlock(flags);
            settle();
            return 1;
        }
    return 0;
}

/* The encoders, ready from the start of empty buffers. */
static int setup(void)
{
    for (unsigned cpu = 0; cpu < MAX_CPUS; ++cpu) {
        if (!buffer[cpu]) {
            uint64_t flags = lock();
            void *p = kmalloc(BUFFER);
            unlock(flags);
            if (!p || (uintptr_t)p >= PSRAM_BASE) {         /* the encoder is set up for on-chip memory */
                if (p) {
                    flags = lock();
                    kfree(p);
                    unlock(flags);
                }
                debug_say("trace: no on-chip memory for a %u byte buffer\n", BUFFER);
                return -ENOMEM;
            }
            buffer[cpu] = p;
        }
        memset(buffer[cpu], 0, BUFFER);             /* the decoder takes what follows the last packet for an older one */
        present = !rv_trace_setup(cpu, buffer[cpu], BUFFER, (loop ? RV_TRACE_LOOP : 0) | RV_TRACE_HALT |
                                  (mode == SIDEBAND ? RV_TRACE_SIDEBAND : 0));
        rv_trace_filter(cpu, everything ? 0 : CODE_LOW, everything ? 0 : CODE_HIGH);
    }
    if (!present)
        debug_say("trace: no encoder answers (an emulator?). Commands and triggers work, the buffers stay empty.\n");
    return 0;
}

static int busy(void)
{
    if (state != CAPTURING && state != PAUSED)
        return 0;
    debug_say("trace: a capture is %s. \"trace stop\" first.\n", state_names[state]);
    return 1;
}

/* With sideband triggers the encoder starts and stops without the kernel
 * hearing of it. */
static void look(void)
{
    struct rv_trace_status st;
    if (mode != SIDEBAND || !present || (state != READY && state != CAPTURING))
        return;
    rv_trace_status(0, &st);
    uint64_t flags = lock();
    if (state == READY && st.work == 1) state = CAPTURING;
    else if (state == CAPTURING && st.work == 0) end_capture();
    unlock(flags);
}

static int start(char *options, int program_stopped)
{
    if (busy())
        return -EBUSY;
    for (char *o = options; *o;) {
        char *end = o;
        while (*end && *end != ' ') ++end;
        unsigned n = end - o;
        if (n == 4 && !memcmp(o, "loop", 4)) loop = 1;
        else if (n == 7 && !memcmp(o, "nonloop", 7)) loop = 0;
        else if (n == 3 && !memcmp(o, "all", 3)) everything = 1;
        else if (n == 7 && !memcmp(o, "program", 7)) everything = 0;
        else {
            debug_say("trace start [loop|nonloop] [all|program]\n");
            return -EINVAL;
        }
        for (o = end; *o == ' '; ++o) {}
    }
    int rc = setup();
    if (rc)
        return rc;
    uint64_t flags = lock();
    state = READY;
    pending = 1;
    if (!program_stopped) begin_capture();
    unlock(flags);
    debug_say("trace: %s, %s, 2 x %u bytes, %s\n",
              program_stopped ? "starts when the program goes on" : "capturing",
              loop ? "the newest stays (loop)" : "until the buffer is full (nonloop)", BUFFER,
              everything ? "every address" : "the program's addresses only");
    return 0;
}

static void describe_cores(int with_addresses)
{
    static const char *const work[] = { "idle", "working", "waiting for the hart", "lost data" };
    for (unsigned cpu = 0; cpu < MAX_CPUS && buffer[cpu]; ++cpu) {
        struct rv_trace_status st;
        rv_trace_status(cpu, &st);
        uint32_t head = present ? st.current - (uint32_t)buffer[cpu] : 0;
        if (with_addresses)
            debug_say("cpu%u: buffer 0x%08x to 0x%08x, next write 0x%08x\n", cpu, (uint32_t)buffer[cpu],
                      (uint32_t)buffer[cpu] + BUFFER, (uint32_t)buffer[cpu] + (head <= BUFFER ? head : 0));
        debug_say("cpu%u: %s, %u bytes%s%s%s\n", cpu, present ? work[st.work] : "no encoder",
                  st.full && loop ? BUFFER : head <= BUFFER ? head : 0,
                  st.full ? loop ? ", wrapped: the oldest is gone" : ", full: the newest is missing" : "",
                  st.overflow || st.work == 3 ? ", packets lost in the encoder" : "",
                  present && !st.fifo_empty && state != CAPTURING ? ", not all written yet" : "");
    }
}

static void status(int info)
{
    look();
    settle();
    debug_say("trace: %s%s\n", state_names[state],
              state == READY ? pending ? ", starts when the program goes on" : ", waits for a start trigger" :
              state == PAUSED ? ", goes on with the program" : "");
    describe_cores(info);
    if (!info)
        return;
    if (!buffer[0]) {
        debug_say("No buffers yet: \"trace start\" or a start trigger makes them.\n");
        return;
    }
    debug_say("snapshot 0x%08x, %u bytes\n", (uint32_t)&snap, (unsigned)sizeof(snap));
    if (state == PAUSED || state == STOPPED)
        debug_say("To save it, in gdb:  nsk-trace dump <file>.esptrace   (source tools/s31trace.py), or\n"
                  "  dump binary memory snap.bin 0x%x 0x%x\n  dump binary memory cpu0.bin 0x%x 0x%x\n"
                  "  dump binary memory cpu1.bin 0x%x 0x%x\n"
                  "and  tools/s31trace.py pack snap.bin cpu0.bin cpu1.bin <file>.esptrace\n",
                  (uint32_t)&snap, (uint32_t)(&snap + 1), (uint32_t)buffer[0], (uint32_t)buffer[0] + BUFFER,
                  (uint32_t)buffer[1], (uint32_t)buffer[1] + BUFFER);
    else
        debug_say("The buffers can be read when the capture is paused or stopped.\n");
}

static int hex_value(const char *s, uint32_t *value)
{
    if (s[0] != '0' || (s[1] != 'x' && s[1] != 'X') || !s[2])
        return 0;
    uint32_t v = 0;
    for (s += 2; *s; ++s) {
        int d = *s >= '0' && *s <= '9' ? *s - '0' : (*s | 32) >= 'a' && (*s | 32) <= 'f' ? (*s | 32) - 'a' + 10 : -1;
        if (d < 0) return 0;
        v = v << 4 | d;
    }
    *value = v;
    return 1;
}

/* "read <0xaddress> <bytes>": a piece of the snapshot or of a buffer as hex
 * text. For a gdb that has no program to read memory from, as when the
 * program has ended: tools/s31trace.py asks this way then. */
static int read_out(char *arg)
{
    static const char digits[] = "0123456789abcdef";
    char text[2 * 480 + 2], *count = arg;
    uint32_t at = 0, n = 0;
    while (*count && *count != ' ') ++count;
    if (*count) *count++ = 0;
    for (; *count >= '0' && *count <= '9' && n < 1000; ++count) n = n * 10 + (*count - '0');
    int ok = hex_value(arg, &at) && n && n <= 480 && !*count;
    int ours = at >= (uint32_t)&snap && at + n <= (uint32_t)(&snap + 1);
    for (unsigned cpu = 0; cpu < MAX_CPUS && buffer[cpu]; ++cpu)
        ours |= at >= (uint32_t)buffer[cpu] && at + n <= (uint32_t)buffer[cpu] + BUFFER;
    if (!ok || !ours || !trace_reading(at, n)) {
        debug_say(!ok || !ours ? "trace read <0xaddress> <1 to 480 bytes>, inside the snapshot or a buffer\n" :
                  "trace: the buffers can be read when the capture is paused or stopped\n");
        return -EINVAL;
    }
    settle();
    for (uint32_t i = 0; i < n; ++i) {
        uint8_t byte = *(const uint8_t *)(at + i);
        text[2 * i] = digits[byte >> 4];
        text[2 * i + 1] = digits[byte & 15];
    }
    text[2 * n] = 0;
    debug_say("%s\n", text);
    return 0;
}

/* ---- triggers ---- */

static const char *const methods[] = { "", "hardware trigger", "hardware trigger to the encoder", "breakpoint instruction" };

static void describe(const struct trigger *t)
{
    char where[16] = "";
    uint32_t same;
    if (t->name == RESOLVED && !hex_value(t->what, &same)) ksnprintf(where, sizeof(where), " (0x%08x)", t->address);
    debug_say("%u: %s %s %s%s%s: ", (unsigned)(t - trig) + 1, t->stops ? "stop" : "start",
              t->kind == AT ? "at" : "when", t->what, where,
              t->kind == ENTER ? " is entered" : t->kind == EXIT ? " returns" : "");
    const char *is = !t->armed ? t->hits ? "fired" : "not armed" :
                     t->phase ? "armed, inside: waits for the return" : "armed";
    if (t->name != RESOLVED)
        debug_say("address not known%s\n", t->name == ASKED ? ", gdb has no such symbol" :
                  " yet, gdb is asked when it offers its symbols");
    else if (t->method == SOFT)
        debug_say("%s, %s\n", methods[t->method], is);
    else
        debug_say("%s %u, %s\n", methods[t->method], t->slot, is);
}

/* Give a trigger with an address its way of watching, and arm it. */
static int arm(struct trigger *t)
{
    int can = rv_trig_probe();
    unsigned taken = 0, slot = 0;
    for (struct trigger *o = trig; o < trig + TRIGGERS; ++o)
        if (o != t && o->used && o->name == RESOLVED && (o->method == TRAP || o->method == SIDEBAND))
            taken |= 1u << o->slot;
    while (slot < RV_TRIGGERS && (taken & 1u << slot)) ++slot;
    int method = mode == SOFT ? SOFT :
                 mode == SIDEBAND ? (t->kind != EXIT && (can & RV_TRIG_CAN_TRACE) && slot < RV_TRIGGERS ? SIDEBAND : 0) :
                 (can & RV_TRIG_CAN_TRAP) && slot < RV_TRIGGERS ? TRAP : mode == TRAP ? 0 : SOFT;
    if (!method) {
        if (slot == RV_TRIGGERS)
            debug_say("trace: all %u hardware triggers are in use\n", RV_TRIGGERS);
        else if (mode == SIDEBAND && t->kind == EXIT)
            debug_say("trace: a function's return is found by a trap: not in this mode\n");
        else
            debug_say("trace: this CPU's triggers cannot do that\n");
        return -ENOSPC;
    }
    uint64_t flags = lock();
    t->method = method;
    t->slot = slot;
    t->phase = 0;
    t->armed = 1;
    watch(t, 1);
    unlock(flags);
    rv_trig_kick();
    return 0;
}

static void disarm(struct trigger *t)
{
    uint64_t flags = lock();
    t->armed = t->phase = 0;
    watch(t, 0);
    unlock(flags);
}

/* A start trigger needs the encoders ready. */
static int ready_for(const struct trigger *t)
{
    if (t->stops || (state != OFF && state != STOPPED))
        return 0;
    int rc = setup();
    if (!rc) {
        uint64_t flags = lock();
        state = READY;
        pending = 0;
        unlock(flags);
    }
    return rc;
}

static int resolved(struct trigger *t, uint32_t address)
{
    if ((address & 1) || address < CODE_LOW || address >= CODE_HIGH) {
        debug_say("trace: 0x%08x is not an instruction of a program (0x%08x to 0x%08x)\n", address, CODE_LOW, CODE_HIGH);
        return -EINVAL;
    }
    t->address = address;
    int rc = arm(t);
    if (!rc) rc = ready_for(t);
    if (!rc) t->name = RESOLVED;
    else disarm(t);
    return rc;
}

/* stops, kind, then "<function>", "0x<address> [what to call it]" */
static int add(int stops, int kind, char *arg)
{
    struct trigger *t = trig;
    uint32_t address = 0;
    char *label = arg;
    while (*label && *label != ' ') ++label;
    if (*label) *label++ = 0;
    while (*label == ' ') ++label;
    if (!*arg) {
        debug_say("trace: a function name or 0x<address> is missing\n");
        return -EINVAL;
    }
    while (t < trig + TRIGGERS && t->used) ++t;
    if (t == trig + TRIGGERS) {
        debug_say("trace: %u triggers already. \"trace clear\" removes them.\n", TRIGGERS);
        return -ENOSPC;
    }
    int known = hex_value(arg, &address);
    int line = 0;
    for (const char *c = arg; *c; ++c) line |= *c == ':';
    if (!known && line) {
        /* Lines are in the debug information, which only the host has. */
        const char *op = stops ? "stop-at" : "on-at";
        debug_say("trace: a file:line needs gdb to find the address. With tools/s31trace.py loaded:\n"
                  "  nsk-trace %s %s\nor by hand:\n  info line %s\n  eval \"monitor trace %s 0x%%x\", $_\n"
                  "Without gdb:  riscv32-esp-elf-objdump -dl <program>.elf  lists the lines with their addresses,\n"
                  "and  riscv32-esp-elf-addr2line -e <program>.elf 0x<address>  names the line of one.\n",
                  op, arg, arg, op);
        return -EINVAL;
    }
    if (!known && strlen(arg) >= sizeof(t->what)) {
        debug_say("trace: that name is too long. Give the address: 0x...\n");
        return -EINVAL;
    }
    *t = (struct trigger){ .used = 1, .kind = kind, .stops = stops, .name = WANTED };
    ksnprintf(t->what, sizeof(t->what), "%s", known && *label ? label : arg);
    if (!known && !program_symbol(arg, &address))
        known = 1;
    int rc = 0;
    if (known && (rc = resolved(t, address))) {
        t->used = 0;
        return rc;
    }
    describe(t);
    if (!known)
        debug_say("No symbols here for it: the programs in the image are stripped. gdb is asked when it next offers\n"
                  "its symbols: when it connects to a program started with \"debug\", or loads the file again while\n"
                  "debugging one (file <program>.elf). At once:  eval \"monitor trace %s%s 0x%%x\", &%s\n",
                  kind == AT ? stops ? "stop-" : "on-" : stops ? "stop-on-" : "on-",
                  kind == ENTER ? "enter" : kind == EXIT ? "exit" : "at", arg);
    else if (kind == EXIT)
        debug_say("The return is found as the program runs: the trigger sits on the function's first instruction, reads\n"
                  "the return address there and moves to it. So it is approximate: with recursion the innermost return\n"
                  "fires it, after a tail call it fires when that other function returns, another thread that passes\n"
                  "the same return address fires it early, and an inlined copy of the function never fires it.\n");
    if (known && t->method == SOFT)
        debug_say("As a breakpoint instruction: it works while the program runs under this server (debug <program>),\n"
                  "which stops the program's threads for some milliseconds when it is reached.\n");
    return 0;
}

static void list(void)
{
    int any = 0;
    for (struct trigger *t = trig; t < trig + TRIGGERS; ++t)
        if (t->used) {
            describe(t);
            any = 1;
        }
    if (!any)
        debug_say("No triggers. trace on-enter|on-exit|stop-on-enter|stop-on-exit <function>, trace on-at|stop-at 0x<address>\n");
}

static void clear(void)
{
    for (struct trigger *t = trig; t < trig + TRIGGERS; ++t)
        if (t->used) {
            disarm(t);
            t->used = 0;
        }
    rv_trig_kick();
}

static int arm_all(void)
{
    int rc = 0, n = 0;
    if (busy())
        return -EBUSY;
    for (struct trigger *t = trig; t < trig + TRIGGERS && !rc; ++t)
        if (t->used && t->name == RESOLVED) {
            disarm(t);
            rc = arm(t);
            if (!rc) rc = ready_for(t);
            ++n;
        }
    if (!rc) debug_say("trace: %d trigger%s armed\n", n, n == 1 ? "" : "s");
    return rc;
}

static int set_mode(const char *arg)
{
    static const char *const names[] = { "auto", "trap", "sideband", "soft" };
    int can = rv_trig_probe();
    for (unsigned i = 0; *arg && i < 4; ++i)
        if (!strcmp(arg, names[i])) {
            if (i != mode && busy())
                return -EBUSY;
            for (struct trigger *t = trig; t < trig + TRIGGERS; ++t)
                if (t->used && i != mode) {
                    debug_say("trace: \"trace clear\" first: the triggers were set for another mode\n");
                    return -EBUSY;
                }
            if (i == SIDEBAND && !(can & RV_TRIG_CAN_TRACE)) {
                debug_say("trace: this CPU's triggers cannot tell the encoder\n");
                return -ENOSYS;
            }
            mode = i;
            if (state == READY) {
                uint64_t flags = lock();        /* the encoders were set up for the other mode */
                state = OFF;
                unlock(flags);
            }
            return 0;
        }
    debug_say("trace mode %s. How a trigger is watched:\n"
              "  trap      a hardware trigger of the CPU (%s) raises a breakpoint exception, which the kernel\n"
              "            answers in microseconds. The program's code is not changed; the capture shows the exception.\n"
              "  soft      a breakpoint instruction in the program's code. Only under the debug server, which stops\n"
              "            all the program's threads for milliseconds. Taken by itself when the CPU's triggers are in use.\n"
              "  sideband  the CPU's trigger tells the encoder itself: nothing is disturbed. This CPU %s.\n"
              "            Not tried on hardware. Not for function exits.\n"
              "  auto      trap, else soft\n",
              names[mode], can & RV_TRIG_CAN_TRAP ? "it has 4" : "none here",
              can & RV_TRIG_CAN_TRACE ? "accepts that" : "refuses that");
    return *arg ? -EINVAL : 0;
}

/* gdb offers its symbols: which names should it look up? */
const char *trace_symbol_wanted(int again)
{
    for (struct trigger *t = trig; t < trig + TRIGGERS; ++t) {
        if (t->used && t->name == ASKED && again) t->name = WANTED;
        if (t->used && t->name == WANTED) return t->what;
    }
    return 0;
}

void trace_symbol(const char *name, uint32_t address, int found)
{
    for (struct trigger *t = trig; t < trig + TRIGGERS; ++t)
        if (t->used && t->name == WANTED && !strcmp(t->what, name)) {
            t->name = ASKED;
            if (found && !resolved(t, address)) describe(t);
        }
}

int trace_command(char *text, int program_stopped)
{
    static const struct { const char *name; uint8_t stops, kind; } adds[] = {
        { "on-enter", 0, ENTER }, { "on-exit", 0, EXIT }, { "on-at", 0, AT },
        { "stop-on-enter", 1, ENTER }, { "stop-on-exit", 1, EXIT }, { "stop-at", 1, AT },
    };
    char *arg = text;
    while (*arg && *arg != ' ') ++arg;
    if (*arg) *arg++ = 0;
    while (*arg == ' ') ++arg;
    look();
    if (!strcmp(text, "start")) return start(arg, program_stopped);
    if (!strcmp(text, "stop")) {
        uint64_t flags = lock();
        end_capture();
        unlock(flags);
        status(0);
        return 0;
    }
    if (!strcmp(text, "off")) {                     /* and the memory goes back */
        uint64_t flags = lock();
        end_capture();
        state = OFF;
        unlock(flags);
        for (unsigned cpu = 0; cpu < MAX_CPUS && present; ++cpu) rv_trace_stop(cpu);
        for (unsigned cpu = 0; cpu < MAX_CPUS; ++cpu) {
            flags = lock();
            kfree(buffer[cpu]);
            buffer[cpu] = 0;
            unlock(flags);
        }
        memset(&snap, 0, sizeof(snap));
        return 0;
    }
    if (!strcmp(text, "status") || !*text) { status(0); return 0; }
    if (!strcmp(text, "info")) { status(1); return 0; }
    if (!strcmp(text, "triggers")) { list(); return 0; }
    if (!strcmp(text, "clear")) { clear(); return 0; }
    if (!strcmp(text, "arm")) return arm_all();
    if (!strcmp(text, "mode")) return set_mode(arg);
    if (!strcmp(text, "read")) return read_out(arg);
    for (unsigned i = 0; i < sizeof(adds) / sizeof(*adds); ++i)
        if (!strcmp(text, adds[i].name)) return add(adds[i].stops, adds[i].kind, arg);
    debug_say("trace start [loop|nonloop] [all|program] | stop | off | status | info\n"
              "trace triggers | clear | arm | mode [auto|trap|soft|sideband]\n"
              "trace on-enter|on-exit|stop-on-enter|stop-on-exit <function or 0xaddress>\n"
              "trace on-at|stop-at <0xaddress>\n");
    return -EINVAL;
}

#else
int rv_debug_trap(struct frame *f) { return 0; }
void rv_debug_stopped(void) {}
#endif
