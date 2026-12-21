/*
 * Sockets for other programs: io-net's service behind the name /dev/socket.
 *
 * A socket is one client connection (coid). The C library sends an
 * _IO_SOCK message per call (include/sockmsg.h); calls that have to wait
 * (accept, connect, recv, a send into a full buffer) are simply not
 * answered until lwIP calls back, so the client stays REPLY-blocked.
 * All of this runs in io-net's single thread, as lwIP (NO_SYS) requires.
 */
#include <string.h>
#include <errno.h>
#include "iomsg.h"
#include "sockmsg.h"
#include "sock.h"
#include "lwip/tcp.h"
#include "lwip/udp.h"
#include "lwip/pbuf.h"
#include "lwip/netif.h"
#include "lwip/dhcp.h"
#include "lwip/dns.h"
#include "wifi.h"
#include "lwip/sys.h"

#define SOCK_STREAM 1
#define SOCK_DGRAM  2
#define MAX_SOCK    24
#define BACKLOG     4
#define DGRAMS      8

enum { ST_FREE, ST_NEW, ST_LISTEN, ST_CONNECTING, ST_OPEN };

struct sock {
    int             state, type, coid;      /* coid 0: accepted by lwIP, not yet by a program */
    int             pid;                    /* the process it belongs to */
    struct tcp_pcb *tcp;
    struct udp_pcb *udp;
    int             err;                    /* errno once the connection has failed */
    int             eof;                    /* the peer has closed its side */
    struct pbuf    *rx;                     /* TCP: received, not yet read */
    struct sock    *backlog[BACKLOG];       /* listener: connections waiting for accept() */
    int             nbacklog;
    struct { struct pbuf *p; struct sock_addr from; } dgram[DGRAMS];   /* UDP: received */
    int             ndgram;

    int             wait_rcvid;             /* a blocked accept, connect or recv */
    int             wait_op, wait_coid;
    uint32_t        wait_max;
    int             send_rcvid;             /* a blocked send, with its data */
    uint16_t        send_len;
    char            send_data[IO_SOCK_MAX];
};

static struct sock socks[MAX_SOCK];

static struct sock *by_coid(int coid)
{
    for (int i = 0; coid && i < MAX_SOCK; i++)
        if (socks[i].state != ST_FREE && socks[i].coid == coid)
            return &socks[i];
    return 0;
}

static struct sock *alloc(int type, int coid)
{
    for (int i = 0; i < MAX_SOCK; i++)
        if (socks[i].state == ST_FREE) {
            memset(&socks[i], 0, sizeof(socks[i]));
            socks[i].state = ST_NEW;
            socks[i].type = type;
            socks[i].coid = coid;
            return &socks[i];
        }
    return 0;
}

int sock_count(void)
{
    int n = 0;
    for (int i = 0; i < MAX_SOCK; i++)
        n += socks[i].state != ST_FREE;
    return n;
}

static int errno_of(err_t e)
{
    switch (e) {
    case ERR_OK:    return 0;
    case ERR_MEM: case ERR_BUF: return ENOBUFS;
    case ERR_USE:   return EADDRINUSE;
    case ERR_RTE:   return EHOSTUNREACH;
    case ERR_ISCONN: return EISCONN;
    case ERR_CONN:  return ENOTCONN;
    case ERR_RST:   return ECONNRESET;
    case ERR_ABRT:  return ECONNABORTED;
    case ERR_CLSD:  return ENOTCONN;
    case ERR_TIMEOUT: return ETIMEDOUT;
    default:        return EINVAL;
    }
}

/* ---- finishing calls that were waiting ------------------------------------------- */

static void reply_recv(struct sock *s, int rcvid, int op, uint32_t max)
{
    static struct { struct sock_addr from; char data[2048]; } out;
    int with_addr = op == SOCK_OP_RECVFROM;
    u16_t n;

    if (max > sizeof(out.data))
        max = sizeof(out.data);
    if (s->type == SOCK_DGRAM) {
        struct pbuf *p = s->dgram[0].p;
        out.from = s->dgram[0].from;
        n = pbuf_copy_partial(p, out.data, (u16_t)max, 0);     /* the rest of the datagram is lost */
        pbuf_free(p);
        memmove(&s->dgram[0], &s->dgram[1], --s->ndgram * sizeof(s->dgram[0]));
    } else {
        n = pbuf_copy_partial(s->rx, out.data, (u16_t)max, 0);
        s->rx = pbuf_free_header(s->rx, n);
        if (s->tcp) {
            out.from.addr = ip4_addr_get_u32(&s->tcp->remote_ip);
            out.from.port = lwip_htons(s->tcp->remote_port);
            tcp_recved(s->tcp, n);                              /* opens the window again */
        }
    }
    if (with_addr)
        MsgReply(rcvid, n, &out, sizeof(out.from) + n);
    else
        MsgReply(rcvid, n, out.data, n);
}

