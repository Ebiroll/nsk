/*
 * telnetd: the remote shell. An ordinary program that uses sockets: it
 * listens on TCP port 23 and gives each connection a terminal device,
 * /dev/ttyp0 ..., with a shell on it. It serves that device with the same
 * _IO_READ and _IO_WRITE messages as the serial driver, and uses the same
 * line discipline (nsk_tty.h), so read() returns whole lines there too.
 *
 * Who echoes? Exactly one side, which is what stops the doubled characters:
 *   - A plain TCP client (nc, a script) sends finished lines and its own
 *     terminal has already shown them. We do not echo, and pass output
 *     through untouched (8-bit clean, "\n" stays "\n").
 *   - A Telnet client (telnet, PuTTY) opens with option negotiation. Then
 *     we answer WILL ECHO and WILL SUPPRESS-GO-AHEAD, the client sends
 *     each key as it is typed, and we echo and edit like the serial port.
 *
 * Per connection there are two threads:
 *   the device thread owns all state. It receives messages from the shell
 *       and its programs, and
 *   a reader thread, which blocks in recv() and passes what arrives to the
 *       device thread as a message (there is no select() yet).
 * The connection is closed when the last program has closed the terminal
 * (the shell exited); if the peer goes first, reads fail and the shell exits.
 */
#ifdef __USAGE
%C - the remote shell on TCP port 23 (started by init)

%C
Connect with telnet <board> or nc <board> 23. Turned off when
/sd/authorized_keys exists: then use ssh.
#endif
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>
#include <semaphore.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <nsk.h>
#include <nsk_tty.h>
#include "neutrino.h"
#include "iomsg.h"

#define PORT        23
#define SESSIONS    4
#define MAX_OPENS   16

#define TTY_INPUT   0x7001          /* reader thread -> device thread: bytes from the network */
#define TTY_HANGUP  0x7002          /* ... and: the peer is gone */

/* Telnet, RFC 854 */
#define IAC 255
#define DONT 254
#define DO 253
#define WONT 252
#define WILL 251
#define SB 250
#define IP 244
#define SE 240
#define OPT_ECHO 1
#define OPT_SGA 3

struct input { uint16_t type, len; char data[512]; };

struct session {
    int         n, chid, self;      /* self: the reader thread's connection to chid */
    char        dev[16];
    sem_t       start;
    int         busy, sock;
    struct tty  tty;
    int         telnet;             /* the client speaks Telnet: we echo */
    int         iac, iac_cmd;       /* where we are inside a Telnet command */
    uint8_t     answered[2][32];    /* options already refused, to never answer twice */
    int         hung;               /* the peer is gone */
    int         reader_done;
    int         reader;             /* rcvid of a read waiting for a line */
    uint32_t    reader_want;
    int         opens[MAX_OPENS], nopen, opened;
};

static struct session sessions[SESSIONS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static void net_send(struct session *s, const char *data, unsigned n)
{
    if (!s->hung && n && send(s->sock, data, n, 0) < 0)
        s->hung = 1;
}

/* Output from programs, and the echo. */
static void net_out(void *ctx, const char *data, unsigned n)
{
    struct session *s = ctx;
    char out[1024];
    unsigned len = 0;
    if (!s->telnet) {
        net_send(s, data, n);
        return;
    }
    for (unsigned i = 0; i < n; i++) {
        if (len > sizeof(out) - 2) {
            net_send(s, out, len);
            len = 0;
        }
        if (data[i] == '\n' && (i == 0 || data[i - 1] != '\r'))
            out[len++] = '\r';
        if ((unsigned char)data[i] == IAC)
            out[len++] = (char)IAC;             /* a data byte 255 is sent twice */
        out[len++] = data[i];
    }
    net_send(s, out, len);
}

static void negotiate(struct session *s, int cmd, int opt)
{
    char r[3] = { (char)IAC, 0, (char)opt };
    if (!s->telnet) {                           /* first sign of a Telnet client */
        static const char hello[] = { (char)IAC, (char)WILL, OPT_ECHO, (char)IAC, (char)WILL, OPT_SGA,
                                      (char)IAC, (char)DO, OPT_SGA };
        s->telnet = 1;
        s->tty.echo = 1;
        net_send(s, hello, sizeof(hello));
    }
    if (cmd == DO && opt != OPT_ECHO && opt != OPT_SGA)
        r[1] = (char)WONT;
    else if (cmd == WILL && opt != OPT_SGA)
        r[1] = (char)DONT;
    else
        return;
    int which = cmd == DO;
    if (s->answered[which][opt / 8] & (1 << (opt % 8)))
        return;
    s->answered[which][opt / 8] |= (uint8_t)(1 << (opt % 8));
    net_send(s, r, 3);
}

static void net_input(struct session *s, const char *data, unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        unsigned char c = (unsigned char)data[i];
        switch (s->iac) {
        case 0:
            if (c == IAC)
                s->iac = 1;
            else
                tty_input(&s->tty, (char)c);
            break;
        case 1:                                 /* after IAC */
            s->iac = 0;
            if (c >= WILL && c <= DONT) {
                s->iac_cmd = c;
                s->iac = 2;
            } else if (c == SB) {
                s->iac = 3;
            } else if (c == IP) {
                tty_input(&s->tty, 0x03);       /* interrupt process = Ctrl-C */
            } else if (c == IAC) {
                tty_input(&s->tty, (char)c);
            }
            break;
        case 2:                                 /* the option of WILL, WONT, DO, DONT */
            s->iac = 0;
            negotiate(s, s->iac_cmd, c);
            break;
        case 3:                                 /* inside a subnegotiation: skip to IAC SE */
            if (c == IAC)
                s->iac = 4;
            break;
        case 4:
            s->iac = c == SE ? 0 : 3;
            break;
        }
    }
}

