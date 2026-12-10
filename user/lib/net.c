/* select(), getaddrinfo() and getifaddrs(): io-net requests that are not
 * calls on one socket (include/sockmsg.h). */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <ifaddrs.h>
#include "neutrino.h"
#include "sockmsg.h"
#include "iomsg.h"

int select(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds, struct timeval *timeout)
{
    struct { struct _io_sock h; int32_t fd[SOCK_SELECT_MAX]; } m;
    int n = 0, writable = 0;
    long ms = -1;

    if (nfds < 0 || nfds > FD_SETSIZE) {
        errno = EINVAL;
        return -1;
    }
    if (timeout) {
        if (timeout->tv_sec < 0 || timeout->tv_usec < 0) {
            errno = EINVAL;
            return -1;
        }
        long long t = (long long)timeout->tv_sec * 1000 + (timeout->tv_usec + 999) / 1000;
        ms = t > 0x7fffffff ? 0x7fffffff : (long)t;
    }
    for (int fd = 0; readfds && fd < nfds; fd++)
        if (FD_ISSET(fd, readfds)) {
            if (n == SOCK_SELECT_MAX) {
                errno = EINVAL;
                return -1;
            }
            m.fd[n++] = fd;
        }
    for (int fd = 0; writefds && fd < nfds; fd++)
        writable += (int)FD_ISSET(fd, writefds);    /* always writable: send() blocks */
    if (exceptfds)
        FD_ZERO(exceptfds);
    if (writable)
        ms = 0;                                     /* do not wait: there is an answer */

    uint64_t mask = 0;
    if (n) {
        memset(&m.h, 0, sizeof(m.h));
        m.h.type = _IO_SOCK;
        m.h.op = SOCK_OP_SELECT;
        m.h.arg = (int32_t)ms;
        m.h.len = (uint16_t)(n * 4);
        long r = MsgSend(m.fd[0], &m, sizeof(m.h) + (size_t)n * 4, &mask, sizeof(mask));
        if (r == -ENOSYS && n == 1) {               /* not a socket: a device, asked itself */
            struct _io_notify q = { _IO_NOTIFY, sizeof(q), _NOTIFY_COND_INPUT, ms == 0, 0 };
            uint64_t ns = (uint64_t)ms * 1000000ULL;
            if (ms > 0)
                TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, 0, &ns, 0);
            r = MsgSend(m.fd[0], &q, sizeof(q), 0, 0);
            mask = r > 0;
            if (r == -ETIMEDOUT)
                r = 0;
        }
        if (r < 0) {
            errno = r == -ESRCH ? EBADF : (int)-r;
            return -1;
        }
    } else if (ms > 0) {
        struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
        nanosleep(&ts, 0);
    }
    int ready = writable;
    if (readfds) {
        FD_ZERO(readfds);
        for (int i = 0; i < n; i++)
            if (mask >> i & 1) {
                FD_SET(m.fd[i], readfds);
                ready++;
            }
    }
    return ready;
}

/* One request to io-net on a connection of its own. */
static long ask(int op, const void *data, size_t len, void *reply, size_t rlen)
{
    struct { struct _io_sock h; char data[256]; } m;
    if (len > sizeof(m.data))
        return -EINVAL;
    int fd = nsk_path_open("/dev/socket");
    if (fd < 0)
        return -ENOSYS;                             /* no network process */
    memset(&m.h, 0, sizeof(m.h));
    m.h.type = _IO_SOCK;
    m.h.op = (uint16_t)op;
    m.h.len = (uint16_t)len;
    memcpy(m.data, data, len);
    long r = MsgSend(fd, &m, sizeof(m.h) + len, reply, rlen);
    ConnectDetach(fd);
    return r;
}

int getaddrinfo(const char *node, const char *service, const struct addrinfo *hints,
                struct addrinfo **res)
{
    int family = hints ? hints->ai_family : AF_UNSPEC;
    int socktype = hints ? hints->ai_socktype : 0, flags = hints ? hints->ai_flags : 0;
    uint32_t addr;
    long port = 0;

