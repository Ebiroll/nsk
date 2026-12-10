/*
 * pdebug: a gdb server for one process, over TCP. The shell's
 *     debug /proc/boot/hello
 * starts the program stopped before its first instruction and then this
 * program, which waits for gdb on port 2345. On the PC:
 *     gdb-multiarch build/rpi4/user/hello -ex "target remote <address>:2345"
 * Breakpoints, stepping, registers, memory, backtraces and Ctrl-C work; so
 * does catching a fault where it happens. (QNX's pdebug speaks its own
 * protocol to QNX's gdb; this one speaks gdb's standard remote protocol.)
 *
 * arg0 = pid of the (stopped) process, arg1 = TCP port.
 *
 * All threads of the process stop and continue together. Registers are the
 * general ones; FP/SIMD registers are reported as unavailable.
 */
#ifdef __USAGE
%C - a gdb server for one process, over TCP

Started by the shell: debug [-p port] <program> [a0 [a1]]
                      debugio ... (with I/O privilege, for drivers)
Then on the PC:
  gdb-multiarch build/<board>/user/<program> -ex "target remote <board>:2345"
#endif
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <nsk.h>
#include "nskinfo.h"

#define PULSE_DATA      1               /* the reader thread has bytes from gdb */
#define PULSE_CLOSED    2
#define PKT_MAX         1024

static int pid, sock, chid, coid;
static int running;                     /* the process runs: the next stop goes to gdb */
static int cur_tid;                     /* the thread g, p and s work on */

/* bytes from gdb, filled by the reader thread */
static unsigned char inq[4096];
static unsigned in_head, in_tail;
static pthread_mutex_t in_lock = PTHREAD_MUTEX_INITIALIZER;

static void *reader(void *arg)
{
    unsigned char buf[256];
    (void)arg;
    for (;;) {
        long n = recv(sock, buf, sizeof(buf), 0);
        if (n <= 0) {
            MsgSendPulse(coid, 10, PULSE_CLOSED, 0);
            return 0;
        }
        pthread_mutex_lock(&in_lock);
        for (long i = 0; i < n; i++) {
            inq[in_head % sizeof(inq)] = buf[i];
            in_head++;
        }
        pthread_mutex_unlock(&in_lock);
        MsgSendPulse(coid, 10, PULSE_DATA, 0);
    }
}

static int in_get(void)
{
    int c = -1;
    pthread_mutex_lock(&in_lock);
    if (in_tail != in_head)
        c = inq[in_tail++ % sizeof(inq)];
    pthread_mutex_unlock(&in_lock);
    return c;
}

/* ---- hex and packets ---------------------------------------------------------- */

static const char hexdigits[] = "0123456789abcdef";