static void *reader_thread(void *arg)
{
    struct session *s = arg;
    struct input m;
    for (;;) {
        long n = recv(s->sock, m.data, sizeof(m.data), 0);
        if (n <= 0) {
            m.type = TTY_HANGUP;
            MsgSend(s->self, &m, 4, 0, 0);
            return 0;
        }
        m.type = TTY_INPUT;
        m.len = (uint16_t)n;
        if (MsgSend(s->self, &m, 4 + (size_t)n, 0, 0) != 0)
            return 0;                           /* told to stop: the socket is closed */
    }
}

static int answer_reader(struct session *s, int rcvid, uint32_t want)
{
    char out[256];
    unsigned n = tty_read(&s->tty, out, want < sizeof(out) ? want : sizeof(out));
    if (n)
        MsgReply(rcvid, n, out, n);
    return n != 0;
}

static void forget_open(struct session *s, int coid)
{
    for (int i = 0; i < s->nopen; i++)
        if (s->opens[i] == coid) {
            s->opens[i] = s->opens[--s->nopen];
            return;
        }
}

static void run_session(struct session *s)
{
    static const char nosh[] = "telnetd: cannot start the shell\n";
    union {
        uint16_t         type;
        struct _pulse    pulse;
        struct _io_write wr;
        struct _io_read  rd;
        struct input     in;
        char             raw[sizeof(struct _io_write) + IO_WRITE_MAX];
    } msg;
    struct _msg_info info;
    pthread_t reader;
    int closed = 0;

    tty_init(&s->tty, 0, net_out, s);
    s->telnet = s->iac = s->hung = s->reader_done = s->reader = s->nopen = s->opened = 0;
    memset(s->answered, 0, sizeof(s->answered));
    pthread_create(&reader, 0, reader_thread, s);
    if (nsk_run_on("/proc/boot/sh", 0, 0, NSK_RUN_IO, s->dev) < 0) {
        net_send(s, nosh, sizeof(nosh) - 1);
        s->opened = 1;                          /* nobody will open: close at once */
    }

    while (!(closed && s->reader_done)) {
        if (s->opened && s->nopen == 0 && !closed) {
            close(s->sock);                     /* also ends the reader's recv() */
            closed = s->hung = 1;
            continue;
        }
        int rcvid = MsgReceive(s->chid, &msg, sizeof(msg), &info);
        if (rcvid < 0)
            continue;
        if (rcvid == 0) {
            if (msg.pulse.code == _PULSE_CODE_DISCONNECT)   /* a program ended without close() */
                forget_open(s, msg.pulse.value.sival_int);
            continue;
        }
        switch (msg.type) {
        case TTY_INPUT:
            if (!closed)
                net_input(s, msg.in.data, msg.in.len);
            s->reader_done = closed;
            MsgReply(rcvid, closed, 0, 0);      /* 1: stop */
            if (s->reader && answer_reader(s, s->reader, s->reader_want))
                s->reader = 0;
            break;
        case TTY_HANGUP:
            s->hung = s->reader_done = 1;
            MsgReply(rcvid, 0, 0, 0);
            if (s->reader) {                    /* the shell's read fails; it exits */
                MsgError(s->reader, ECONNRESET);
                s->reader = 0;
            }
            break;
        case _IO_CONNECT:
            if (s->nopen == MAX_OPENS) {
                MsgError(rcvid, ENFILE);
                break;
            }
            s->opens[s->nopen++] = info.coid;
            s->opened = 1;
            MsgReply(rcvid, 0, 0, 0);
            break;
        case _IO_CLOSE:
            forget_open(s, info.coid);
            MsgReply(rcvid, 0, 0, 0);
            break;
        case _IO_READ:
            if (s->hung)
                MsgError(rcvid, ECONNRESET);
            else if (answer_reader(s, rcvid, msg.rd.nbytes))
                ;
            else if (s->reader)
                MsgError(rcvid, EBUSY);
            else {
                s->reader = rcvid;
                s->reader_want = msg.rd.nbytes;
            }
            break;
        case _IO_WRITE:
            if (msg.wr.nbytes > IO_WRITE_MAX) {
                MsgError(rcvid, EINVAL);
                break;
            }
            net_out(s, msg.raw + sizeof(msg.wr), msg.wr.nbytes);
            if (s->hung)
                MsgError(rcvid, EPIPE);
            else
                MsgReply(rcvid, msg.wr.nbytes, 0, 0);
            break;
        default:
            MsgError(rcvid, ENOSYS);
        }
    }
    pthread_join(reader, 0);
}

