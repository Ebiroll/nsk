/*
 * sshd: the remote shell over SSH, on TCP port 22. Like telnetd it gives
 * each connection a terminal device (/dev/ttyq0 ...) with a shell on it and
 * serves that device itself; the difference is what is on the wire, which
 * is ssh.c's business.
 *
 * Files, on the SD card (kept in memory only when there is no card):
 *   /sd/ssh/host_key          this board's key, made at the first start
 *   /sd/authorized_keys       who may log in: public keys, one per line, as
 *                             in ~/.ssh/id_ed25519.pub (ed25519 keys only).
 *                             Also read: /sd/authorized_keys.txt and
 *                             /sd/ssh/authorized_keys.
 *                             WITHOUT ANY OF THESE ANYONE MAY LOG IN, as with
 *                             telnet; the start-up message says which.
 * The user name is not looked at: NSK has no users.
 *
 * Per connection: the device thread, which also does the SSH handshake,
 * and a reader thread that blocks in the network and passes on what was
 * typed.
 */
#ifdef __USAGE
%C - the remote shell over SSH, on TCP port 22 (started by init)

%C
Logins: the ed25519 keys in /sd/authorized_keys; without that file anyone.
Host key: /sd/ssh/host_key.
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
#include "ssh.h"
#include "tweetnacl.h"

#define PORT        22
#define SESSIONS    4
#define MAX_OPENS   16
#define KEY_DIR     "/sd/ssh"
#define HOST_KEY    KEY_DIR "/host_key"
/* Authorized keys: any of these files, all of them if there are several.
 * The ones in the card's top directory are easy to make with the card in
 * a PC (Notepad adds the .txt). */
const char *const ssh_key_files[] = {
    KEY_DIR "/authorized_keys", "/sd/authorized_keys", "/sd/authorized_keys.txt", 0
};
#define AUTH_KEYS   "/sd/authorized_keys"       /* the one named in messages */

static int have_key_file(void)
{
    int any = 0;
    for (int i = 0; ssh_key_files[i]; i++) {
        int fd = open(ssh_key_files[i], O_RDONLY);
        if (fd >= 0) {
            close(fd);
            any = 1;
        }
    }
    return any;
}

#define TTY_INPUT   0x7001          /* reader thread -> device thread: typed bytes */
#define TTY_HANGUP  0x7002

struct input { uint16_t type, len; char data[1024]; };

struct session {
    int         n, chid, self;
    char        dev[16];
    sem_t       start;
    int         busy, sock;
    struct tty  tty;
    struct ssh  ssh;
    int         hung, reader_done;
    int         reader;             /* rcvid of a read waiting for a line */
    uint32_t    reader_want;
    int         opens[MAX_OPENS], nopen, opened;
    char        peer[20];
};