static int hexval(int c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 :
           c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static char *put_hex(char *out, const void *data, size_t n)    /* bytes in memory order */
{
    const unsigned char *p = data;
    while (n--) {
        *out++ = hexdigits[*p >> 4];
        *out++ = hexdigits[*p++ & 15];
    }
    *out = 0;
    return out;
}

static size_t get_hex(const char *in, void *data, size_t max)
{
    unsigned char *p = data;
    size_t n = 0;
    while (n < max && hexval(in[0]) >= 0 && hexval(in[1]) >= 0) {
        p[n++] = (unsigned char)(hexval(in[0]) << 4 | hexval(in[1]));
        in += 2;
    }
    return n;
}

static uint64_t get_num(const char **s)                         /* a big-endian hex number */
{
    uint64_t v = 0;
    while (hexval(**s) >= 0)
        v = v << 4 | (uint64_t)hexval(*(*s)++);
    return v;
}

static void send_packet(const char *body)
{
    static char out[PKT_MAX + 8];
    size_t n = strlen(body);
    unsigned sum = 0;
    out[0] = '$';
    memcpy(out + 1, body, n);
    for (size_t i = 0; i < n; i++)
        sum += (unsigned char)body[i];
    out[n + 1] = '#';
    out[n + 2] = hexdigits[(sum >> 4) & 15];
    out[n + 3] = hexdigits[sum & 15];
    send(sock, out, n + 4, 0);
}

/* ---- the process ---------------------------------------------------------------- */

static int first_thread(void)
{
    struct nsk_sys_info sys;
    struct nsk_thread_info t;
    nsk_info(NSK_INFO_SYS, 0, &sys);
    for (int i = 0; i < sys.max_threads; i++)
        if (!nsk_info(NSK_INFO_THREAD, i, &t) && t.pid == pid)
            return t.tid;
    return 0;
}

static void stop_reply(void)
{
    struct nsk_dbg_status st;
    char msg[64];
    if (nsk_debug(NSK_DBG_STATUS, pid, (long)&st, 0, 0)) {
        send_packet("W00");
        return;
    }
    cur_tid = st.tid ? st.tid : first_thread();
    snprintf(msg, sizeof(msg), "T%02xthread:%x;", st.signal, cur_tid);
    send_packet(msg);
}

/* gdb's register numbers for aarch64: 0-30 x, 31 sp, 32 pc, 33 cpsr (32 bits). */
static void command(char *p)
{
    static char out[PKT_MAX];
    struct nsk_dbg_regs r;
    const char *s = p + 1;

    switch (p[0]) {
    case '?':
        stop_reply();
        return;
    case 'g':
        if (nsk_debug(NSK_DBG_GETREGS, pid, cur_tid, (long)&r, 0)) {
            send_packet("E01");
            return;
        }
        put_hex(put_hex(out, &r, 33 * 8), &r.pstate, 4);
        send_packet(out);
        return;
    case 'G':
        if (!nsk_debug(NSK_DBG_GETREGS, pid, cur_tid, (long)&r, 0)) {
            uint32_t cpsr = (uint32_t)r.pstate;
            get_hex(s, &r, 33 * 8);
            if (get_hex(s + 33 * 16, &cpsr, 4) == 4)
                r.pstate = cpsr;
            nsk_debug(NSK_DBG_SETREGS, pid, cur_tid, (long)&r, 0);
        }
        send_packet("OK");
        return;
    case 'p': {
        unsigned n = (unsigned)get_num(&s);
        if (nsk_debug(NSK_DBG_GETREGS, pid, cur_tid, (long)&r, 0))
            send_packet("E01");
        else if (n < 33)
            put_hex(out, (uint64_t *)&r + n, 8), send_packet(out);
        else if (n == 33)
            put_hex(out, &r.pstate, 4), send_packet(out);
        else
            send_packet(n < 66 ? "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx" : "xxxxxxxx");   /* FP: not available */
        return;
    }
    case 'P': {
        unsigned n = (unsigned)get_num(&s);
        uint64_t v = 0;
        if (*s == '=' && n <= 33 && !nsk_debug(NSK_DBG_GETREGS, pid, cur_tid, (long)&r, 0)) {
            get_hex(s + 1, &v, 8);
            ((uint64_t *)&r)[n] = v;
            nsk_debug(NSK_DBG_SETREGS, pid, cur_tid, (long)&r, 0);
            send_packet("OK");
        } else {
            send_packet("E01");
        }
        return;
    }
    case 'm': {
        static unsigned char mem[(PKT_MAX - 8) / 2];
        uint64_t addr = get_num(&s);
        s += *s == ',';
        size_t len = (size_t)get_num(&s), done = 0;
        if (len > sizeof(mem))
            len = sizeof(mem);
        /* page by page, so that a read running into unmapped memory gives the first part */
        while (done < len) {
            size_t chunk = 4096 - ((addr + done) & 4095);
            if (chunk > len - done)
                chunk = len - done;
            if (nsk_debug(NSK_DBG_READ, pid, (long)(addr + done), (long)(mem + done), (long)chunk))
                break;
            done += chunk;
        }
        if (!done) {
            send_packet("E01");
            return;
        }
        put_hex(out, mem, done);
        send_packet(out);
        return;
    }
    case 'M': {
        static unsigned char mem[256];
        uint64_t addr = get_num(&s);
        s += *s == ',';
        size_t len = (size_t)get_num(&s);
        s += *s == ':';
        if (len > sizeof(mem) || get_hex(s, mem, len) != len ||
            nsk_debug(NSK_DBG_WRITE, pid, (long)addr, (long)mem, (long)len))
            send_packet("E01");
        else
            send_packet("OK");
        return;
    }
    case 'c':
    case 's':
        if (hexval(*s) >= 0 && !nsk_debug(NSK_DBG_GETREGS, pid, cur_tid, (long)&r, 0)) {
            r.pc = get_num(&s);                         /* resume at an address */
            nsk_debug(NSK_DBG_SETREGS, pid, cur_tid, (long)&r, 0);
        }
        running = 1;
        if (nsk_debug(NSK_DBG_CONT, pid, p[0] == 's' ? cur_tid : 0, 0, 0)) {
            running = 0;
            send_packet("W00");
        }
        return;                                         /* the answer is the next stop */
    case 'H':
        if (p[1] == 'g' && hexval(p[2]) >= 0) {
            s = p + 2;
            int tid = (int)get_num(&s);
            if (tid > 0)
                cur_tid = tid;
        }
        send_packet("OK");
        return;
    case 'T':
        send_packet("OK");
        return;
    case 'q':
        if (!strncmp(p, "qSupported", 10)) {
            snprintf(out, sizeof(out), "PacketSize=%x", PKT_MAX - 8);
            send_packet(out);
        } else if (!strcmp(p, "qC")) {
            snprintf(out, sizeof(out), "QC%x", cur_tid);
            send_packet(out);
        } else if (!strcmp(p, "qfThreadInfo")) {
            struct nsk_sys_info sys;
            struct nsk_thread_info t;
            char *o = out;
            nsk_info(NSK_INFO_SYS, 0, &sys);
            *o++ = 'm';
            for (int i = 0; i < sys.max_threads; i++)
                if (!nsk_info(NSK_INFO_THREAD, i, &t) && t.pid == pid)
                    o += snprintf(o, 12, "%s%x", o > out + 1 ? "," : "", t.tid);
            *o = 0;
            send_packet(out[1] ? out : "l");
        } else if (!strcmp(p, "qsThreadInfo")) {
            send_packet("l");
        } else if (!strncmp(p, "qAttached", 9)) {
            send_packet("0");                           /* gdb's "kill" and quit end the process */
        } else {
            send_packet("");
        }
        return;
    case 'D':
        nsk_debug(NSK_DBG_ATTACH, pid, 0, 0, 0);
        nsk_debug(NSK_DBG_CONT, pid, 0, 0, 0);
        send_packet("OK");
        printf("pdebug: gdb detached, pid %d runs on\n", pid);
        exit(0);
    case 'k':
        nsk_kill(pid);
        printf("pdebug: pid %d ended by gdb\n", pid);
        exit(0);
    default:
        send_packet("");                                /* not supported: gdb has fallbacks */
    }
}

/* Take what gdb sent: packets, acknowledgements, Ctrl-C. */
static void input(void)
{
    static char pkt[PKT_MAX + 1];
    static int len = -1, tail;          /* len -1: between packets; tail: checksum characters left */
    int c;

    while ((c = in_get()) >= 0) {
        if (tail) {
            if (!--tail) {
                send(sock, "+", 1, 0);
                pkt[len] = 0;
                len = -1;
                if (running)            /* gdb only sends Ctrl-C while the process runs */
                    continue;
                command(pkt);
            }
        } else if (len < 0) {
            if (c == '$')
                len = 0;
            else if (c == 3 && running)
                nsk_debug(NSK_DBG_STOP, pid, 0, 0, 0);  /* answered by the stop pulse */
        } else if (c == '#') {
            tail = 2;
        } else if (len < PKT_MAX) {
            pkt[len++] = (char)c;
        }
    }
}

int main(void)
{
    struct sockaddr_in any = { .sin_family = AF_INET };
    struct nsk_dbg_status st;
    int port = (int)__nsk_arg[1] ? (int)__nsk_arg[1] : 2345;

    pid = (int)__nsk_arg[0];
    pthread_setname_np(0, "pdebug");
    chid = ChannelCreate(0);
    coid = ConnectAttach(0, 0, chid, 0, 0);
    if (chid < 0 || coid < 0 || nsk_debug(NSK_DBG_STATUS, pid, (long)&st, 0, 0) ||
        nsk_debug(NSK_DBG_ATTACH, pid, coid, 0, 0)) {
        printf("pdebug: no process %d\n", pid);
        return 1;
    }
    if (!st.stopped)
        nsk_debug(NSK_DBG_STOP, pid, 0, 0, 0);

    any.sin_port = htons((uint16_t)port);
    int l = socket(AF_INET, SOCK_STREAM, 0);
    if (l < 0 || bind(l, (struct sockaddr *)&any, sizeof(any)) < 0 || listen(l, 1) < 0) {
        printf("pdebug: cannot listen on port %d (error %d)\n", port, errno);
        nsk_kill(pid);
        return 1;
    }
    printf("pdebug: pid %d (%s) is stopped; waiting for gdb on port %d:\n"
           "  gdb-multiarch <its ELF file> -ex \"target remote <this address>:%d\"\n",
           pid, st.name, port, port);
    sock = accept(l, 0, 0);
    close(l);
    if (sock < 0) {
        nsk_kill(pid);
        return 1;
    }
    cur_tid = first_thread();

    pthread_t t;
    pthread_create(&t, 0, reader, 0);
    for (;;) {
        struct _pulse pulse;
        if (MsgReceive(chid, &pulse, sizeof(pulse), 0) != 0)
            continue;
        if (pulse.code == PULSE_DATA) {
            input();
        } else if (pulse.code == NSK_PULSE_STOPPED && running) {
            running = 0;
            stop_reply();
        } else if (pulse.code == NSK_PULSE_EXITED) {
            if (running)
                send_packet("W00");
            printf("pdebug: pid %d has ended\n", pid);
            usleep(200000);
            return 0;
        } else if (pulse.code == PULSE_CLOSED) {        /* gdb went away: so does the process */
            nsk_kill(pid);
            printf("pdebug: connection closed, pid %d ended\n", pid);
            return 0;
        }
    }
}