static void *session_thread(void *arg)
{
    struct session *s = arg;
    for (;;) {
        sem_wait(&s->start);
        run_session(s);
        printf("telnetd: %s closed\n", s->dev);
        pthread_mutex_lock(&lock);
        s->busy = 0;
        pthread_mutex_unlock(&lock);
    }
    return 0;
}

/* Is the board locked down? It is as soon as a file of authorized SSH keys
 * exists on the card (the same files sshd reads). Telnet has no way to ask
 * who is calling, so from then on it serves this machine only (the self
 * tests use it over the loopback address). */
static int keys_only(void)
{
    static const char *const files[] = { "/sd/authorized_keys", "/sd/authorized_keys.txt",
                                         "/sd/ssh/authorized_keys" };
    for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        int fd = open(files[i], O_RDONLY);
        if (fd >= 0) {
            close(fd);
            return 1;
        }
    }
    return 0;
}

int main(void)
{
    static const char full[] = "telnetd: too many sessions\n";
    static const char off[] = "telnet is off on this board: it has SSH keys, use ssh\r\n";
    struct sockaddr_in addr = { sizeof(addr), AF_INET, htons(PORT), { INADDR_ANY }, { 0 } };
    pthread_t t;

    pthread_setname_np(0, "telnetd");
    int l = socket(AF_INET, SOCK_STREAM, 0);
    if (l < 0 || bind(l, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(l, 4) < 0) {
        printf("telnetd: cannot listen on port %d (errno %d)\n", PORT, errno);
        return 1;
    }
    for (int i = 0; i < SESSIONS; i++) {
        struct session *s = &sessions[i];
        s->n = i;
        snprintf(s->dev, sizeof(s->dev), "/dev/ttyp%d", i);
        s->chid = ChannelCreate(0);
        s->self = ConnectAttach(0, 0, s->chid, 0, 0);
        sem_init(&s->start, 0, 0);
        if (s->chid < 0 || s->self < 0 || nsk_path_attach(s->dev, s->chid) < 0)
            return 2;
        pthread_create(&t, 0, session_thread, s);
    }
    SchedSet(0, 0, SCHED_RR, 18);
    printf("telnetd: remote shell on TCP port %d\n", PORT);

    for (;;) {
        struct sockaddr_in peer;
        socklen_t len = sizeof(peer);
        int fd = accept(l, (struct sockaddr *)&peer, &len);
        if (fd < 0) {
            usleep(100000);
            continue;
        }
        if (peer.sin_addr.s_addr != htonl(INADDR_LOOPBACK) && keys_only()) {
            send(fd, off, sizeof(off) - 1, 0);
            close(fd);
            printf("telnetd: refused %s (the board has SSH keys)\n", inet_ntoa(peer.sin_addr));
            continue;
        }
        struct session *s = 0;
        pthread_mutex_lock(&lock);
        for (int i = 0; i < SESSIONS && !s; i++)
            if (!sessions[i].busy)
                s = &sessions[i];
        if (s)
            s->busy = 1;
        pthread_mutex_unlock(&lock);
        if (!s) {
            send(fd, full, sizeof(full) - 1, 0);
            close(fd);
            continue;
        }
        int one = 1;                            /* a terminal: no waiting to fill packets */
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        printf("telnetd: connection from %s on %s\n", inet_ntoa(peer.sin_addr), s->dev);
        s->sock = fd;
        sem_post(&s->start);
    }
}
