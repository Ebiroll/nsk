/*
 * A gdb server, so that the console stays free. It starts and debugs the
 * running program (program.c) and receives program files:
 *     target extended-remote /dev/ttyUSB0          or <address>:2345
 *     remote put hello hello
 *     run
 * The hardware has no single step the kernel could use. A step is a
 * temporary breakpoint at each address the instruction may go to.
 * user/pdebug.c is the AArch64 counterpart.
 *
 * gdb is on UART1 or on a TCP port, chosen as the system runs:
 *     debug -t tcp[:port]      on the console; debug -t serial, debug -t
 *     monitor transport tcp    from gdb
 * Both are a struct transport below; packets and commands do not know
 * which one carries them. The choice is not changed while the program runs
 * under gdb or a packet is half received, and the new one is set up before
 * the old one is given up, so a network that is not there leaves the
 * serial port in use.
 *
 * One thread, "gdb", owns all of this file's state. The console's commands
 * (debug, trace) are messages to it. A second thread, "gdb-net", only
 * waits for the sockets to have something, which the network process
 * cannot tell by a pulse, and then sends a message too.
 *
 * "monitor trace ..." is in tracecmd.c.
 */
#include "kernel.h"
#include "s31_trace.h"

#ifdef NSK_DEBUG_SERVER
#include "s31_media.h"

#define PACKET 1024u
#define NOTE 2048u
#define PULSE_RX 1
#define BREAKPOINTS 32
#define SOFT 8
#define EBREAK 0x9002u          /* c.ebreak, also in place of a 4-byte instruction */
#define TCP_PORT 2345u

struct breakpoint { uint32_t at; uint16_t saved; };

struct transport {
    const char *name;
    int (*init)(unsigned port);                     /* also to change the port. On failure nothing has changed. */
    int (*poll_recv)(uint8_t *to, unsigned max);    /* what has arrived. 0: nothing more for now */
    void (*send)(const char *p, unsigned n);
    void (*close)(void);
};

/* What other threads of the kernel image ask the server. */
enum { ASK_DEBUG = 1, ASK_TRACE, ASK_NET };
struct ask {
    uint16_t type;
    int32_t ready[2];           /* ASK_NET: sockets with something to read, or -1 */
    char text[CMDLINE_LEN];     /* ASK_DEBUG: debug's arguments. ASK_TRACE: the command */
};

/* In PSRAM, as programs need that anyway. */
static struct state {
    char in[PACKET + 1], out[PACKET + 8];
    uint8_t data[2 * PACKET], rx[256];
    char note[NOTE];            /* the text a command answers with */
    unsigned note_len;
    int to_gdb;                 /* that text goes to gdb, not to the console */
    int len, tail;              /* len -1: between packets. tail: checksum digits to come */
    unsigned out_len;
    uint8_t sum, want;
    int running;                /* gdb waits for the program to stop */
    int thread;                 /* for registers and steps */
    int stepping, only;         /* as it was last let run: see go() */
    int started;                /* by gdb: it ends with the session */
    struct breakpoint bp[BREAKPOINTS], temp[2], soft[SOFT];
    unsigned nbp, ntemp, nsoft, inserted;
    const struct transport *next;   /* gdb asked for it: after the answer */
    uint8_t *file;
    unsigned file_size;
    char file_name[NAME_LEN];
} *g;
static volatile int coid;       /* to the server's channel. Other threads send on it. */
static int target;              /* pid, or 0 */
static const struct transport *link;

static void *psram_alloc(unsigned n)
{
    uint64_t flags = irq_save();
    kernel_lock();
    void *p = kmalloc_psram(n);
    kernel_unlock();
    irq_restore(flags);
    return p;
}

static void give_back(void *p)
{
    uint64_t flags = irq_save();
    kernel_lock();
    kfree(p);
    kernel_unlock();
    irq_restore(flags);
}

static void between_packets(void)
{
    g->len = -1;
    g->tail = 0;
    g->out_len = 0;
}

/* ---- the serial port ---- */

#ifdef DEBUG_TX
#define UART(off) REG(0x2038b000u + (off))
#define SIG_UART1 13u
#define IRQ_UART1 (32 + 10)
#define BAUD 115200u
#define XTAL 40000000u

static int serial_irq = -1, serial_masked;

static void update(void)
{
    UART(0x98) = 1;
    while (UART(0x98) & 1) {}
}

static void uart1_init(void)
{
    unsigned clock = 1 | 2 | 1 << 7;                    /* from XTAL, undivided */
    CLKRST(0x8c) = clock | 4 | 8;
    CLKRST(0x8c) = clock;
    UART(0x14) = XTAL / BAUD | (XTAL * 16ull / BAUD % 16) << 20;
    unsigned format = 3 << 2 | 1 << 4;                  /* 8N1 */
    UART(0x20) = format | 1 << 22 | 1 << 23;
    update();
    UART(0x20) = format;
    reg_field(0x2038b000u + 0x24, 0xff, 1);             /* interrupt from the first byte */
    update();
    pin_output(DEBUG_TX, SIG_UART1);
    pin_input(DEBUG_RX, SIG_UART1, 0);
    IO_MUX(DEBUG_RX) |= PIN_PULLUP;                     /* quiet with nothing connected */
}

