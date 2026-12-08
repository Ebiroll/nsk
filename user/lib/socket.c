/* The socket calls: each is one message to io-net on the socket's
 * connection. See include/sockmsg.h. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "neutrino.h"
#include "sockmsg.h"

static long fail(long r)
{
    errno = r == -ESRCH ? EBADF : (int)-r;
    return -1;
}

static long call(int fd, int op, int arg, const struct sockaddr *sa, void *reply, size_t rlen)
{
    struct _io_sock m = { _IO_SOCK, (uint16_t)op, arg, 0, 0, 0 };
    if (sa) {
        const struct sockaddr_in *in = (const struct sockaddr_in *)sa;
        m.addr = in->sin_addr.s_addr;
        m.port = in->sin_port;
    }
    long r = MsgSend(fd, &m, sizeof(m), reply, rlen);
    return r < 0 ? fail(r) : r;
}

static void fill(struct sockaddr *addr, socklen_t *len, const struct sock_addr *a)
{
    struct sockaddr_in in = { sizeof(in), AF_INET, a->port, { a->addr }, { 0 } };
    if (addr && len) {
        memcpy(addr, &in, *len < sizeof(in) ? *len : sizeof(in));
        *len = sizeof(in);
    }
}

const struct in6_addr in6addr_any;

int socket(int domain, int type, int protocol)
{
    (void)protocol;
    if (domain != AF_INET)
        return (int)fail(-EAFNOSUPPORT);
    if (type != SOCK_STREAM && type != SOCK_DGRAM)
        return (int)fail(-EINVAL);
    int fd = nsk_path_open("/dev/socket");
    if (fd < 0)
        return (int)fail(fd == -ENOENT ? -ENOSYS : fd);    /* no network process */
    if (call(fd, SOCK_OP_SOCKET, type, 0, 0, 0) < 0) {
        ConnectDetach(fd);
        return -1;
    }
    return fd;
}

int setsockopt(int fd, int level, int name, const void *value, socklen_t len)
{
    if (level == SOL_SOCKET && name == SO_REUSEADDR)
        return 0;                               /* accepted; io-net does not need it */
    if (level != IPPROTO_TCP || name != TCP_NODELAY || len < sizeof(int))
        return (int)fail(-EOPNOTSUPP);
    return (int)call(fd, SOCK_OP_NODELAY, *(const int *)value, 0, 0, 0);
}

int bind(int fd, const struct sockaddr *addr, socklen_t len)
{
    (void)len;
    return (int)call(fd, SOCK_OP_BIND, 0, addr, 0, 0);
}

int listen(int fd, int backlog)
{
    return (int)call(fd, SOCK_OP_LISTEN, backlog, 0, 0, 0);
}

int accept(int fd, struct sockaddr *addr, socklen_t *len)
{
    struct sock_addr peer = { 0, 0, 0 };
    int nfd = nsk_path_open("/dev/socket");         /* the connection that will be the new socket */
    if (nfd < 0)
        return (int)fail(nfd);
    if (call(nfd, SOCK_OP_ACCEPT, fd, 0, &peer, sizeof(peer)) < 0) {
        ConnectDetach(nfd);
        return -1;
    }
    fill(addr, len, &peer);
    return nfd;
}

int connect(int fd, const struct sockaddr *addr, socklen_t len)
{
    (void)len;
    return (int)call(fd, SOCK_OP_CONNECT, 0, addr, 0, 0);
}

long sendto(int fd, const void *buf, size_t n, int flags, const struct sockaddr *to, socklen_t len)
{
    struct { struct _io_sock h; char data[IO_SOCK_MAX]; } m;
    const char *p = buf;
    long done = 0;
    (void)flags; (void)len;

    if (to && n > IO_SOCK_MAX)                  /* a datagram goes whole or not at all */
        return fail(-EMSGSIZE);

    do {
        size_t chunk = n < IO_SOCK_MAX ? n : IO_SOCK_MAX;
        memset(&m.h, 0, sizeof(m.h));
        m.h.type = _IO_SOCK;
        m.h.op = to ? SOCK_OP_SENDTO : SOCK_OP_SEND;
        if (to) {
            m.h.addr = ((const struct sockaddr_in *)to)->sin_addr.s_addr;
            m.h.port = ((const struct sockaddr_in *)to)->sin_port;
        }
        m.h.len = (uint16_t)chunk;
        memcpy(m.data, p, chunk);
        long r = MsgSend(fd, &m, sizeof(m.h) + chunk, 0, 0);
        if (r < 0)
            return done ? done : fail(r);
        p += r; n -= (size_t)r; done += r;
        if (to)
            break;                                  /* a datagram is one message */
    } while (n);
    return done;
}

long send(int fd, const void *buf, size_t n, int flags)
{
    return sendto(fd, buf, n, flags, 0, 0);
}

long recv(int fd, void *buf, size_t n, int flags)
{
    (void)flags;
    return call(fd, SOCK_OP_RECV, (int)(n > 0x7fffffff ? 0x7fffffff : n), 0, buf, n);
}

long recvfrom(int fd, void *buf, size_t n, int flags, struct sockaddr *from, socklen_t *len)
{
    struct { struct sock_addr a; char data[2048]; } r;
    (void)flags;
    if (!from)
        return recv(fd, buf, n, 0);
    if (n > sizeof(r.data))
        n = sizeof(r.data);
    long got = call(fd, SOCK_OP_RECVFROM, (int)n, 0, &r, sizeof(r.a) + n);
    if (got < 0)
        return -1;
    memcpy(buf, r.data, (size_t)got);
    fill(from, len, &r.a);
    return got;
}

int getsockname(int fd, struct sockaddr *addr, socklen_t *len)
{
    struct sock_addr a;
    if (call(fd, SOCK_OP_GETNAME, 0, 0, &a, sizeof(a)) < 0)
        return -1;
    fill(addr, len, &a);
    return 0;
}

in_addr_t inet_addr(const char *s)
{
    uint32_t addr = 0;
    for (int part = 0; part < 4; part++) {
        unsigned v = 0, digits = 0;
        while (*s >= '0' && *s <= '9') {
            v = v * 10 + (unsigned)(*s++ - '0');
            digits++;
        }
        if (!digits || v > 255 || *s != (part < 3 ? '.' : 0))
            return INADDR_NONE;
        s++;
        addr = addr << 8 | v;
    }
    return htonl(addr);
}

char *inet_ntoa(struct in_addr in)
{
    static __thread char buf[16];
    return (char *)inet_ntop(AF_INET, &in, buf, sizeof(buf));
}

int inet_pton(int af, const char *src, void *dst)
{
    if (af != AF_INET) {
        errno = EAFNOSUPPORT;
        return -1;
    }
    in_addr_t a = inet_addr(src);
    if (a == INADDR_NONE && strcmp(src, "255.255.255.255"))
        return 0;                               /* not a dotted IPv4 address */
    memcpy(dst, &a, sizeof(a));
    return 1;
}

const char *inet_ntop(int af, const void *src, char *dst, socklen_t size)
{
    uint32_t a;
    if (af != AF_INET) {
        errno = EAFNOSUPPORT;
        return 0;
    }
    memcpy(&a, src, sizeof(a));
    a = ntohl(a);
    if (snprintf(dst, size, "%u.%u.%u.%u", a >> 24, (a >> 16) & 255, (a >> 8) & 255, a & 255) >= (int)size) {
        errno = ENOSPC;
        return 0;
    }
    return dst;
}