/* Can a recv be answered now? Returns 0 if it has to wait. */
static int try_recv(struct sock *s, int rcvid, int op, uint32_t max)
{
    if (s->type == SOCK_DGRAM ? s->ndgram > 0 : s->rx != 0)
        reply_recv(s, rcvid, op, max);
    else if (s->err)
        MsgError(rcvid, s->err);
    else if (s->eof)
        MsgReply(rcvid, 0, 0, 0);
    else
        return 0;
    return 1;
}

static int try_send(struct sock *s, const char *data, uint16_t len)
{
    if (tcp_sndbuf(s->tcp) < len || tcp_write(s->tcp, data, len, TCP_WRITE_FLAG_COPY) != ERR_OK)
        return 0;
    tcp_output(s->tcp);
    return 1;
}

static void take_connection(struct sock *listener, int rcvid, int coid)
{
    struct sock *s = listener->backlog[0];
    struct sock_addr peer = { 0, 0, 0 };
    memmove(&listener->backlog[0], &listener->backlog[1],
            --listener->nbacklog * sizeof(listener->backlog[0]));
    s->coid = coid;
    s->pid = listener->pid;
    if (s->tcp) {
        peer.addr = ip4_addr_get_u32(&s->tcp->remote_ip);
        peer.port = lwip_htons(s->tcp->remote_port);
    }
    MsgReply(rcvid, 0, &peer, sizeof(peer));
}

/* Something changed on s: answer whoever was waiting for it. */
static void wake(struct sock *s)
{
    if (s->wait_rcvid) {
        int done = 1;
        if (s->wait_op == SOCK_OP_ACCEPT) {
            if (s->nbacklog)
                take_connection(s, s->wait_rcvid, s->wait_coid);
            else
                done = 0;
        } else if (s->wait_op == SOCK_OP_CONNECT) {
            if (s->err)
                MsgError(s->wait_rcvid, s->err);
            else if (s->state == ST_OPEN)
                MsgReply(s->wait_rcvid, 0, 0, 0);
            else
                done = 0;
        } else {
            done = try_recv(s, s->wait_rcvid, s->wait_op, s->wait_max);
        }
        if (done)
            s->wait_rcvid = 0;
    }
    if (s->send_rcvid) {
        if (s->err || !s->tcp)
            MsgError(s->send_rcvid, s->err ? s->err : EPIPE);
        else if (try_send(s, s->send_data, s->send_len))
            MsgReply(s->send_rcvid, s->send_len, 0, 0);
        else
            return;
        s->send_rcvid = 0;
    }
}

/* ---- lwIP callbacks ----------------------------------------------------------------- */

static err_t on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
    struct sock *s = arg;
    (void)pcb; (void)err;
    if (!p)
        s->eof = 1;
    else if (s->rx)
        pbuf_cat(s->rx, p);
    else
        s->rx = p;
    wake(s);
    return ERR_OK;
}

static err_t on_sent(void *arg, struct tcp_pcb *pcb, u16_t len)
{
    (void)pcb; (void)len;
    wake(arg);
    return ERR_OK;
}

static void on_err(void *arg, err_t err)        /* lwIP has already freed the pcb */
{
    struct sock *s = arg;
    s->tcp = 0;
    s->err = s->state != ST_CONNECTING ? errno_of(err) : err == ERR_RST ? ECONNREFUSED : ETIMEDOUT;
    s->eof = 1;
    wake(s);
}

static void attach(struct sock *s, struct tcp_pcb *pcb)
{
    s->tcp = pcb;
    tcp_arg(pcb, s);
    tcp_recv(pcb, on_recv);
    tcp_sent(pcb, on_sent);
    tcp_err(pcb, on_err);
}

