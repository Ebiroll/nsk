/*
 * devc-ser: the serial port driver, a process at EL0, written the way a
 * QNX character driver is:
 *
 *   - it maps the UART registers into its own address space,
 *   - it gets the receive interrupt as a pulse (the kernel masks the
 *     interrupt, we service the device and unmask),
 *   - it registers the name /dev/ser1 and serves _IO_WRITE and _IO_READ
 *     messages, which is what write() and read() send,
 *   - all in one MsgReceive loop.
 *
 * Started by init with I/O privilege as: devc-ser <register base> <irq>.
 * The device is an ARM PL011. Input goes through the line discipline in
 * nsk_tty.h: the driver echoes and edits, and a read returns a whole line.
 * A read with no finished line is simply not answered until there is one;
 * the reader stays REPLY-blocked meanwhile.
 *
 * The kernel keeps its own polled output on the same UART for kprintf,
 * like the debug callouts in QNX's startup.
 */
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <sys/mman.h>
#include <nsk.h>
#include <nsk_tty.h>
#include "neutrino.h"
#include "iomsg.h"

#define UART_DR     (0x00 / 4)
#define UART_FR     (0x18 / 4)
#define UART_IMSC   (0x38 / 4)
#define UART_ICR    (0x44 / 4)
#define FR_RXFE     (1u << 4)       /* receive FIFO empty */
#define FR_TXFF     (1u << 5)       /* transmit FIFO full */
#define INT_RX      (1u << 4)
#define INT_RT      (1u << 6)       /* receive timeout */

#define PULSE_RX    1

static volatile uint32_t *uart;
static struct tty tty;
static int reader;                  /* rcvid of a read waiting for a line, or 0 */
static uint32_t reader_want;

static void tx(char c)
{
    while (uart[UART_FR] & FR_TXFF)
        ;
    uart[UART_DR] = (uint8_t)c;
}

static void tx_echo(void *ctx, const char *s, unsigned n)
{
    (void)ctx;
    while (n--)
        tx(*s++);
}

/* Reply to a read if a finished line is waiting. Returns 0 if not. */
static int answer_reader(int rcvid, uint32_t want)
{
    char out[256];
    unsigned n = tty_read(&tty, out, want < sizeof(out) ? want : sizeof(out));
    if (n)
        MsgReply(rcvid, n, out, n);
    return n != 0;
}

int main(void)
{
    uint64_t base = (uint64_t)__nsk_arg[0];
    int irq = (int)__nsk_arg[1];

    uart = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, base);
    if (uart == MAP_FAILED)
        return 1;                               /* not privileged */

    int chid = ChannelCreate(0);
    int coid = ConnectAttach(0, 0, chid, 0, 0);
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, 21, PULSE_RX, 0);
    int id = InterruptAttachEvent(irq, &ev, 0);
    if (chid < 0 || coid < 0 || id < 0 || nsk_path_attach("/dev/ser1", chid) < 0)
        return 2;
    pthread_setname_np(0, "devc-ser");
    SchedSet(0, 0, SCHED_FIFO, 21);             /* a driver's own priority; while serving a
                                                   client it runs at the client's */
    tty_init(&tty, 1, tx_echo, 0);
    uart[UART_ICR] = INT_RX | INT_RT;
    uart[UART_IMSC] = INT_RX | INT_RT;          /* receive interrupts on */

    static union {
        uint16_t         type;
        struct _pulse    pulse;
        struct _io_write wr;
        struct _io_read  rd;
        char             raw[sizeof(struct _io_write) + IO_WRITE_MAX];
    } msg;

    for (;;) {
        int rcvid = MsgReceive(chid, &msg, sizeof(msg), 0);

        if (rcvid == 0) {                       /* pulse: the UART interrupted */
            if (msg.pulse.code != PULSE_RX)
                continue;
            /* Acknowledge before draining. An arrival after the last RXFE
             * check must still assert the interrupt when the GIC unmasks it. */
            uart[UART_ICR] = INT_RX | INT_RT;
            while (!(uart[UART_FR] & FR_RXFE))
                tty_input(&tty, (char)uart[UART_DR]);       /* echoes and edits */
            InterruptUnmask(irq, id);
            if (reader && answer_reader(reader, reader_want))
                reader = 0;
        } else if (rcvid < 0) {
            return 3;
        } else if (msg.type == _IO_WRITE && msg.wr.nbytes <= IO_WRITE_MAX) {
            const char *data = msg.raw + sizeof(msg.wr);
            for (uint32_t i = 0; i < msg.wr.nbytes; i += 256)   /* the system log: see dmesg */
                nsk_log_add(data + i, msg.wr.nbytes - i < 256 ? msg.wr.nbytes - i : 256);
            for (uint32_t i = 0; i < msg.wr.nbytes; i++) {
                if (data[i] == '\n')
                    tx('\r');
                tx(data[i]);
            }
            MsgReply(rcvid, msg.wr.nbytes, 0, 0);
        } else if (msg.type == _IO_READ) {
            if (answer_reader(rcvid, msg.rd.nbytes))
                ;
            else if (reader)
                MsgError(rcvid, EBUSY);         /* one waiting reader at a time */
            else {
                reader = rcvid;                 /* answered from the pulse branch */
                reader_want = msg.rd.nbytes;
            }
        } else if (msg.type == _IO_CONNECT || msg.type == _IO_CLOSE) {
            MsgReply(rcvid, 0, 0, 0);           /* open() and close(): nothing to keep */
        } else {
            MsgError(rcvid, ENOSYS);
        }
    }
}