static int serial_init(unsigned port)
{
    if (serial_irq < 0) {
        struct sigevent ev;
        SIGEV_PULSE_INIT(&ev, coid, 20, PULSE_RX, 0);
        int irq = InterruptAttachEvent(IRQ_UART1, &ev, 0);
        if (irq < 0) return irq;
        serial_irq = irq;
        uart1_init();
    }
    while (UART(0x1c) & 0xff) (void)UART(0);            /* what came while nobody listened */
    UART(0x10) = ~0u;
    UART(0x0c) = 1;
    if (serial_masked) InterruptUnmask(serial_irq, serial_irq);
    serial_masked = 0;
    return 0;
}

static int serial_poll_recv(uint8_t *to, unsigned max)
{
    unsigned n = 0;
    while (n < max && (UART(0x1c) & 0xff)) to[n++] = UART(0) & 0xff;
    return n;
}

static void serial_send(const char *p, unsigned n)
{
    while (n) {
        while (((UART(0x1c) >> 16) & 0xff) >= 120) delay(1);
        for (unsigned room = 120 - ((UART(0x1c) >> 16) & 0xff); room && n; --room, --n)
            UART(0) = (uint8_t)*p++;
    }
}

static void serial_close(void)
{
    UART(0x0c) = 0;                                     /* no more interrupts */
}

static const struct transport serial = { "serial", serial_init, serial_poll_recv, serial_send, serial_close };
#endif

/* ---- a TCP port ---- */

static int listener = -1, client = -1, tcp_ready;
static unsigned tcp_port;
static volatile int watched[2] = { -1, -1 };            /* for the gdb-net thread */

static void watch(void)
{
    __atomic_store_n(&watched[0], listener, __ATOMIC_RELEASE);
    __atomic_store_n(&watched[1], client, __ATOMIC_RELEASE);
}

static void tcp_drop(void)
{
    int fd = client;
    client = -1;
    tcp_ready = 0;
    watch();
    if (fd >= 0) io_close(fd);
}

static int tcp_init(unsigned port)
{
    if (listener >= 0 && port == tcp_port) return 0;
    int fd = ksock_listen(port);
    if (fd < 0) return fd;
    int old = listener;
    listener = fd;                                      /* a gdb that is connected stays */
    tcp_port = port;
    watch();
    if (old >= 0) io_close(old);
    return 0;
}

/* One read for each time gdb-net said that there is something. */
static int tcp_poll_recv(uint8_t *to, unsigned max)
{
    if (client < 0 || !tcp_ready) return 0;
    tcp_ready = 0;
    int n = ksock_recv(client, to, max);
    if (n <= 0) tcp_drop();                             /* gdb closed it. The port stays open for the next. */
    return n > 0 ? n : 0;
}

static void tcp_send(const char *p, unsigned n)
{
    if (client >= 0 && ksock_send(client, p, n) < 0) tcp_drop();
}

static void tcp_close(void)
{
    int fd = listener;
    tcp_drop();
    listener = -1;
    watch();
    if (fd >= 0) io_close(fd);
}

static const struct transport tcp = { "tcp", tcp_init, tcp_poll_recv, tcp_send, tcp_close };

/* The newest connection is the one: a gdb that went away without closing
 * must not keep the port. */
static void tcp_accept(void)
{
    int fd = ksock_accept(listener);
    if (fd < 0) return;
    tcp_drop();
    client = fd;
    watch();
    ksock_nodelay(fd);
    if (link == &tcp) between_packets();
}

/* The network process answers a wait for readable sockets by a reply, so a
 * thread has to do the waiting. It tells the server and looks again when
 * that has read. Sockets are the server's to open and close: a wait on one
 * that has gone ends by itself. */
static void *watcher(void *arg)
{
    int via = -1;
    for (;;) {
        struct ask a = { .type = ASK_NET, .ready = { -1, -1 } };
        int fds[2], n = 0;
        for (int i = 0; i < 2; ++i) {
            int fd = __atomic_load_n(&watched[i], __ATOMIC_ACQUIRE);
            if (fd >= 0) fds[n++] = fd;
        }
        if (n && via < 0) via = ksock_open();
        int ready = n && via >= 0 ? ksock_wait(via, fds, n, 2000) : -EAGAIN;
        if (ready < 0) {
            if (via >= 0 && ready != -EAGAIN && ready != -EBADF) {
                ConnectDetach(via);                     /* the network process may be a new one */
                via = -1;
            }
            delay(250);
            continue;
        }
        for (int i = 0; i < n; ++i)
            if (ready & 1 << i) a.ready[i] = fds[i];
        if (ready) MsgSend(coid, &a, sizeof(a), 0, 0);
    }
    return 0;
}

static void put(const char *p, unsigned n)
{
    if (link) link->send(p, n);
}

/* ---- packets ---- */

static const char digits[] = "0123456789abcdef";