static err_t on_connected(void *arg, struct tcp_pcb *pcb, err_t err)
{
    struct sock *s = arg;
    (void)pcb; (void)err;
    s->state = ST_OPEN;
    wake(s);
    return ERR_OK;
}

static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err)
{
    struct sock *listener = arg, *s;
    if (err != ERR_OK || !pcb)
        return ERR_VAL;
    if (listener->nbacklog == BACKLOG || !(s = alloc(SOCK_STREAM, 0))) {
        tcp_abort(pcb);
        return ERR_ABRT;
    }
    s->state = ST_OPEN;
    attach(s, pcb);                             /* data may arrive before accept() is called */
    listener->backlog[listener->nbacklog++] = s;
    wake(listener);
    return ERR_OK;
}

static void on_datagram(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr,
                        u16_t port)
{
    struct sock *s = arg;
    (void)pcb;
    if (s->ndgram == DGRAMS) {
        pbuf_free(p);                           /* queue full: datagrams may be dropped */
        return;
    }
    s->dgram[s->ndgram].p = p;
    s->dgram[s->ndgram].from.addr = ip4_addr_get_u32(addr);
    s->dgram[s->ndgram].from.port = lwip_htons(port);
    s->ndgram++;
    wake(s);
}

/* ---- closing ---------------------------------------------------------------------------- */

static void destroy(struct sock *s)
{
    if (s->wait_rcvid) MsgError(s->wait_rcvid, EBADF);
    if (s->send_rcvid) MsgError(s->send_rcvid, EBADF);
    for (int i = 0; i < s->nbacklog; i++)
        destroy(s->backlog[i]);                 /* never accepted */
    if (s->tcp) {
        tcp_arg(s->tcp, 0);
        if (s->state != ST_LISTEN) {
            tcp_recv(s->tcp, 0);
            tcp_sent(s->tcp, 0);
            tcp_err(s->tcp, 0);
        }
        if (s->rx || tcp_close(s->tcp) != ERR_OK)
            tcp_abort(s->tcp);                  /* unread data: reset rather than a clean close */
    }
    if (s->udp)
        udp_remove(s->udp);
    if (s->rx)
        pbuf_free(s->rx);
    for (int i = 0; i < s->ndgram; i++)
        pbuf_free(s->dgram[i].p);
    s->state = ST_FREE;
}

void sock_gone(int coid)
{
    struct sock *s = by_coid(coid);
    if (s)
        destroy(s);
    for (int i = 0; i < MAX_SOCK; i++)          /* an accept() that was waiting on this coid */
        if (socks[i].state != ST_FREE && socks[i].wait_rcvid && socks[i].wait_op == SOCK_OP_ACCEPT &&
            socks[i].wait_coid == coid)
            socks[i].wait_rcvid = 0;
}

/* ---- the calls ---------------------------------------------------------------------------- */

static void do_send(struct sock *s, int rcvid, const struct _io_sock *m, const char *data,
                    uint16_t len, int to)
{
    if (s->type == SOCK_DGRAM) {
        struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, len, PBUF_RAM);
        ip_addr_t ip;
        err_t e;
        if (!p) {
            MsgError(rcvid, ENOBUFS);
            return;
        }
        memcpy(p->payload, data, len);
        ip4_addr_set_u32(&ip, m->addr);
        e = to ? udp_sendto(s->udp, p, &ip, lwip_ntohs(m->port)) : udp_send(s->udp, p);
        pbuf_free(p);
        if (e != ERR_OK)
            MsgError(rcvid, errno_of(e));
        else
            MsgReply(rcvid, len, 0, 0);
    } else if (s->err || !s->tcp || s->state != ST_OPEN) {
        MsgError(rcvid, s->err ? s->err : ENOTCONN);
    } else if (try_send(s, data, len)) {
        MsgReply(rcvid, len, 0, 0);
    } else if (s->send_rcvid) {
        MsgError(rcvid, EBUSY);                 /* one blocked sender per socket */
    } else {
        s->send_rcvid = rcvid;                  /* answered from on_sent, when there is room */
        s->send_len = len;
        memcpy(s->send_data, data, len);
    }
}

