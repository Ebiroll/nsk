/*
 * The messages behind the socket calls. A socket is a connection to the
 * network process (name /dev/socket); each call is one message on it. The
 * C library hides this (user/lib/socket.c); io-net implements it.
 * NSK's own format. (QNX's io-pkt works the same way with its own.)
 *
 * Addresses and ports are in network byte order, as in struct sockaddr_in.
 * The reply status is >= 0 (often a byte count) or -errno.
 */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <stdint.h>

#define _IO_SOCK        0x180
#define IO_SOCK_MAX     2048            /* data bytes per message: a whole Ethernet datagram fits */

enum {
    SOCK_OP_SOCKET = 1,     /* arg = SOCK_STREAM or SOCK_DGRAM */
    SOCK_OP_BIND,           /* addr, port */
    SOCK_OP_LISTEN,         /* arg = backlog */
    SOCK_OP_ACCEPT,         /* sent on a new connection; arg = the listening socket.
                               Reply data: struct sock_addr of the peer. Blocks. */
    SOCK_OP_CONNECT,        /* addr, port. Blocks until connected or refused. */
    SOCK_OP_SEND,           /* len bytes follow. Blocks while the send buffer is full. */
    SOCK_OP_SENDTO,         /* addr, port; len bytes follow (UDP) */
    SOCK_OP_RECV,           /* arg = most bytes wanted. Reply data: the bytes. Blocks.
                               Status 0: the peer closed. */
    SOCK_OP_RECVFROM,       /* the same, but the reply data starts with a struct sock_addr */
    SOCK_OP_NODELAY,        /* arg = 1: send small pieces at once (TCP_NODELAY) */
    SOCK_OP_IFINFO,         /* no socket needed. Reply data: struct sock_ifinfo, one per
                               interface; the status is how many */
    SOCK_OP_SELECT,         /* arg = timeout in ms (-1: none); len bytes of int32 socket
                               descriptors (the caller's own) follow. Blocks until one
                               of them is readable or the time is up. Reply data: a
                               uint64_t, bit i set if descriptor i is readable. */
    SOCK_OP_RESOLVE,        /* no socket needed; len bytes of a host name follow. Reply
                               data: a uint32_t IPv4 address. Blocks for DNS. */
    SOCK_OP_GETNAME,        /* the socket's own address. Reply data: struct sock_addr */
    SOCK_OP_IFCONFIG,       /* no socket needed; a struct sock_ifconfig follows: how an
                               interface gets its address, or the name server */
};

#define SOCK_SELECT_MAX 32              /* descriptors in one SOCK_OP_SELECT */

struct _io_sock {
    uint16_t    type;                   /* _IO_SOCK */
    uint16_t    op;
    int32_t     arg;
    uint32_t    addr;
    uint16_t    port;
    uint16_t    len;
};

#define SOCK_IF_UP      0x01            /* administratively up */
#define SOCK_IF_LINK    0x02            /* the cable is in and the link is up */
#define SOCK_IF_DHCP    0x04            /* the address came from DHCP */
#define SOCK_IF_DEFAULT 0x08            /* the default route goes here */
#define SOCK_IF_MAX     4

struct sock_ifinfo {
    char        name[4];                /* "en0", "lo0" */
    uint32_t    flags;                  /* SOCK_IF_* */
    uint32_t    addr, mask, gw;         /* network byte order; 0 if none */
    uint8_t     mac[6];
    uint16_t    mtu;
};

struct sock_addr {
    uint32_t    addr;
    uint16_t    port;
    uint16_t    zero;
};

struct sock_ifconfig {
    char        name[4];                /* "en" or "wl": the digit does not matter. "dns": the name server in addr */
    uint32_t    fixed;                  /* 0: by DHCP; 1: addr, mask and gw below */
    uint32_t    addr, mask, gw;         /* network byte order; gw 0: none */
};
#ifdef __cplusplus
}
#endif