static int hex(int c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 :
           c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static char *put_hex(char *out, const void *data, unsigned n)
{
    for (const uint8_t *p = data; n--; ++p) {
        *out++ = digits[*p >> 4];
        *out++ = digits[*p & 15];
    }
    *out = 0;
    return out;
}

static unsigned get_hex(const char **s, void *data, unsigned max)
{
    unsigned n = 0;
    for (; n < max && hex((*s)[0]) >= 0 && hex((*s)[1]) >= 0; *s += 2)
        ((uint8_t *)data)[n++] = hex((*s)[0]) << 4 | hex((*s)[1]);
    return n;
}

static uint32_t number(const char **s)
{
    uint32_t v = 0;
    for (; hex(**s) >= 0; ++*s) v = v << 4 | hex(**s);
    if (**s == ',' || **s == ':' || **s == ';' || **s == '=') ++*s;
    return v;
}

/* Binary data: } escapes the next byte. */
static unsigned unescape(const char *s, unsigned n, uint8_t *out)
{
    unsigned count = 0;
    while (n--) {
        char c = *s++;
        if (c == '}' && n) {
            c = *s++ ^ 0x20;
            --n;
        }
        out[count++] = c;
    }
    return count;
}

/* Send g->out + 1. It is kept in case gdb wants it again. */
static void send(void)
{
    unsigned n = strlen(g->out + 1);
    uint8_t sum = 0;
    g->out[0] = '$';
    for (unsigned i = 1; i <= n; ++i) sum += g->out[i];
    g->out[n + 1] = '#';
    g->out[n + 2] = digits[sum >> 4];
    g->out[n + 3] = digits[sum & 15];
    g->out_len = n + 4;
    put(g->out, g->out_len);
}

#define REPLY(...) (ksnprintf(g->out + 1, PACKET, __VA_ARGS__), send())

/* What a command has to say, to whoever gave it: gdb gets it when the
 * command is done (monitor()), the console at once. */
void debug_say(const char *format, ...)
{
    va_list ap;
    va_start(ap, format);
    unsigned at = g->to_gdb ? g->note_len : 0;
    if (at < NOTE - 1) {
        kvsnprintf(g->note + at, NOTE - at, format, ap);
        if (g->to_gdb) g->note_len = at + strlen(g->note + at);
        else kprintf("%s", g->note);
    }
    va_end(ap);
}

/* ---- the program's memory ---- */

static int readable(uint32_t a, uint32_t n)
{
    static const struct { uint32_t start, size; } area[] = {
        { 0x2f000000, 0x80000 }, { 0x2f800000, 0x50000 } };     /* SRAM, ROM */
    if (!trace_reading(a, n)) return 0;                         /* a trace buffer that is being written */
    for (int i = 0; i < 2; ++i)
        if (a - area[i].start <= area[i].size && n <= area[i].size - (a - area[i].start)) return 1;
    return a - PSRAM_BASE <= rv_psram_bytes && n <= rv_psram_bytes - (a - PSRAM_BASE);
}

static int writable(uint32_t a, uint32_t n)
{
    return readable(a, n) && a - 0x2f800000 >= 0x50000;
}

static uint16_t half(uint32_t a) { return readable(a, 2) ? *(uint16_t *)a : 0; }

static void patch(uint32_t a, uint16_t value)
{
    *(volatile uint16_t *)a = value;
    if (a >= PSRAM_BASE) rv_sync_code((void *)a, 2);
}

/* gdb's breakpoints, a step's, and trace triggers that are breakpoints. */
static struct breakpoint *patched(unsigned i)
{
    return i < g->nbp ? &g->bp[i] : i < g->nbp + g->ntemp ? &g->temp[i - g->nbp] :
           &g->soft[i - g->nbp - g->ntemp];
}

/* Breakpoints are in memory only while the program runs. */
static void insert(void)
{
    uint32_t at[SOFT];
    unsigned n = trace_soft(at, SOFT);
    g->nsoft = 0;
    for (unsigned i = 0; i < n; ++i)
        if (writable(at[i], 2)) g->soft[g->nsoft++].at = at[i];
    for (unsigned i = 0; i < g->nbp + g->ntemp + g->nsoft; ++i) {
        struct breakpoint *b = patched(i);
        b->saved = half(b->at);
        patch(b->at, EBREAK);
    }
    g->inserted = 1;
}

/* In the opposite order, for two at one address. */
static void restore(void)
{
    if (!g->inserted) return;
    for (unsigned i = g->nbp + g->ntemp + g->nsoft; i--;) {
        struct breakpoint *b = patched(i);
        patch(b->at, b->saved);
    }
    g->inserted = g->ntemp = g->nsoft = 0;
}

/* ---- stepping ---- */

static void stop_at(uint32_t a)
{
    if ((a & 1) || !writable(a, 2)) return;
    for (unsigned i = 0; i < g->ntemp; ++i)
        if (g->temp[i].at == a) return;
    if (g->ntemp < 2) g->temp[g->ntemp++].at = a;
}

static int32_t sign(uint32_t v, int bits) { return (int32_t)(v << (32 - bits)) >> (32 - bits); }
#define BITS(v, high, low) (((v) >> (low)) & ((2u << ((high) - (low))) - 1))

static uint32_t instruction(uint32_t pc)
{
    uint32_t i = half(pc);
    return (i & 3) == 3 ? i | (uint32_t)half(pc + 2) << 16 : i;
}

static int32_t branch_offset(uint32_t i)
{
    if ((i & 3) == 3)
        return sign(BITS(i, 31, 31) << 12 | BITS(i, 7, 7) << 11 | BITS(i, 30, 25) << 5 |
                    BITS(i, 11, 8) << 1, 13);
    return sign(BITS(i, 12, 12) << 8 | BITS(i, 6, 5) << 6 | BITS(i, 2, 2) << 5 |
                BITS(i, 11, 10) << 3 | BITS(i, 4, 3) << 1, 9);
}

static int is_branch(uint32_t i)
{
    return (i & 3) == 3 ? (i & 0x7f) == 0x63 : (i & 0xc003) == 0xc001;
}

/* Where the instruction at r->pc can go. */
static void predict(const struct nsk_dbg_regs *r)
{
    uint32_t pc = r->pc, i = instruction(pc), next = pc + ((i & 3) == 3 ? 4 : 2);
    if ((i & 0xf800707f) == 0x1000202f) {
        /* lr.w: a trap before the sc.w would make it fail. Run the sequence as one. */
        uint32_t out = 0;
        for (int k = 0; k < 16; ++k) {
            uint32_t j = instruction(next), at = next;
            next += (j & 3) == 3 ? 4 : 2;
            if (is_branch(j)) out = at + branch_offset(j);
            if ((j & 0xf800707f) == 0x1800202f) {
                stop_at(next);
                if (out > next) stop_at(out);
                return;
            }
        }
        next = pc + 4;
    }
    if (is_branch(i)) {
        stop_at(pc + branch_offset(i));
    } else if ((i & 0x7f) == 0x6f) {                            /* jal */
        next = pc + sign(BITS(i, 31, 31) << 20 | BITS(i, 19, 12) << 12 | BITS(i, 20, 20) << 11 |
                         BITS(i, 30, 21) << 1, 21);
    } else if ((i & 0x707f) == 0x67) {                          /* jalr */
        next = (r->x[BITS(i, 19, 15)] + sign(i >> 20, 12)) & ~1u;
    } else if ((i & 0x6003) == 0x2001) {                        /* c.jal, c.j */
        next = pc + sign(BITS(i, 12, 12) << 11 | BITS(i, 8, 8) << 10 | BITS(i, 10, 9) << 8 |
                         BITS(i, 6, 6) << 7 | BITS(i, 7, 7) << 6 | BITS(i, 2, 2) << 5 |
                         BITS(i, 11, 11) << 4 | BITS(i, 5, 3) << 1, 12);
    } else if ((i & 0xe07f) == 0x8002 && BITS(i, 11, 7)) {      /* c.jr, c.jalr */
        next = r->x[BITS(i, 11, 7)] & ~1u;
    }
    stop_at(next);
}

/* ---- the program ---- */

static int regs(int op, struct nsk_dbg_regs *r)
{
    return target ? nsk_debug(op, target, g->thread, (long)r, 0) : -ESRCH;
}

static int next_thread(int tid)
{
    struct nsk_dbg_regs r;
    while (++tid <= MAX_THREADS)
        if (!nsk_debug(NSK_DBG_GETREGS, target, tid, (long)&r, 0)) return tid;
    return 0;
}

static void ended(void)
{
    int code, sig;
    program_result(&code, &sig);
    target = g->running = g->inserted = g->ntemp = g->nsoft = 0;
    if (sig) REPLY("X%02x", sig);
    else REPLY("W%02x", code & 0xff);
}

static void report(void)
{
    struct nsk_dbg_status st;
    if (!target || nsk_debug(NSK_DBG_STATUS, target, (long)&st, 0, 0)) {
        target = 0;
        REPLY("W00");
        return;
    }
    int tid = st.tid ? st.tid : next_thread(0);
    if (g->stepping && st.signal == 5 && st.tid && st.tid != g->stepping) {
        /* Another thread ran into a step's breakpoint. That is not its concern. */
        int known = 0;
        for (unsigned i = 0; i < g->nbp; ++i) known |= g->bp[i].at == (uint32_t)st.addr;
        if (!known) tid = g->stepping;
    }
    g->stepping = 0;
    g->thread = tid;
    REPLY("T%02xthread:%x;", st.signal, tid);
}

/* The trace is frozen before the program's code is touched, and the
 * kernel has frozen it where the program stopped: what the server does is
 * not in a capture. */
static void halt(void)
{
    if (target) nsk_debug(NSK_DBG_STOP, target, 0, 0, 0);
    g->running = 0;
    trace_stopped();
    restore();
}

/* step: this thread steps. only: no other runs. */
static int go(int step, int only)
{
    struct nsk_dbg_regs r;
    g->stepping = step;
    g->only = only;
    g->ntemp = 0;
    if (step && !nsk_debug(NSK_DBG_GETREGS, target, step, (long)&r, 0)) predict(&r);
    insert();
    g->running = 1;
    trace_resumed();
    return nsk_debug(NSK_DBG_CONT, target, only, 0, 0);
}

/* Answered by the next stop. */
static void resume(int step, int only)
{
    if (!target) {
        REPLY("E01");
        return;
    }
    if (go(step, only)) {
        if (program_running() == target) {
            halt();
            report();
        } else {
            ended();
        }
    }
}

/* The program has stopped by itself. */
static void stopped(const struct nsk_dbg_status *st)
{
    uint32_t at = st->addr;
    int ours = 0;
    g->running = 0;
    trace_stopped();
    for (unsigned i = 0; i < g->nbp + g->ntemp; ++i) ours |= patched(i)->at == at;
    int trigger = st->signal == 5 && st->tid && trace_soft_hit(target, st->tid, at);
    restore();
    /* A trace trigger alone is nothing gdb asked for: on it goes, as it was going. */
    if (trigger && !ours && !go(g->stepping, g->only)) return;
    report();
}

static void attach(int pid)
{
    target = pid;
    g->nbp = g->ntemp = g->nsoft = g->inserted = g->stepping = 0;
    g->thread = next_thread(0);
}

/* ---- commands ---- */

static void run(const char *s)
{
    char line[CMDLINE_LEN];
    unsigned n = 0;
    if (target) {
        halt();
        nsk_kill(target);
        target = 0;
    }
    for (int first = 1;; first = 0) {
        if (!first) line[n++] = ' ';
        n += get_hex(&s, line + n, sizeof(line) - 2 - n);
        if (!n) {
            const char *name = program_last();
            n = strlen(name);
            memcpy(line, name, n);
        }
        if (*s++ != ';' || n >= sizeof(line) - 2) break;
    }
    line[n] = 0;
    int pid = program_start(line, 1);
    if (pid < 0 || nsk_debug(NSK_DBG_ATTACH, pid, coid, 0, 0)) {
        kprintf("gdb: cannot run %s: error %d\n", line, pid);
        REPLY("E%02x", -pid & 0xff);
        return;
    }
    g->started = 1;
    attach(pid);
    report();
}

static void resume_packet(const char *s)
{
    int step = 0, only = 0, others = 0;
    while (*s == ';') {
        char action = *++s;
        if (action) ++s;
        if (action == 'C' || action == 'S') while (hex(*s) >= 0) ++s;
        int tid = 0;
        if (*s == ':') {
            ++s;
            if (*s == '-') s += 2;
            else {
                tid = 0;
                for (; hex(*s) >= 0; ++s) tid = tid << 4 | hex(*s);
            }
        }
        if (action == 's' || action == 'S') {
            if (!step) step = tid ? tid : g->thread;
            if (tid) only = tid;
            else others = 1;
        } else if (tid) {
            if (only) others = 1;
            else only = tid;
        } else {
            others = 1;
        }
    }
    resume(step, others ? 0 : only);
}

/* gdb's "remote put": one file at a time, kept in PSRAM until it is replaced. */
static void file_packet(const char *s, unsigned n)
{
    if (!strncmp(s, "setfs:", 6)) {
        REPLY("F0");
    } else if (!strncmp(s, "open:", 5)) {
        s += 5;
        unsigned len = get_hex(&s, g->file_name, sizeof(g->file_name) - 1);
        g->file_name[len] = 0;
        ++s;
        uint32_t flags = number(&s);
        if ((flags & 3) != 1 || *g->file_name == '/' || !len) {
            REPLY("F-1,%x", (flags & 3) != 1 ? 2 : 22);         /* files cannot be read back */
            return;
        }
        if (!g->file) g->file = psram_alloc(PROGRAM_SIZE);
        g->file_size = 0;
        if (g->file) REPLY("F1");
        else REPLY("F-1,c");
    } else if (!strncmp(s, "pwrite:", 7) && g->file) {
        const char *p = s + 7;
        number(&p);
        uint32_t at = number(&p);
        unsigned count = unescape(p, n - (p - s), g->data);
        if (at > PROGRAM_SIZE || count > PROGRAM_SIZE - at) {
            REPLY("F-1,1b");
            return;
        }
        memcpy(g->file + at, g->data, count);
        if (at + count > g->file_size) g->file_size = at + count;
        REPLY("F%x", count);
    } else if (!strncmp(s, "close:", 6) && g->file) {
        void *exact = psram_alloc(g->file_size + 1);
        int rc = exact ? 0 : -ENOMEM;
        if (exact) {
            memcpy(exact, g->file, g->file_size);
            rc = program_store(g->file_name, exact, g->file_size);
            if (rc) give_back(exact);
        }
        give_back(g->file);
        g->file = 0;
        if (rc) REPLY("F-1,%x", -rc);
        else REPLY("F0");
    } else {
        REPLY("F-1,16");
    }
}

static void target_xml(const char *s)
{
    char *out = (char *)g->data, *p = out;
    unsigned room = sizeof(g->data);
    const char *colon = s;
    while (*colon && *colon != ':') ++colon;
    if (*colon) ++colon;
    unsigned at = number(&colon), len = number(&colon);
    int n = ksnprintf(p, room, "<target><architecture>riscv:rv32</architecture>"
                      "<feature name=\"org.gnu.gdb.riscv.cpu\">");
    for (int i = 0; i < 32; ++i)
        n += ksnprintf(p + n, room - n, "<reg name=\"x%d\" bitsize=\"32\"/>", i);
    n += ksnprintf(p + n, room - n, "<reg name=\"pc\" bitsize=\"32\" type=\"code_ptr\"/></feature></target>");
    if (at > (unsigned)n) at = n;
    if (len > PACKET - 16) len = PACKET - 16;
    char last = len >= n - at ? 'l' : 'm';
    if (len > n - at) len = n - at;
    g->out[1] = last;
    memcpy(g->out + 2, out + at, len);
    g->out[2 + len] = 0;
    send();
}

static char *skip(char *s)
{
    while (*s == ' ') ++s;
    return s;
}

/* Is s this word, alone or with more after a space? Then that is *rest. */
static int word(char *s, const char *name, char **rest)
{
    unsigned n = strlen(name);
    if (strncmp(s, name, n) || (s[n] && s[n] != ' ')) return 0;
    *rest = skip(s + n);
    return 1;
}

static void port_text(void)
{
    if (link == &tcp) {
        uint32_t a = ksock_address();
        debug_say("TCP port %u, address %u.%u.%u.%u, %s\n", tcp_port, a & 255, (a >> 8) & 255, (a >> 16) & 255,
                  a >> 24, client >= 0 ? "a gdb is connected" : "no gdb connected");
    }
#ifdef DEBUG_TX
    else if (link == &serial)
        debug_say("UART1, TX GPIO%d, RX GPIO%d, %d baud\n", DEBUG_TX, DEBUG_RX, BAUD);
#endif
    else
        debug_say("none. With the network up: debug -t tcp[:port]\n");
}

static void use(const struct transport *t)
{
    if (link && link != t) link->close();
    link = t;
    g->next = 0;
    between_packets();
}

/* "", serial, tcp or tcp:<port>. gdb's own request takes effect when it
 * has its answer, on the port it asked on. */
static int transport_command(char *arg, int from_gdb)
{
    const struct transport *t = 0;
    unsigned port = TCP_PORT;
    if (!*arg) {
        debug_say("Debug port: ");
        port_text();
        return 0;
    }
#ifdef DEBUG_TX
    if (!strcmp(arg, "serial")) t = &serial;
#endif
    if (!strncmp(arg, "tcp", 3) && (!arg[3] || arg[3] == ':')) {
        const char *end = arg + 3;
        long value = arg[3] ? strtol_simple(arg + 4, &end) : TCP_PORT;
        if (*end || value < 1 || value > 65535) arg = "";
        else t = &tcp, port = value;
    }
    if (!t) {
        debug_say(strcmp(arg, "serial") ? "The debug port is serial or tcp[:port]\n" :
                  "This kit has no pins for a serial debug port\n");
        return -EINVAL;
    }
    /* Not under a session that waits for the program, nor inside a packet. */
    if (g->running || (!from_gdb && (g->len >= 0 || g->tail))) {
        debug_say("gdb is busy with the program on the present port. Stop it there first (Ctrl-C), or here: debug\n");
        return -EBUSY;
    }
    int rc = t->init(port);
    if (rc) {
        debug_say(rc == -ENOSYS ? "No network process: join a network first (wifi join ...). " :
                  "The %s port cannot be used: error %d. ", t->name, rc);
        debug_say("The debug port stays: ");
        port_text();
        return rc;
    }
    if (from_gdb && t != link) g->next = t;
    else use(t);
    if (g->next) debug_say("After this answer the debug port is %s%s\n", t->name,
                           t == &tcp ? ": connect there" : "");
    else {
        debug_say("Debug port: ");
        port_text();
    }
    return 0;
}

/* gdb's "monitor ...". The text of the answer goes first, as console
 * output packets. */
static void monitor(const char *s)
{
    char *text = (char *)g->data, *rest;
    text[get_hex(&s, text, CMDLINE_LEN - 1)] = 0;
    text = skip(text);
    g->to_gdb = 1;
    g->note_len = 0;
    if (word(text, "trace", &rest)) trace_command(rest, target && !g->running);
    else if (word(text, "transport", &rest)) transport_command(rest, 1);
    else debug_say("monitor trace ...                       instruction traces: monitor trace help\n"
                   "monitor transport [serial|tcp[:port]]   where gdb connects\n");
    g->to_gdb = 0;
    for (unsigned at = 0; at < g->note_len;) {
        unsigned n = g->note_len - at;
        if (n > (PACKET - 8) / 2) n = (PACKET - 8) / 2;
        g->out[1] = 'O';
        put_hex(g->out + 2, g->note + at, n);
        send();
        at += n;
    }
    REPLY("OK");
    if (g->next) use(g->next);
}

/* gdb offers to look up symbols. The trace triggers may want some. */
static void symbols(const char *s)
{
    int first = s[0] == ':' && !s[1];           /* "qSymbol::". An answer is value:name, the value empty if unknown */
    if (!first) {
        char name[40];
        uint32_t value = 0;
        int found = hex(*s) >= 0;
        for (; hex(*s) >= 0; ++s) value = value << 4 | hex(*s);
        if (*s == ':') ++s;
        name[get_hex(&s, name, sizeof(name) - 1)] = 0;
        trace_symbol(name, value, found);
    }
    const char *want = trace_symbol_wanted(first);
    if (!want) {
        REPLY("OK");
        return;
    }
    char *out = g->out + 1 + ksnprintf(g->out + 1, PACKET, "qSymbol:");
    put_hex(out, want, strlen(want));
    send();
}

static void query(const char *s)
{
    if (!strncmp(s, "qRcmd,", 6)) {
        monitor(s + 6);
    } else if (!strncmp(s, "qSymbol:", 8)) {
        symbols(s + 8);
    } else if (!strncmp(s, "qSupported", 10)) {
        REPLY("PacketSize=%x;vContSupported+;qXfer:features:read+", PACKET);
    } else if (!strncmp(s, "qXfer:features:read:target.xml:", 31)) {
        target_xml(s + 20);
    } else if (!strcmp(s, "qC")) {
        if (target) REPLY("QC%x", g->thread);
        else REPLY("");
    } else if (!strcmp(s, "qfThreadInfo")) {
        char *out = g->out + 1;
        unsigned n = 0;
        for (int t = 0; target && (t = next_thread(t));)
            n += ksnprintf(out + n, PACKET - n, "%s%x", n ? "," : "m", t);
        if (n) send();
        else REPLY("l");
    } else if (!strcmp(s, "qsThreadInfo")) {
        REPLY("l");
    } else if (!strncmp(s, "qThreadExtraInfo,", 17)) {
        char text[48];
        s += 17;
        int tid = number(&s);
        if (!target || nsk_debug(NSK_DBG_THREAD, target, tid, (long)text, sizeof(text)) < 0) *text = 0;
        put_hex(g->out + 1, text, strlen(text));
        send();
    } else if (!strncmp(s, "qAttached", 9)) {
        REPLY("%d", !g->started);       /* 0: gdb ends the program when it quits */
    } else {
        REPLY("");
    }
}

static void command(char *p, unsigned n)
{
    const char *s = p + 1;
    struct nsk_dbg_regs r;
    switch (*p) {
    case '!':
        REPLY("OK");
        return;
    case '?':
        g->stepping = 0;
        report();
        return;
    case 'g':
        if (regs(NSK_DBG_GETREGS, &r)) break;
        put_hex(g->out + 1, &r, sizeof(r));
        send();
        return;
    case 'G':
        if (regs(NSK_DBG_GETREGS, &r) || get_hex(&s, &r, sizeof(r)) != sizeof(r) ||
            regs(NSK_DBG_SETREGS, &r)) break;
        REPLY("OK");
        return;
    case 'p':
    case 'P': {
        unsigned i = number(&s);
        if (i > 32 || regs(NSK_DBG_GETREGS, &r)) break;
        uint32_t *w = (uint32_t *)&r + i;
        if (*p == 'p') {
            put_hex(g->out + 1, w, 4);
            send();
            return;
        }
        if (get_hex(&s, w, 4) != 4 || regs(NSK_DBG_SETREGS, &r)) break;
        REPLY("OK");
        return;
    }
    case 'm': {
        uint32_t at = number(&s), len = number(&s);
        if (len > (PACKET - 8) / 2) len = (PACKET - 8) / 2;
        if (!readable(at, len)) break;
        put_hex(g->out + 1, (void *)at, len);
        send();
        return;
    }
    case 'M':
    case 'X': {
        uint32_t at = number(&s), len = number(&s);
        unsigned got = *p == 'M' ? get_hex(&s, g->data, sizeof(g->data)) :
                       unescape(s, n - (s - p), g->data);
        if (got != len || !writable(at, len)) break;
        memcpy((void *)at, g->data, len);
        if (len && at >= PSRAM_BASE) rv_sync_code((void *)at, len);
        REPLY("OK");
        return;
    }
    case 'Z':
    case 'z': {
        if (p[1] != '0') {
            REPLY("");                  /* no hardware breakpoints and watchpoints */
            return;
        }
        s += 2;
        uint32_t at = number(&s);
        unsigned i = 0;
        while (i < g->nbp && g->bp[i].at != at) ++i;
        if (*p == 'z') {
            if (i < g->nbp) g->bp[i] = g->bp[--g->nbp];
        } else if (i == g->nbp) {
            if (g->nbp == BREAKPOINTS || (at & 1) || !writable(at, 2)) break;
            g->bp[g->nbp++].at = at;
        }
        REPLY("OK");
        return;
    }
    case 'c':
        resume(0, 0);
        return;
    case 's':
        resume(g->thread, 0);
        return;
    case 'H': {
        s = p + 2;
        int tid = *s == '-' ? 0 : number(&s);
        if (p[1] == 'g' && tid) g->thread = tid;
        REPLY("OK");
        return;
    }
    case 'T':
        g->data[0] = 0;
        if (!target || nsk_debug(NSK_DBG_THREAD, target, number(&s), (long)g->data, 32) < 0) break;
        REPLY("OK");
        return;
    case 'v':
        if (!strcmp(p, "vCont?")) REPLY("vCont;c;C;s;S");
        else if (!strncmp(p, "vCont", 5)) resume_packet(p + 5);
        else if (!strncmp(p, "vRun;", 5)) run(p + 5);
        else if (!strncmp(p, "vFile:", 6)) file_packet(p + 6, n - 6);
        else if (!strncmp(p, "vKill", 5)) {
            if (target) nsk_kill(target);
            target = 0;
            REPLY("OK");
        } else REPLY("");
        return;
    case 'D':
        if (target) {
            nsk_debug(NSK_DBG_ATTACH, target, 0, 0, 0);
            trace_resumed();
            nsk_debug(NSK_DBG_CONT, target, 0, 0, 0);
        }
        target = 0;
        REPLY("OK");
        return;
    case 'k':
        if (target) nsk_kill(target);
        target = 0;
        return;                         /* no answer */
    case 'q':
        query(p);
        return;
    default:
        REPLY("");                      /* not supported. gdb has other ways */
        return;
    }
    REPLY("E01");
}

static void input(int c)
{
    if (g->tail) {
        g->want = g->want << 4 | (hex(c) & 15);
        if (--g->tail) return;
        unsigned n = g->len;
        g->len = -1;
        if (g->want != g->sum) {
            put("-", 1);
            return;
        }
        put("+", 1);
        g->in[n] = 0;
        if (g->running) halt();         /* a new session: the old gdb went away */
        command(g->in, n);
    } else if (c == '$') {
        g->len = g->sum = 0;
    } else if (g->len < 0) {
        if (c == 3 && g->running && target) nsk_debug(NSK_DBG_STOP, target, 0, 0, 0);
        else if (c == '-' && g->out_len && !g->running) put(g->out, g->out_len);
    } else if (c == '#') {
        g->tail = 2;
    } else if (g->len < PACKET) {
        g->sum += c;
        g->in[g->len++] = c;
    } else {
        g->len = -1;                    /* too long: gdb sends it again */
    }
}

/* All that has arrived. */
static void feed(void)
{
    const struct transport *from = link;
    int n;
    while (link == from && (n = link->poll_recv(g->rx, sizeof(g->rx))) > 0)
        for (int i = 0; i < n && link == from; ++i)     /* after a change of port the rest is nobody's */
            input(g->rx[i]);
}

static void where(void)
{
    if (link == &tcp) {
        uint32_t a = ksock_address();
        kprintf("%s is stopped. Debug port: TCP %u.%u.%u.%u:%u\n"
                "  gdb <program>.elf -ex 'target extended-remote %u.%u.%u.%u:%u'\n", program_last(),
                a & 255, (a >> 8) & 255, (a >> 16) & 255, a >> 24, tcp_port,
                a & 255, (a >> 8) & 255, (a >> 16) & 255, a >> 24, tcp_port);
        return;
    }
#ifdef DEBUG_TX
    if (link == &serial) {
        kprintf("%s is stopped. Debug port: UART1, TX GPIO%d, RX GPIO%d, %d baud\n"
                "  gdb <program>.elf -ex 'target extended-remote <port>'\n", program_last(),
                DEBUG_TX, DEBUG_RX, BAUD);
        return;
    }
#endif
    kprintf("%s is stopped. There is no debug port yet: debug -t tcp[:port]\n", program_last());
}

/* debug [-t serial|tcp[:port]] [program [arguments]]. Without a program:
 * the one that runs. */
static int console_debug(char *text)
{
    char *rest;
    if (word(text, "-t", &rest)) {
        char *more = rest;
        while (*more && *more != ' ') ++more;
        if (*more) *more++ = 0;
        int rc = transport_command(rest, 0);
        text = skip(more);
        if (rc || !*text) return rc;
    }
    if (!*text && g->running) halt();   /* from a gdb that waits for it: its breakpoints come out */
    int pid = *text ? program_start(text, 1) : program_running();
    if (pid <= 0) return pid ? pid : -ESRCH;
    int rc = nsk_debug(NSK_DBG_ATTACH, pid, coid, 0, 0);
    if (rc) return rc;
    if (!*text) nsk_debug(NSK_DBG_STOP, pid, 0, 0, 0);
    g->started = 0;
    attach(pid);
    where();
    return 0;
}

static void *server(void *arg)
{
    union { struct _pulse pulse; struct ask ask; } in;
    int chid = ChannelCreate(0);
    coid = ConnectAttach(0, 0, chid, 0, 0);
    if (chid < 1 || coid < 1) {
        kprintf("gdb server: no channel\n");
        return 0;
    }
#ifdef DEBUG_TX
    if (serial_init(0)) kprintf("gdb server: no interrupt for UART1\n");
    else link = &serial;
#endif
    for (;;) {
        struct _msg_info info;
        struct nsk_dbg_status st;
        int rcvid = MsgReceive(chid, &in, sizeof(in), &info);
        if (rcvid < 0) continue;
        if (rcvid) {
            /* From the console's thread or gdb-net. A program has no business here. */
            int rc = -EINVAL;
            in.ask.text[sizeof(in.ask.text) - 1] = 0;
            if (info.pid || info.msglen < (int)sizeof(in.ask)) rc = -EPERM;
            else if (in.ask.type == ASK_DEBUG) rc = console_debug(in.ask.text);
            else if (in.ask.type == ASK_TRACE) rc = trace_command(in.ask.text, target && !g->running);
            else if (in.ask.type == ASK_NET) {
                rc = 0;
                for (int i = 0; i < 2; ++i) {
                    int fd = in.ask.ready[i];
                    if (fd < 0) continue;
                    if (fd == listener) tcp_accept();
                    else if (fd == client) tcp_ready = 1;
                }
                /* While the serial port is in use a gdb may connect, but is not heard:
                 * what it sends is read and dropped, so that it sees the port is not dead. */
                if (link == &tcp) feed();
                else if (tcp_ready) tcp_poll_recv(g->rx, sizeof(g->rx));
            }
            MsgReply(rcvid, rc, 0, 0);
        } else if (in.pulse.code == PULSE_RX) {
#ifdef DEBUG_TX
            for (int more = 1; more && link == &serial;) {
                feed();
                UART(0x10) = 1;
                more = UART(0x1c) & 0xff;
            }
            if (link == &serial) InterruptUnmask(serial_irq, serial_irq);
            else serial_masked = 1;                     /* until it is the port again */
#endif
        } else if (in.pulse.value.sival_int != target || !g->running) {
            /* Its stop was asked for or is known already. */
            if (in.pulse.code == NSK_PULSE_EXITED && in.pulse.value.sival_int == target) target = 0;
        } else if (in.pulse.code == NSK_PULSE_STOPPED) {
            if (nsk_debug(NSK_DBG_STATUS, target, (long)&st, 0, 0) || !st.stopped) continue;
            stopped(&st);
        } else if (in.pulse.code == NSK_PULSE_EXITED) {
            ended();
        }
    }
}

static int thread(void *(*entry)(void *), const char *name)
{
    void *stack = psram_alloc(DEFAULT_STACK);
    if (!stack) return -ENOMEM;
    struct _thread_attr attr = { .__stackaddr = stack, .__stacksize = DEFAULT_STACK,
                                 .__param.sched_priority = 20 };
    int tid = ThreadCreate(0, entry, 0, &attr);
    if (tid < 1) return -EAGAIN;
    pthread_setname_np(tid, name);
    return 0;
}

int debug_start(void)
{
    if (!rv_psram_bytes) return 0;      /* and no programs */
    g = psram_alloc(sizeof(*g));
    if (!g) return -ENOMEM;
    memset(g, 0, sizeof(*g));
    g->len = -1;
    int rc = thread(server, "gdb");
    if (!rc) rc = thread(watcher, "gdb-net");
    return rc;
}

/* The console's commands are done by the server's thread. */
static int ask(int type, const char *text)
{
    struct ask a = { .type = type };
    if (!g || coid < 1) {
        kprintf("The debugger needs PSRAM\n");
        return -ENODEV;
    }
    if (strlen(text) >= sizeof(a.text)) return -EINVAL;
    memcpy(a.text, text, strlen(text) + 1);
    return MsgSend(coid, &a, sizeof(a), 0, 0);
}

int debug_command(const char *cmdline) { return ask(ASK_DEBUG, cmdline); }
int debug_trace(const char *command) { return ask(ASK_TRACE, command); }
#else
int debug_start(void) { return 0; }
int debug_command(const char *cmdline)
{
    kprintf("No debug server in this build\n");
    return -ENODEV;
}
int debug_trace(const char *command) { return debug_command(command); }
#endif