    if (family != AF_UNSPEC && family != AF_INET)
        return EAI_FAMILY;
    if (socktype && socktype != SOCK_STREAM && socktype != SOCK_DGRAM)
        return EAI_SOCKTYPE;
    if (!node && !service)
        return EAI_NONAME;
    if (service) {
        char *end;
        port = strtol(service, &end, 10);
        if (*end || port < 0 || port > 65535)
            return EAI_SERVICE;                     /* no services database: numbers only */
    }
    if (!node) {
        addr = htonl(flags & AI_PASSIVE ? INADDR_ANY : INADDR_LOOPBACK);
    } else if (inet_pton(AF_INET, node, &addr) != 1) {
        if (flags & AI_NUMERICHOST)
            return EAI_NONAME;
        long r = ask(SOCK_OP_RESOLVE, node, strlen(node), &addr, sizeof(addr));
        if (r == -EHOSTUNREACH || r == -EINVAL)
            return EAI_NONAME;
        if (r < 0) {
            errno = (int)-r;
            return r == -EAGAIN ? EAI_AGAIN : EAI_SYSTEM;
        }
    }

    /* One entry per socket type asked for (both if none was). */
    struct addrinfo *first = 0, **link = &first;
    for (int t = SOCK_STREAM; t <= SOCK_DGRAM; t++) {
        if (socktype && t != socktype)
            continue;
        struct { struct addrinfo ai; struct sockaddr_in sin; } *e = calloc(1, sizeof(*e));
        if (!e) {
            freeaddrinfo(first);
            return EAI_MEMORY;
        }
        e->sin.sin_len = sizeof(e->sin);
        e->sin.sin_family = AF_INET;
        e->sin.sin_port = htons((uint16_t)port);
        e->sin.sin_addr.s_addr = addr;
        e->ai.ai_family = AF_INET;
        e->ai.ai_socktype = t;
        e->ai.ai_protocol = t == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP;
        e->ai.ai_addrlen = sizeof(e->sin);
        e->ai.ai_addr = (struct sockaddr *)&e->sin;
        *link = &e->ai;
        link = &e->ai.ai_next;
    }
    *res = first;
    return 0;
}

void freeaddrinfo(struct addrinfo *res)
{
    while (res) {
        struct addrinfo *next = res->ai_next;
        free(res);                                  /* the address is in the same block */
        res = next;
    }
}

const char *gai_strerror(int err)
{
    switch (err) {
    case 0:            return "success";
    case EAI_AGAIN:    return "temporary failure in name resolution";
    case EAI_FAIL:     return "non-recoverable failure in name resolution";
    case EAI_FAMILY:   return "address family not supported";
    case EAI_MEMORY:   return "out of memory";
    case EAI_NONAME:   return "name or service not known";
    case EAI_SERVICE:  return "service not supported (use a port number)";
    case EAI_SOCKTYPE: return "socket type not supported";
    default:           return "system error";
    }
}

int getifaddrs(struct ifaddrs **ifap)
{
    struct sock_ifinfo list[SOCK_IF_MAX];
    long n = ask(SOCK_OP_IFINFO, 0, 0, list, sizeof(list));
    if (n < 0) {
        errno = (int)-n;
        return -1;
    }
    struct ifaddrs *first = 0, **link = &first;
    for (long i = 0; i < n && i < SOCK_IF_MAX; i++) {
        struct entry {
            struct ifaddrs ifa;
            struct sockaddr_in addr, mask, bcast;
            char name[8];
        } *e = calloc(1, sizeof(*e));
        if (!e) {
            freeifaddrs(first);
            errno = ENOMEM;
            return -1;
        }
        memcpy(e->name, list[i].name, sizeof(list[i].name));
        e->ifa.ifa_name = e->name;
        e->ifa.ifa_flags = (list[i].flags & SOCK_IF_UP ? IFF_UP : 0) |
                           (list[i].flags & SOCK_IF_LINK || list[i].name[0] == 'l' ? IFF_RUNNING : 0) |
                           (list[i].name[0] == 'l' ? IFF_LOOPBACK : IFF_BROADCAST | IFF_MULTICAST);
        struct sockaddr_in *sa[3] = { &e->addr, &e->mask, &e->bcast };
        uint32_t v[3] = { list[i].addr, list[i].mask, list[i].addr | ~list[i].mask };
        for (int k = 0; k < 3; k++) {
            sa[k]->sin_len = sizeof(*sa[k]);
            sa[k]->sin_family = AF_INET;
            sa[k]->sin_addr.s_addr = v[k];
        }
        e->ifa.ifa_addr = (struct sockaddr *)&e->addr;
        e->ifa.ifa_netmask = (struct sockaddr *)&e->mask;
        e->ifa.ifa_broadaddr = list[i].name[0] == 'l' ? 0 : (struct sockaddr *)&e->bcast;
        *link = &e->ifa;
        link = &e->ifa.ifa_next;
    }
    *ifap = first;
    return 0;
}

void freeifaddrs(struct ifaddrs *ifa)
{
    while (ifa) {
        struct ifaddrs *next = ifa->ifa_next;
        free(ifa);
        ifa = next;
    }
}
