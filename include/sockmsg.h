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
#include <stdint.h>

#define _IO_SOCK        0x180
#define IO_SOCK_MAX     1024            /* data bytes per message */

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
};

struct _io_sock {
    uint16_t    type;                   /* _IO_SOCK */
    uint16_t    op;
    int32_t     arg;
    uint32_t    addr;
    uint16_t    port;
    uint16_t    len;
};

struct sock_addr {
    uint32_t    addr;
    uint16_t    port;
    uint16_t    zero;
};
