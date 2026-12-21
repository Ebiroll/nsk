/*
 * TCP for threads of the kernel image, such as the gdb server. Programs
 * have the socket calls of the C library (user/lib/socket.c, -lsocket);
 * the kernel image has no C library, so this speaks the same messages to
 * the network process directly: see include/sockmsg.h. A socket here is
 * the connection id, as there.
 *
 * Nothing here waits for long: a caller asks ksock_wait() first, and a
 * call that the network process does not answer in two seconds fails.
 * Without the network process every call says -ENOSYS.
 */
#include "kernel.h"
#include "sockmsg.h"
#include "s31_trace.h"

#define SOCK_STREAM 1
#define PATIENCE 2000000000ull      /* ns */
#define CHUNK 1040u                 /* a whole gdb packet in one message */

static struct { struct _io_sock head; uint8_t data[CHUNK]; } *out;    /* of the one thread that sends */

static long call(int fd, int op, int arg, unsigned port, void *reply, unsigned size)
{
    struct _io_sock m = { _IO_SOCK, (uint16_t)op, arg, 0, (uint16_t)(port >> 8 | port << 8), 0 };
    uint64_t ns = PATIENCE;
    TimerTimeout(2, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, 0, &ns, 0);
    return MsgSend(fd, &m, sizeof(m), reply, size);
}

/* A connection to the network process that is no socket yet. For
 * ksock_wait(), and what accept turns into a socket. */
int ksock_open(void)
{
    int fd = nsk_path_open("/dev/socket");
    return fd < 0 ? -ENOSYS : fd;
}

int ksock_listen(unsigned port)
{
    int fd = ksock_open();
    if (fd < 0)
        return fd;
    long rc = call(fd, SOCK_OP_SOCKET, SOCK_STREAM, 0, 0, 0);
    if (rc == -EINVAL || rc == -ENOSYS) {           /* the image's file server answered: nobody has the name */
        ConnectDetach(fd);
        return -ENOSYS;
    }
    if (!rc && !out) {
        uint64_t flags = irq_save();
        kernel_lock();
        out = kmalloc_psram(sizeof(*out));
        kernel_unlock();
        irq_restore(flags);
        if (!out) rc = -ENOMEM;
    }
    if (!rc) rc = call(fd, SOCK_OP_BIND, 0, port, 0, 0);
    if (!rc) rc = call(fd, SOCK_OP_LISTEN, 1, 0, 0, 0);
    if (rc < 0) {
        io_close(fd);
        return (int)rc;
    }
    return fd;
}

/* When ksock_wait() has said that somebody is there. */
int ksock_accept(int listener)
{
    struct sock_addr peer;
    int fd = ksock_open();
    if (fd < 0)
        return fd;
    long rc = call(fd, SOCK_OP_ACCEPT, listener, 0, &peer, sizeof(peer));
    if (rc < 0) {
        io_close(fd);                               /* this also takes back the request */
        return (int)rc;
    }
    return fd;
}

/* via: the caller's own connection, from ksock_open(). ms -1: no limit. */
int ksock_wait(int via, const int *sockets, int n, int ms)
{
    struct { struct _io_sock head; int32_t fd[4]; } m = { { _IO_SOCK, SOCK_OP_SELECT, ms, 0, 0, (uint16_t)(n * 4) }, {0} };
    uint64_t mask = 0, ns = PATIENCE + (ms > 0 ? ms * 1000000ull : 0);
    if (n < 1 || n > 4)
        return -EINVAL;
    for (int i = 0; i < n; ++i) m.fd[i] = sockets[i];
    if (ms >= 0)
        TimerTimeout(2, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, 0, &ns, 0);
    long rc = MsgSend(via, &m, sizeof(m.head) + n * 4, &mask, sizeof(mask));
    return rc < 0 ? (int)rc : (int)mask;
}

int ksock_recv(int socket, void *data, unsigned max)
{
    return (int)call(socket, SOCK_OP_RECV, (int)max, 0, data, max);
}

int ksock_send(int socket, const void *data, unsigned n)
{
    const uint8_t *p = data;
    if (!out)
        return -ENOSYS;
    while (n) {
        unsigned chunk = n < CHUNK ? n : CHUNK;
        uint64_t ns = PATIENCE;
        out->head = (struct _io_sock){ _IO_SOCK, SOCK_OP_SEND, 0, 0, 0, (uint16_t)chunk };
        memcpy(out->data, p, chunk);
        TimerTimeout(2, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, 0, &ns, 0);
        long sent = MsgSend(socket, out, sizeof(out->head) + chunk, 0, 0);
        if (sent <= 0)
            return sent ? (int)sent : -EIO;
        p += sent;
        n -= sent;
    }
    return 0;
}

int ksock_nodelay(int socket)
{
    return (int)call(socket, SOCK_OP_NODELAY, 1, 0, 0, 0);
}

/* The first interface with an address that is not the machine itself. */
uint32_t ksock_address(void)
{
    static struct sock_ifinfo list[SOCK_IF_MAX];    /* of the one thread that asks: the gdb server */
    uint32_t address = 0;
    int fd = ksock_open();
    if (fd < 0)
        return 0;
    long count = call(fd, SOCK_OP_IFINFO, 0, 0, list, sizeof(list));
    for (long i = 0; i < count && i < SOCK_IF_MAX && !address; ++i)
        if (list[i].name[0] != 'l')
            address = list[i].addr;
    ConnectDetach(fd);
    return address;
}