static struct session sessions[SESSIONS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

/* Output from programs, and the echo. A client with a terminal has put it
 * in raw mode, so a line feed needs its carriage return. */
static void net_out(void *ctx, const char *data, unsigned n)
{
    struct session *s = ctx;
    char out[1024];
    unsigned len = 0;
    if (s->hung)
        return;
    if (!s->ssh.pty) {
        ssh_write(&s->ssh, data, n);
        return;
    }
    for (unsigned i = 0; i < n; i++) {
        if (len > sizeof(out) - 2) {
            ssh_write(&s->ssh, out, len);
            len = 0;
        }
        if (data[i] == '\n' && (i == 0 || data[i - 1] != '\r'))
            out[len++] = '\r';
        out[len++] = data[i];
    }
    ssh_write(&s->ssh, out, len);
    if (s->ssh.dead)
        s->hung = 1;
}

static void *reader_thread(void *arg)
{
    struct session *s = arg;
    static __thread struct input m;
    for (;;) {
        long n = ssh_read(&s->ssh, (uint8_t *)m.data, sizeof(m.data));
        if (n == 0)
            continue;
        if (n < 0) {
            m.type = TTY_HANGUP;
            MsgSend(s->self, &m, 4, 0, 0);
            return 0;
        }
        m.type = TTY_INPUT;
        m.len = (uint16_t)n;
        if (MsgSend(s->self, &m, 4 + (size_t)n, 0, 0) != 0)
            return 0;                           /* told to stop */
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
    static const char nosh[] = "sshd: cannot start the shell\n";
    static __thread union {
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

    ssh_need_key = have_key_file();             /* looked at for every connection */
    if (ssh_handshake(&s->ssh, s->sock)) {
        printf("sshd: %s: no login (key exchange failed, or its key is not in %s)\n",
               s->peer, AUTH_KEYS);
        close(s->sock);
        return;
    }
    printf("sshd: %s logged in as '%s' on %s\n", s->peer, s->ssh.user, s->dev);

    tty_init(&s->tty, s->ssh.pty, net_out, s);
    s->hung = s->reader_done = s->reader = s->nopen = s->opened = 0;
    pthread_create(&reader, 0, reader_thread, s);
    if (nsk_run_on("/proc/boot/sh", 0, 0, NSK_RUN_IO, s->dev) < 0) {
        net_out(s, nosh, sizeof(nosh) - 1);
        s->opened = 1;
    }

    while (!(closed && s->reader_done)) {
        if (s->opened && s->nopen == 0 && !closed) {
            ssh_close(&s->ssh);                 /* the shell has ended */
            close(s->sock);                     /* also ends the reader's recv() */
            closed = s->hung = 1;
            continue;
        }
        int rcvid = MsgReceive(s->chid, &msg, sizeof(msg), &info);
        if (rcvid < 0)
            continue;
        if (rcvid == 0) {
            if (msg.pulse.code == _PULSE_CODE_DISCONNECT)
                forget_open(s, msg.pulse.value.sival_int);
            continue;
        }
        switch (msg.type) {
        case TTY_INPUT:
            if (!closed)
                for (unsigned i = 0; i < msg.in.len; i++)
                    tty_input(&s->tty, msg.in.data[i]);
            s->reader_done = closed;
            MsgReply(rcvid, closed, 0, 0);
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
    printf("sshd: %s closed\n", s->dev);
}

static void *session_thread(void *arg)
{
    struct session *s = arg;
    for (;;) {
        sem_wait(&s->start);
        run_session(s);
        pthread_mutex_lock(&lock);
        s->busy = 0;
        pthread_mutex_unlock(&lock);
    }
    return 0;
}

/* The board's key: from the card, or a new one (stored if there is a card). */
static const char *host_key(void)
{
    int fd = -1;
    /* The card server may still be starting: wait up to 3 s for /sd. (This
     * once gave up at once on boards without a board server, the ROCK 5B
     * for one: the card was not there yet, a new key was made at every
     * boot and written over the old one, and ssh clients warned that the
     * host had changed.) */
    for (int i = 0; i < 30 && fd < 0; i++) {
        fd = open("/sd", O_RDONLY);
        if (fd < 0)
            usleep(100000);
    }
    if (fd >= 0)
        close(fd);
    fd = open(HOST_KEY, O_RDONLY);
    if (fd >= 0) {
        long n = read(fd, ssh_host_sk, 64);
        close(fd);
        if (n == 64) {
            memcpy(ssh_host_pk, ssh_host_sk + 32, 32);
            return "from " HOST_KEY;
        }
    }
    crypto_sign_ed25519_keypair(ssh_host_pk, ssh_host_sk);
    mkdir(KEY_DIR, 0700);
    fd = open(HOST_KEY, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd >= 0) {
        long n = write(fd, ssh_host_sk, 64);
        close(fd);
        if (n == 64)
            return "new, saved as " HOST_KEY;
    }
    return "new, for this boot only (no card to keep it on)";
}

/* The key's fingerprint as ssh shows it on first contact: SHA256 of the
 * public key blob, in base64 without padding. */
static void fingerprint(char out[48])
{
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint8_t blob[51] = { 0, 0, 0, 11, 's', 's', 'h', '-', 'e', 'd', '2', '5', '5', '1', '9', 0, 0, 0, 32 };
    uint8_t h[33] = { 0 };
    struct sha256 c;
    memcpy(blob + 19, ssh_host_pk, 32);
    sha256_init(&c);
    sha256_update(&c, blob, sizeof(blob));
    sha256_final(&c, h);
    int n = 0;
    for (int i = 0; i < 33; i += 3) {
        uint32_t v = (uint32_t)h[i] << 16 | (uint32_t)h[i + 1] << 8 | h[i + 2];
        for (int k = 18; k >= 0; k -= 6)
            out[n++] = b64[(v >> k) & 63];
    }
    out[43] = 0;                                /* 32 bytes are 43 characters */
}

int main(void)
{
    struct sockaddr_in addr = { sizeof(addr), AF_INET, htons(PORT), { INADDR_ANY }, { 0 } };
    char fp[48];
    pthread_attr_t attr = { 0 };
    pthread_t t;

    pthread_setname_np(0, "sshd");
    const char *key = host_key();
    int l = socket(AF_INET, SOCK_STREAM, 0);
    if (l < 0 || bind(l, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(l, 4) < 0) {
        printf("sshd: cannot listen on port %d (errno %d)\n", PORT, errno);
        return 1;
    }
    attr.__stacksize = 256 * 1024;              /* the signature code likes its stack */
    for (int i = 0; i < SESSIONS; i++) {
        struct session *s = &sessions[i];
        s->n = i;
        snprintf(s->dev, sizeof(s->dev), "/dev/ttyq%d", i);
        s->chid = ChannelCreate(0);
        s->self = ConnectAttach(0, 0, s->chid, 0, 0);
        sem_init(&s->start, 0, 0);
        if (s->chid < 0 || s->self < 0 || nsk_path_attach(s->dev, s->chid) < 0)
            return 2;
        pthread_create(&t, &attr, session_thread, s);
    }
    SchedSet(0, 0, SCHED_RR, 18);
    fingerprint(fp);
    printf("sshd: host key fingerprint SHA256:%s\n", fp);
    printf("sshd: port %d; host key %s%s; logins: %s\n", PORT, key,
           ssh_random_is_weak() ? " (WEAK: no hardware random numbers)" : "",
           have_key_file() ? "the keys in " AUTH_KEYS : "ANYONE (there is no " AUTH_KEYS ")");

    for (;;) {
        struct sockaddr_in peer;
        socklen_t len = sizeof(peer);
        int c = accept(l, (struct sockaddr *)&peer, &len);
        if (c < 0) {
            usleep(100000);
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
            close(c);
            continue;
        }
        int one = 1;
        setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        snprintf(s->peer, sizeof(s->peer), "%s", inet_ntoa(peer.sin_addr));
        s->sock = c;
        sem_post(&s->start);
    }
}