static void do_recv(struct sock *s, int rcvid, int op, uint32_t max)
{
    if (s->type == SOCK_STREAM && s->state != ST_OPEN && !s->err)
        MsgError(rcvid, ENOTCONN);
    else if (try_recv(s, rcvid, op, max))
        ;
    else if (s->wait_rcvid)
        MsgError(rcvid, EBUSY);                 /* one blocked receiver per socket */
    else {
        s->wait_rcvid = rcvid;
        s->wait_op = op;
        s->wait_max = max;
    }
}

/* ---- select() and name lookups ------------------------------------------------------- */

/* Would a recv (or accept) on s answer at once? */
static int readable(const struct sock *s)
{
    if (s->err || s->eof)
        return 1;
    if (s->state == ST_LISTEN)
        return s->nbacklog > 0;
    return s->type == SOCK_DGRAM ? s->ndgram > 0 : s->rx != 0;
}

#define SELECT_WAITERS  8
static struct {
    int      rcvid;                         /* 0: free */
    int      n, forever;
    uint32_t deadline;                      /* sys_now() milliseconds */
    int32_t  fd[SOCK_SELECT_MAX];
} waiters[SELECT_WAITERS];

/* The readable descriptors as a bit mask; a descriptor whose socket has
 * gone (closed by another thread) counts as readable, as with close(). */
static uint64_t ready_mask(const int32_t *fd, int n)
{
    uint64_t mask = 0;
    for (int i = 0; i < n; i++) {
        struct sock *s = by_coid(fd[i]);
        if (!s || readable(s))
            mask |= 1ULL << i;
    }
    return mask;
}

static void do_select(int rcvid, const struct _msg_info *info, const struct _io_sock *m)
{
    const int32_t *fd = (const int32_t *)(m + 1);
    int n = m->len / 4;
    if (m->len % 4 || n < 1 || n > SOCK_SELECT_MAX) {
        MsgError(rcvid, EINVAL);
        return;
    }
    for (int i = 0; i < n; i++) {
        struct sock *s = by_coid(fd[i]);
        if (!s || s->pid != info->pid) {        /* only one's own sockets */
            MsgError(rcvid, EBADF);
            return;
        }
    }
    uint64_t mask = ready_mask(fd, n);
    if (mask || m->arg == 0) {
        MsgReply(rcvid, 0, &mask, sizeof(mask));
        return;
    }
    for (int w = 0; w < SELECT_WAITERS; w++)
        if (!waiters[w].rcvid) {
            waiters[w].rcvid = rcvid;
            waiters[w].n = n;
            waiters[w].forever = m->arg < 0;
            waiters[w].deadline = sys_now() + (uint32_t)(m->arg < 0 ? 0 : m->arg);
            memcpy(waiters[w].fd, fd, (size_t)n * 4);
            return;
        }
    MsgError(rcvid, EAGAIN);                    /* too many threads in select() */
}

/* Called by io-net's loop after every message and tick: answer the
 * select() calls that something has become ready for, or whose time is up. */
void sock_poll(void)
{
    uint32_t now = sys_now();
    for (int w = 0; w < SELECT_WAITERS; w++) {
        if (!waiters[w].rcvid)
            continue;
        uint64_t mask = ready_mask(waiters[w].fd, waiters[w].n);
        if (mask || (!waiters[w].forever && (int32_t)(now - waiters[w].deadline) >= 0)) {
            MsgReply(waiters[w].rcvid, 0, &mask, sizeof(mask));
            waiters[w].rcvid = 0;
        }
    }
}

#define LOOKUPS 4
static int lookup_rcvid[LOOKUPS];

static void on_resolved(const char *name, const ip_addr_t *addr, void *arg)
{
    int *slot = arg;
    (void)name;
    if (!*slot)
        return;
    if (addr) {
        uint32_t a = ip4_addr_get_u32(addr);
        MsgReply(*slot, 0, &a, sizeof(a));
    } else {
        MsgError(*slot, EHOSTUNREACH);          /* no such name, or no DNS server answered */
    }
    *slot = 0;
}

static void do_resolve(int rcvid, const struct _io_sock *m)
{
    char name[256];
    ip_addr_t addr;
    if (!m->len || m->len >= sizeof(name)) {
        MsgError(rcvid, EINVAL);
        return;
    }
    memcpy(name, m + 1, m->len);
    name[m->len] = 0;
    int *slot = 0;
    for (int i = 0; i < LOOKUPS && !slot; i++)
        if (!lookup_rcvid[i])
            slot = &lookup_rcvid[i];
    if (!slot) {
        MsgError(rcvid, EAGAIN);
        return;
    }
    *slot = rcvid;
    err_t e = dns_gethostbyname(name, &addr, on_resolved, slot);
    if (e == ERR_OK)
        on_resolved(name, &addr, slot);         /* a number, or known already */
    else if (e != ERR_INPROGRESS)
        on_resolved(name, 0, slot);
}

