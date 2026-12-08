/*
 * ws: a small WebSocket (RFC 6455) server and client in C, for NSK.
 *
 * A port of MengRao/websocket (MIT, Copyright (c) 2020 Meng Rao
 * <raomeng1@gmail.com>, https://github.com/MengRao/websocket) from C++
 * templates to C: the same shape (a poll loop that calls back on connect,
 * message and close; broadcast to all clients), using select() instead of
 * non-blocking sockets, which NSK does not have. See ws.c for the licence.
 *
 * Plain ws:// over TCP; no TLS (wss://) and no extensions (no compression).
 * A message (all its fragments together) may be up to WS_MAX_MSG bytes.
 */
#pragma once
#include <stdint.h>
#include <pthread.h>
#include <netinet/in.h>

#define WS_CONT         0
#define WS_TEXT         1
#define WS_BINARY       2
#define WS_CLOSE        8
#define WS_PING         9
#define WS_PONG         10

#define WS_MAX_MSG      16384           /* bytes in one message */
#define WS_MAX_CONNS    4               /* clients of one server at once */

struct ws_conn {
    int                 fd;             /* -1: free */
    int                 open;           /* the handshake is done */
    int                 client;         /* we are the client: our frames are masked */
    int                 closing;        /* a close frame has been sent */
    struct sockaddr_in  peer;
    void               *user;           /* for the program */
    pthread_mutex_t     send_lock;      /* sends may come from other threads */
    uint32_t            have;           /* bytes in buf */
    uint8_t             buf[WS_MAX_MSG + 16];
    uint32_t            msg_len;        /* a fragmented message being put together */
    int                 msg_opcode;
    uint8_t             msg[WS_MAX_MSG];
};

struct ws_handler {
    /* A client wants to open a connection (server side only). Return 1 to
     * accept it. origin and protocol are 0 if the request had none. */
    int  (*on_connect)(struct ws_conn *c, const char *uri, const char *host, const char *origin,
                       const char *protocol, void *ctx);
    /* A whole message (WS_TEXT or WS_BINARY). Pings are answered here. */
    void (*on_message)(struct ws_conn *c, int opcode, const uint8_t *data, uint32_t len, void *ctx);
    /* The connection has ended. code 1005: closed without a code; 1006: the
     * TCP connection ended without a close frame. */
    void (*on_close)(struct ws_conn *c, int code, const char *reason, void *ctx);
    void *ctx;
};

struct ws_server {
    int                 listen_fd;
    struct ws_handler   h;
    struct ws_conn      conns[WS_MAX_CONNS];
};

/* Server: listen on ip ("0.0.0.0" for all) and port. 0 or -1 (errno). */
int  ws_server_init(struct ws_server *s, const char *ip, uint16_t port, const struct ws_handler *h);
/* Wait up to timeout_ms (-1: no limit) for something to happen and handle
 * it: new clients, messages, closes. Returns -1 only if the server is gone. */
int  ws_server_poll(struct ws_server *s, int timeout_ms);
/* Send to every open connection. */
void ws_server_broadcast(struct ws_server *s, int opcode, const void *data, uint32_t len);
void ws_server_shutdown(struct ws_server *s);

/* Client: connect to host (a name or an address), do the handshake for
 * uri. 0, or -1 with the reason in errno (ETIMEDOUT, ECONNREFUSED, EPROTO
 * for a refused upgrade). */
int  ws_connect(struct ws_conn *c, const char *host, uint16_t port, const char *uri,
                const char *origin, const char *protocol, int timeout_ms);
/* Client: wait up to timeout_ms for messages and handle them. 0 while the
 * connection lasts, -1 once it has closed (on_close has been called). */
int  ws_client_poll(struct ws_conn *c, const struct ws_handler *h, int timeout_ms);

/* Both sides. A message longer than one frame is sent as one frame. */
int  ws_send(struct ws_conn *c, int opcode, const void *data, uint32_t len);
int  ws_send_text(struct ws_conn *c, const char *text);
void ws_close(struct ws_conn *c, int code, const char *reason);
