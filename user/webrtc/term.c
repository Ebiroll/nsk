/*
 * term: a shell for the viewer page, over the WebRTC data channel. The
 * terminal device is /dev/ttyw0, served like telnetd's /dev/ttyp0 (the same
 * _IO_READ and _IO_WRITE messages and the same line discipline, with echo:
 * the page sends each key as it is typed).
 *
 * Two threads meet here:
 *   the connection thread (the data channel) puts keys in with term_input()
 *       and takes output with term_take(). It never blocks on us: it fills
 *       a buffer and sends a pulse.
 *   the device thread owns the terminal and answers the shell's messages.
 *       A write that does not fit the output buffer waits (its reply is
 *       held back) until the connection thread has taken some.
 * One shell at a time. term_hangup() (the viewer left) makes its reads
 * fail, so it ends; the next viewer gets a new one.
 */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <nsk.h>
#include <nsk_tty.h>
#include "neutrino.h"
#include "iomsg.h"
#include "term.h"

#define DEV         "/dev/ttyw0"
#define MAX_OPENS   16
#define OUT_SIZE    16384

enum { P_INPUT = 1, P_OPEN, P_HANGUP, P_DRAINED };     /* pulse codes */

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int chid, self;
static char in_buf[2048];                   /* keys, connection thread -> device thread */
static unsigned in_len;
static char out_buf[OUT_SIZE];              /* output, device thread -> connection thread */
static unsigned out_head, out_len;
static volatile int ended;                  /* the shell ended: tell the page */

static struct tty tty;
static int running, opened, hung, nopen, opens[MAX_OPENS];
static int reader, reader_want;             /* a read waiting for a line */
static int writer;                          /* a write waiting for room */
static char wbuf[IO_WRITE_MAX];
static unsigned wlen;

/* Into the output buffer; how much fitted */
static unsigned put(const char *data, unsigned n)
{
    pthread_mutex_lock(&lock);
    unsigned k = 0;
    for (; k < n && out_len < OUT_SIZE; k++)
        out_buf[(out_head + out_len++) % OUT_SIZE] = data[k];
    pthread_mutex_unlock(&lock);
    return k;
}

static void echo_out(void *ctx, const char *data, unsigned n)
{
    (void)ctx;
    put(data, n);                           /* the echo: what does not fit is lost */
}

unsigned term_take(char *buf, unsigned n)
{
    pthread_mutex_lock(&lock);
    unsigned k = 0;
    for (; k < n && out_len; k++, out_len--) {
        buf[k] = out_buf[out_head];
        out_head = (out_head + 1) % OUT_SIZE;
    }
    int waiting = writer != 0;
    pthread_mutex_unlock(&lock);
    if (k && waiting)
        MsgSendPulse(self, -1, P_DRAINED, 0);
    return k;
}

int term_ended(void)
{
    int e = ended;
    ended = 0;
    return e;
}

void term_input(const char *data, unsigned n)
{
    pthread_mutex_lock(&lock);
    if (n > sizeof(in_buf) - in_len)
        n = sizeof(in_buf) - in_len;
    memcpy(in_buf + in_len, data, n);
    in_len += n;
    pthread_mutex_unlock(&lock);
    MsgSendPulse(self, -1, P_INPUT, 0);
}

void term_open(void)    { MsgSendPulse(self, -1, P_OPEN, 0); }
void term_hangup(void)  { MsgSendPulse(self, -1, P_HANGUP, 0); }

static void answer_reader(void)
{
    char line[256];
    if (!reader)
        return;
    if (hung) {
        MsgError(reader, ECONNRESET);
        reader = 0;
        return;
    }
    unsigned n = tty_read(&tty, line, (unsigned)reader_want < sizeof(line) ? (unsigned)reader_want : sizeof(line));
    if (n) {
        MsgReply(reader, (long)n, line, n);
        reader = 0;
    }
}

/* The held-back write, once there is room (or nobody to show it to) */
static void finish_writer(void)
{
    if (!writer)
        return;
    if (hung) {
        MsgError(writer, EPIPE);
        writer = 0;
        return;
    }
    pthread_mutex_lock(&lock);
    int room = OUT_SIZE - out_len >= (int)wlen;
    pthread_mutex_unlock(&lock);
    if (room) {
        put(wbuf, wlen);
        pthread_mutex_lock(&lock);
        int rcvid = writer;
        writer = 0;
        pthread_mutex_unlock(&lock);
        MsgReply(rcvid, (long)wlen, 0, 0);
    }
}

static void forget_open(int coid)
{
    for (int i = 0; i < nopen; i++)
        if (opens[i] == coid) {
            opens[i] = opens[--nopen];
            return;
        }
}