void sock_message(int rcvid, const struct _msg_info *info, void *msg)
{
    uint16_t type = *(uint16_t *)msg;
    struct _io_sock *m = msg;
    struct sock *s = by_coid(info->coid);
    ip_addr_t ip;
    err_t e = ERR_OK;

    if (type == _IO_CONNECT) {                  /* open("/dev/socket"): nothing yet */
        MsgReply(rcvid, 0, 0, 0);
        return;
    }
    if (type == _IO_CLOSE) {
        sock_gone(info->coid);
        MsgReply(rcvid, 0, 0, 0);
        return;
    }
    if (type == _IO_READ || type == _IO_WRITE) {    /* read() and write() on a socket */
        struct _io_write *w = msg;
        if (!s)
            MsgError(rcvid, ENOTSOCK);
        else if (type == _IO_READ)
            do_recv(s, rcvid, SOCK_OP_RECV, w->nbytes);
        else if (w->nbytes > IO_WRITE_MAX)
            MsgError(rcvid, EMSGSIZE);
        else
            do_send(s, rcvid, m, (char *)(w + 1), (uint16_t)w->nbytes, 0);
        return;
    }
    if (type != _IO_SOCK) {
        MsgError(rcvid, ENOSYS);
        return;
    }

    if (m->op == SOCK_OP_SELECT) {
        do_select(rcvid, info, m);
        return;
    }
    if (m->op == SOCK_OP_RESOLVE) {
        do_resolve(rcvid, m);
        return;
    }
    if (m->op == SOCK_OP_GETNAME) {
        struct sock_addr a = { 0, 0, 0 };
        if (!s) {
            MsgError(rcvid, ENOTSOCK);
            return;
        }
        if (s->udp) {
            a.addr = ip4_addr_get_u32(&s->udp->local_ip);
            a.port = lwip_htons(s->udp->local_port);
        } else if (s->tcp) {
            a.addr = ip4_addr_get_u32(&s->tcp->local_ip);
            a.port = lwip_htons(s->tcp->local_port);
        }
        MsgReply(rcvid, 0, &a, sizeof(a));
        return;
    }
    if (m->op == SOCK_OP_IFCONFIG) {            /* ip <interface> dhcp | <address>: no socket needed */
        int r = info->msglen >= (int)(sizeof(*m) + sizeof(struct sock_ifconfig)) ?
                net_ifconfig((const struct sock_ifconfig *)(m + 1)) : -EINVAL;
        if (r < 0)
            MsgError(rcvid, -r);
        else
            MsgReply(rcvid, 0, 0, 0);
        return;
    }
    if (m->op == SOCK_OP_IFINFO) {              /* the ip command: no socket needed */
        static struct sock_ifinfo list[SOCK_IF_MAX];
        struct netif *n;
        int count = 0;
        NETIF_FOREACH(n) {
            if (count == SOCK_IF_MAX)
                break;
            struct sock_ifinfo *f = &list[count++];
            memset(f, 0, sizeof(*f));
            f->name[0] = n->name[0];
            f->name[1] = n->name[1];
            f->name[2] = (char)('0' + n->num % 10);
            f->flags = (netif_is_up(n) ? SOCK_IF_UP : 0) | (netif_is_link_up(n) ? SOCK_IF_LINK : 0) |
                       (dhcp_supplied_address(n) ? SOCK_IF_DHCP : 0) | (n == netif_default ? SOCK_IF_DEFAULT : 0);
            f->addr = ip4_addr_get_u32(netif_ip4_addr(n));
            f->mask = ip4_addr_get_u32(netif_ip4_netmask(n));
            f->gw = ip4_addr_get_u32(netif_ip4_gw(n));
            memcpy(f->mac, n->hwaddr, n->hwaddr_len < 6 ? n->hwaddr_len : 6);
            f->mtu = n->mtu;
        }
        MsgReply(rcvid, count, list, count * sizeof(list[0]));
        return;
    }
    if (m->op == SOCK_OP_SOCKET) {
        if (s)
            destroy(s);                         /* a stale socket on a reused connection id */
        if (!(s = alloc(m->arg, info->coid))) {
            MsgError(rcvid, ENFILE);
            return;
        }
        s->pid = info->pid;
        if (m->arg == SOCK_STREAM) {
            if ((s->tcp = tcp_new()) != 0)
                tcp_arg(s->tcp, s);
        } else if ((s->udp = udp_new()) != 0) {
            udp_recv(s->udp, on_datagram, s);
        }
        if (!s->tcp && !s->udp) {
            s->state = ST_FREE;
            MsgError(rcvid, ENOBUFS);
        } else {
            MsgReply(rcvid, 0, 0, 0);
        }
        return;
    }
    if (m->op == SOCK_OP_ACCEPT) {              /* arrives on the connection of the socket-to-be */
        struct sock *listener = by_coid(m->arg);
        if (!listener || listener->state != ST_LISTEN)
            MsgError(rcvid, EINVAL);
        else if (s)
            MsgError(rcvid, EISCONN);
        else if (listener->nbacklog)
            take_connection(listener, rcvid, info->coid);
        else if (listener->wait_rcvid)
            MsgError(rcvid, EBUSY);
        else {
            listener->wait_rcvid = rcvid;
            listener->wait_op = SOCK_OP_ACCEPT;
            listener->wait_coid = info->coid;
        }
        return;
    }
    if (!s) {
        MsgError(rcvid, ENOTSOCK);
        return;
    }
    ip4_addr_set_u32(&ip, m->addr);

    switch (m->op) {
    case SOCK_OP_BIND:
#if SO_REUSE
        /* A server gets its port again while connections it accepted there are
         * still closing: lwIP keeps those for two minutes. Two cannot listen
         * on one port even so. A build without SO_REUSE is as it was. */
        if (s->tcp) ip_set_option(s->tcp, SOF_REUSEADDR);
#endif
        e = s->tcp ? tcp_bind(s->tcp, &ip, lwip_ntohs(m->port))
                   : udp_bind(s->udp, &ip, lwip_ntohs(m->port));
        break;
    case SOCK_OP_LISTEN:
        if (!s->tcp || s->state != ST_NEW) {
            e = ERR_VAL;
        } else {
            struct tcp_pcb *l = tcp_listen(s->tcp);     /* replaces the pcb */
            if (!l) {
                e = ERR_MEM;
            } else {
                s->tcp = l;
                s->state = ST_LISTEN;
                tcp_arg(l, s);
                tcp_accept(l, on_accept);
            }
        }
        break;
    case SOCK_OP_CONNECT:
        if (s->udp) {
            e = udp_connect(s->udp, &ip, lwip_ntohs(m->port));
        } else if (s->state != ST_NEW) {
            e = ERR_ISCONN;
        } else {
            attach(s, s->tcp);
            e = tcp_connect(s->tcp, &ip, lwip_ntohs(m->port), on_connected);
            if (e == ERR_OK) {
                s->state = ST_CONNECTING;
                s->wait_rcvid = rcvid;          /* answered from on_connected or on_err */
                s->wait_op = SOCK_OP_CONNECT;
                return;
            }
        }
        break;
    case SOCK_OP_NODELAY:
        if (!s->tcp || s->state == ST_LISTEN)
            e = ERR_VAL;
        else if (m->arg)
            tcp_nagle_disable(s->tcp);
        else
            tcp_nagle_enable(s->tcp);
        break;
    case SOCK_OP_SEND:
    case SOCK_OP_SENDTO:
        if (m->len > IO_SOCK_MAX || (m->op == SOCK_OP_SENDTO && !s->udp))
            MsgError(rcvid, m->len > IO_SOCK_MAX ? EMSGSIZE : EOPNOTSUPP);
        else
            do_send(s, rcvid, m, (char *)(m + 1), m->len, m->op == SOCK_OP_SENDTO);
        return;
    case SOCK_OP_RECV:
    case SOCK_OP_RECVFROM:
        do_recv(s, rcvid, m->op, (uint32_t)m->arg);
        return;
    default:
        MsgError(rcvid, ENOSYS);
        return;
    }
    if (e != ERR_OK)
        MsgError(rcvid, errno_of(e));
    else
        MsgReply(rcvid, 0, 0, 0);
}