static void pulse(int code)
{
    char keys[sizeof(in_buf)];
    unsigned n;
    switch (code) {
    case P_INPUT:
        pthread_mutex_lock(&lock);
        n = in_len;
        memcpy(keys, in_buf, n);
        in_len = 0;
        pthread_mutex_unlock(&lock);
        if (running && !hung)
            for (unsigned i = 0; i < n; i++)
                tty_input(&tty, keys[i]);
        answer_reader();
        break;
    case P_OPEN:
        if (running && !hung)
            break;                          /* the page reloaded its terminal: keep it */
        if (running) {                      /* the last viewer's shell is still ending */
            put("\r\n(the last shell is still ending: try again)\r\n", 48);
            break;
        }
        tty_init(&tty, 1, echo_out, 0);
        hung = opened = nopen = 0;
        /* With I/O privilege if we have it to give (runio), as telnetd and
           sshd do; else a plain shell, which runs everything but drivers */
        if (nsk_run_on("/proc/boot/sh", 0, 0, NSK_RUN_IO, DEV) < 0 &&
            nsk_run_on("/proc/boot/sh", 0, 0, 0, DEV) < 0) {
            put("cannot start the shell\r\n", 24);
            break;
        }
        running = 1;
        ended = 0;                          /* an earlier shell's end is old news */
        printf("webrtc: a shell on " DEV " for the viewer\n");
        break;
    case P_HANGUP:
        if (running)
            hung = 1;
        answer_reader();
        finish_writer();
        break;
    case P_DRAINED:
        finish_writer();
        break;
    }
}

static void *device_thread(void *arg)
{
    (void)arg;
    static union {
        uint16_t         type;
        struct _pulse    pulse;
        struct _io_write wr;
        struct _io_read  rd;
        char             raw[sizeof(struct _io_write) + IO_WRITE_MAX];
    } msg;
    for (;;) {
        struct _msg_info info;
        int rcvid = MsgReceive(chid, &msg, sizeof(msg), &info);
        if (rcvid < 0)
            continue;
        if (rcvid == 0) {
            if (msg.pulse.code == _PULSE_CODE_DISCONNECT)   /* a program ended without close() */
                forget_open(msg.pulse.value.sival_int);
            else
                pulse(msg.pulse.code);
        } else {
            switch (msg.type) {
            case _IO_CONNECT:
                if (nopen == MAX_OPENS) {
                    MsgError(rcvid, ENFILE);
                    break;
                }
                opens[nopen++] = info.coid;
                opened = 1;
                MsgReply(rcvid, 0, 0, 0);
                break;
            case _IO_CLOSE:
                forget_open(info.coid);
                MsgReply(rcvid, 0, 0, 0);
                break;
            case _IO_READ:
                if (hung)
                    MsgError(rcvid, ECONNRESET);
                else if (reader)
                    MsgError(rcvid, EBUSY);
                else {
                    reader = rcvid;
                    reader_want = (int)msg.rd.nbytes;
                    answer_reader();
                }
                break;
            case _IO_WRITE: {
                unsigned n = msg.wr.nbytes;
                if (n > IO_WRITE_MAX) {
                    MsgError(rcvid, EINVAL);
                } else if (hung) {
                    MsgError(rcvid, EPIPE);
                } else if (writer) {
                    MsgError(rcvid, EAGAIN);
                } else {
                    unsigned k = put(msg.raw + sizeof(msg.wr), n);
                    if (k == n) {
                        MsgReply(rcvid, (long)n, 0, 0);
                    } else {                /* the rest when there is room */
                        memcpy(wbuf, msg.raw + sizeof(msg.wr) + k, n - k);
                        wlen = n - k;
                        pthread_mutex_lock(&lock);
                        writer = rcvid;
                        pthread_mutex_unlock(&lock);
                    }
                }
                break;
            }
            default:
                MsgError(rcvid, ENOSYS);
            }
        }
        if (running && opened && nopen == 0) {   /* the shell has ended */
            running = 0;
            ended = 1;
            if (reader) {
                MsgError(reader, ECONNRESET);
                reader = 0;
            }
            printf("webrtc: the viewer's shell ended\n");
        }
    }
    return 0;
}

int term_start(void)
{
    pthread_t t;
    chid = ChannelCreate(0);
    self = ConnectAttach(0, 0, chid, 0, 0);
    if (chid < 0 || self < 0 || nsk_path_attach(DEV, chid) < 0)
        return -1;
    if (pthread_create(&t, 0, device_thread, 0) != 0)
        return -1;
    pthread_setname_np(t, "webrtc-tty");
    return 0;
}
