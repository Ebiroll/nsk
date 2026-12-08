/*
 * ws: a small WebSocket (RFC 6455) server and client. See ws.h.
 *
 * Ported to C for NSK from MengRao/websocket (websocket.h):
 *
 * MIT License
 *
 * Copyright (c) 2020 Meng Rao <raomeng1@gmail.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 *
 * Changes from the original: C instead of C++ templates; select() instead
 * of non-blocking sockets; header names compared without regard to case;
 * a random Sec-WebSocket-Key and masking key on the client side (the
 * original sends a fixed key and a zero mask); pings answered with pongs;
 * SHA-1 written out plainly.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <netdb.h>
#include "neutrino.h"
#include "ws.h"

#define GUID "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

/* ---- SHA-1 and base64, for the handshake ------------------------------------------- */

static uint32_t rol(uint32_t v, int n) { return v << n | v >> (32 - n); }

static void sha1(const uint8_t *data, size_t len, uint8_t out[20])
{
    uint32_t h[5] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 };
    uint8_t block[64];
    uint64_t bits = (uint64_t)len * 8;
    size_t total = (len + 9 + 63) / 64 * 64;

    for (size_t off = 0; off < total; off += 64) {
        for (int i = 0; i < 64; i++) {
            size_t k = off + (size_t)i;
            block[i] = k < len ? data[k] : k == len ? 0x80 :
                       k >= total - 8 ? (uint8_t)(bits >> (8 * (total - 1 - k))) : 0;
        }
        uint32_t w[80], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 16; i++)
            w[i] = (uint32_t)block[4 * i] << 24 | (uint32_t)block[4 * i + 1] << 16 |
                   (uint32_t)block[4 * i + 2] << 8 | block[4 * i + 3];
        for (int i = 16; i < 80; i++)
            w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20)      { f = (b & c) | (~b & d);          k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d;                   k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else             { f = b ^ c ^ d;                   k = 0xCA62C1D6; }
            uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    for (int i = 0; i < 20; i++)
        out[i] = (uint8_t)(h[i / 4] >> (24 - 8 * (i % 4)));
}

static void base64(const uint8_t *in, size_t len, char *out)
{
    static const char tb[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < len ? (uint32_t)in[i + 1] << 8 : 0) |
                     (i + 2 < len ? in[i + 2] : 0);
        out[o++] = tb[v >> 18 & 63];
        out[o++] = tb[v >> 12 & 63];
        out[o++] = i + 1 < len ? tb[v >> 6 & 63] : '=';
        out[o++] = i + 2 < len ? tb[v & 63] : '=';
    }
    out[o] = 0;
}

/* The Sec-WebSocket-Accept value for a key. */
static void accept_value(const char *key, char out[29])
{
    char text[128];
    uint8_t digest[20];
    int n = snprintf(text, sizeof(text), "%s" GUID, key);
    sha1((const uint8_t *)text, (size_t)n, digest);
    base64(digest, 20, out);
}

/* Random bytes for keys and masks: the hardware generator if there is one,
 * mixed with the clock either way. Masks need not be secret, only unpredictable
 * to the other side. */
static void some_random(uint8_t *out, size_t n)
{
    static uint64_t state;
    size_t got = 0;
    int fd = open("/dev/random", O_RDONLY);
    if (fd >= 0) {
        long r = read(fd, out, n);
        got = r > 0 ? (size_t)r : 0;
        close(fd);
    }
    state ^= ClockTime() * 0x9E3779B97F4A7C15ULL;
    for (size_t i = 0; i < n; i++) {
        state ^= state << 13; state ^= state >> 7; state ^= state << 17;
        out[i] = (uint8_t)(i < got ? out[i] ^ (uint8_t)state : (uint8_t)state);
    }
}

/* ---- connections ------------------------------------------------------------------- */

static void conn_reset(struct ws_conn *c, int fd)
{
    c->fd = fd;
    c->open = c->closing = c->client = 0;
    c->have = c->msg_len = 0;
    c->msg_opcode = 0;
    c->user = 0;
}

static int write_all(struct ws_conn *c, const void *data, size_t len)
{
    const uint8_t *p = data;
    while (len) {
        long r = send(c->fd, p, len, 0);
        if (r <= 0)
            return -1;
        p += r;
        len -= (size_t)r;
    }
    return 0;
}

int ws_send(struct ws_conn *c, int opcode, const void *data, uint32_t len)
{
    uint8_t h[14], mask[4];
    size_t hl = 2;
    if (c->fd < 0 || (!c->open && opcode != WS_CLOSE))
        return -1;
    h[0] = (uint8_t)(0x80 | (opcode & 15));                     /* always the final fragment */
    h[1] = c->client ? 0x80 : 0;
    if (len < 126) {
        h[1] |= (uint8_t)len;
    } else if (len < 65536) {
        h[1] |= 126;
        h[2] = (uint8_t)(len >> 8);
        h[3] = (uint8_t)len;
        hl = 4;
    } else {
        h[1] |= 127;
        for (int i = 0; i < 8; i++)
            h[2 + i] = i < 4 ? 0 : (uint8_t)(len >> (8 * (7 - i)));
        hl = 10;
    }
    pthread_mutex_lock(&c->send_lock);
    int r = 0;
    if (c->client) {                                            /* a client masks what it sends */
        uint8_t chunk[512];
        some_random(mask, 4);
        memcpy(h + hl, mask, 4);
        r = write_all(c, h, hl + 4);
        for (uint32_t off = 0; !r && off < len; off += sizeof(chunk)) {
            uint32_t n = len - off < sizeof(chunk) ? len - off : (uint32_t)sizeof(chunk);
            for (uint32_t i = 0; i < n; i++)
                chunk[i] = ((const uint8_t *)data)[off + i] ^ mask[(off + i) & 3];
            r = write_all(c, chunk, n);
        }
    } else {
        r = write_all(c, h, hl);
        if (!r && len)
            r = write_all(c, data, len);
    }
    pthread_mutex_unlock(&c->send_lock);
    return r;
}

int ws_send_text(struct ws_conn *c, const char *text)
{
    return ws_send(c, WS_TEXT, text, (uint32_t)strlen(text));
}

void ws_close(struct ws_conn *c, int code, const char *reason)
{
    uint8_t body[125];
    size_t n = 0;
    if (c->fd < 0 || c->closing)
        return;
    if (code != 1005) {
        body[0] = (uint8_t)(code >> 8);
        body[1] = (uint8_t)code;
        n = 2 + (size_t)snprintf((char *)body + 2, sizeof(body) - 2, "%s", reason ? reason : "");
        if (n > sizeof(body))
            n = sizeof(body);
    }
    c->closing = 1;
    ws_send(c, WS_CLOSE, body, (uint32_t)n);
}

/* The connection is over: tell the program (if it was open) and free it. */
static void conn_end(struct ws_conn *c, const struct ws_handler *h, int code, const char *reason)
{
    if (c->fd < 0)
        return;
    close(c->fd);
    c->fd = -1;
    if (c->open && h && h->on_close)
        h->on_close(c, code, reason, h->ctx);
    c->open = 0;
}

/* One frame from the front of the buffer. Returns its size, 0 if it has
 * not all arrived yet, or -1 if the connection has ended. */
static int frame(struct ws_conn *c, const struct ws_handler *h)
{
    uint8_t *p = c->buf;
    if (c->have < 2)
        return 0;
    int fin = p[0] >> 7, opcode = p[0] & 15, masked = p[1] >> 7;
    uint64_t len = p[1] & 127;
    size_t hl = 2;
    if (len == 126) {
        if (c->have < 4)
            return 0;
        len = (uint64_t)p[2] << 8 | p[3];
        hl = 4;
    } else if (len == 127) {
        if (c->have < 10)
            return 0;
        len = 0;
        for (int i = 0; i < 8; i++)
            len = len << 8 | p[2 + i];
        hl = 10;
    }
    if (len > WS_MAX_MSG || (opcode >= 8 && (len > 125 || !fin))) {
        ws_close(c, 1009, "message too big");
        conn_end(c, h, 1009, "message too big");
        return -1;
    }
    if (masked != !c->client) {                 /* clients must mask, servers must not */
        ws_close(c, 1002, "masking");
        conn_end(c, h, 1002, "masking");
        return -1;
    }
    size_t mo = hl;
    if (masked)
        hl += 4;
    if (c->have < hl + len)
        return 0;
    uint8_t *data = p + hl;
    if (masked)
        for (uint64_t i = 0; i < len; i++)
            data[i] ^= p[mo + (i & 3)];

    if (opcode == WS_CLOSE) {
        int code = len >= 2 ? data[0] << 8 | data[1] : 1005;
        char reason[124] = "";
        if (len > 2)
            memcpy(reason, data + 2, len - 2 < sizeof(reason) - 1 ? len - 2 : sizeof(reason) - 1);
        ws_close(c, code == 1005 ? 1000 : code, "");            /* answer it, then end */
        conn_end(c, h, code, reason);
        return -1;
    }
    if (opcode == WS_PING) {
        ws_send(c, WS_PONG, data, (uint32_t)len);
    } else if (opcode == WS_PONG) {
        ;
    } else if (opcode == WS_CONT || opcode == WS_TEXT || opcode == WS_BINARY) {
        if (opcode != WS_CONT) {
            c->msg_opcode = opcode;
            c->msg_len = 0;
        } else if (!c->msg_opcode) {
            ws_close(c, 1002, "unexpected continuation");
            conn_end(c, h, 1002, "unexpected continuation");
            return -1;
        }
        if (c->msg_len + len > WS_MAX_MSG) {
            ws_close(c, 1009, "message too big");
            conn_end(c, h, 1009, "message too big");
            return -1;
        }
        memcpy(c->msg + c->msg_len, data, len);
        c->msg_len += (uint32_t)len;
        if (fin) {
            int op = c->msg_opcode;
            c->msg_opcode = 0;
            if (h && h->on_message)
                h->on_message(c, op, c->msg, c->msg_len, h->ctx);
        }
    } else {
        ws_close(c, 1002, "unknown opcode");
        conn_end(c, h, 1002, "unknown opcode");
        return -1;
    }
    return (int)(hl + len);
}

/* Handle the frames that have arrived; keep a partial one for later. */
static int frames(struct ws_conn *c, const struct ws_handler *h)
{
    for (;;) {
        int n = frame(c, h);
        if (n < 0)
            return -1;
        if (n == 0)
            return 0;
        memmove(c->buf, c->buf + n, c->have - (uint32_t)n);
        c->have -= (uint32_t)n;
    }
}

/* Read what the socket has. -1 if the connection ended. */
static int fill(struct ws_conn *c, const struct ws_handler *h)
{
    if (c->have >= sizeof(c->buf)) {
        ws_close(c, 1009, "message too big");
        conn_end(c, h, 1009, "message too big");
        return -1;
    }
    long r = recv(c->fd, c->buf + c->have, sizeof(c->buf) - c->have, 0);
    if (r <= 0) {
        conn_end(c, h, c->closing ? 1000 : 1006, r < 0 ? "read error" : "connection closed");
        return -1;
    }
    c->have += (uint32_t)r;
    return 0;
}

/* The value of header `name` in the head of an HTTP message, into val. */
static int header(const char *head, const char *name, char *val, size_t size)
{
    size_t nl = strlen(name);
    for (const char *line = strstr(head, "\r\n"); line && line[2] != '\r'; line = strstr(line + 2, "\r\n")) {
        const char *l = line + 2;
        if (!strncasecmp(l, name, nl) && l[nl] == ':') {
            const char *v = l + nl + 1, *end = strstr(v, "\r\n");
            while (*v == ' ' || *v == '\t')
                v++;
            while (end > v && (end[-1] == ' ' || end[-1] == '\t'))
                end--;
            size_t n = (size_t)(end - v);
            if (n >= size)
                return 0;
            memcpy(val, v, n);
            val[n] = 0;
            return 1;
        }
    }
    return 0;
}

/* Does a comma-separated header value contain token (any case)? */
static int has_token(const char *val, const char *token)
{
    size_t n = strlen(token);
    for (const char *p = val; *p; p++)
        if (!strncasecmp(p, token, n) && (p == val || p[-1] == ' ' || p[-1] == ',') &&
            (!p[n] || p[n] == ',' || p[n] == ' '))
            return 1;
    return 0;
}

/* ---- server ------------------------------------------------------------------------ */

int ws_server_init(struct ws_server *s, const char *ip, uint16_t port, const struct ws_handler *h)
{
    struct sockaddr_in a = { sizeof(a), AF_INET, htons(port), { 0 }, { 0 } };
    if (inet_pton(AF_INET, ip, &a.sin_addr) != 1) {
        errno = EINVAL;
        return -1;
    }
    s->h = *h;
    for (int i = 0; i < WS_MAX_CONNS; i++) {
        conn_reset(&s->conns[i], -1);
        pthread_mutex_init(&s->conns[i].send_lock, 0);
    }
    s->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (s->listen_fd < 0)
        return -1;
    if (bind(s->listen_fd, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(s->listen_fd, WS_MAX_CONNS) < 0) {
        int e = errno;
        close(s->listen_fd);
        s->listen_fd = -1;
        errno = e;
        return -1;
    }
    return 0;
}

static void reject(struct ws_conn *c, const char *status)
{
    char resp[160];
    int n = snprintf(resp, sizeof(resp), "HTTP/1.1 %s\r\nSec-WebSocket-Version: 13\r\nContent-Length: 0\r\n\r\n",
                     status);
    write_all(c, resp, (size_t)n);
    close(c->fd);
    c->fd = -1;
}

/* The client's HTTP upgrade request, once all of it has arrived. */
static void handshake(struct ws_server *s, struct ws_conn *c)
{
    char *end, uri[512], host[128], origin[128], proto[128], val[128], key[64];
    c->buf[c->have < sizeof(c->buf) ? c->have : sizeof(c->buf) - 1] = 0;
    end = strstr((char *)c->buf, "\r\n\r\n");
    if (!end) {
        if (c->have >= 8192)
            reject(c, "431 Request Header Fields Too Large");
        return;                                 /* wait for the rest */
    }
    end[2] = 0;                                 /* the head, ending in one \r\n */
    const char *req = (const char *)c->buf, *sp;
    if (strncmp(req, "GET ", 4) || !(sp = strchr(req + 4, ' ')) || (size_t)(sp - req - 4) >= sizeof(uri)) {
        reject(c, "400 Bad Request");
        return;
    }
    memcpy(uri, req + 4, (size_t)(sp - req - 4));
    uri[sp - req - 4] = 0;
    if (!header(req, "Host", host, sizeof(host)) || !header(req, "Sec-WebSocket-Key", key, sizeof(key)) ||
        strlen(key) != 24 || !header(req, "Upgrade", val, sizeof(val)) || strcasecmp(val, "websocket") ||
        !header(req, "Connection", val, sizeof(val)) || !has_token(val, "upgrade")) {
        reject(c, "400 Bad Request");
        return;
    }
    if (!header(req, "Sec-WebSocket-Version", val, sizeof(val)) || strcmp(val, "13")) {
        reject(c, "426 Upgrade Required");
        return;
    }
    int has_origin = header(req, "Origin", origin, sizeof(origin));
    int has_proto = header(req, "Sec-WebSocket-Protocol", proto, sizeof(proto));
    if (s->h.on_connect && !s->h.on_connect(c, uri, host, has_origin ? origin : 0, has_proto ? proto : 0, s->h.ctx)) {
        reject(c, "403 Forbidden");
        return;
    }
    char acc[29], resp[320];
    accept_value(key, acc);
    int n = snprintf(resp, sizeof(resp), "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                     "Connection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n", acc);
    if (has_proto) {                            /* agree to the first protocol offered */
        char *comma = strchr(proto, ',');
        if (comma)
            *comma = 0;
        n += snprintf(resp + n, sizeof(resp) - (size_t)n, "Sec-WebSocket-Protocol: %s\r\n", proto);
    }
    n += snprintf(resp + n, sizeof(resp) - (size_t)n, "\r\n");
    uint32_t used = (uint32_t)(end + 4 - (char *)c->buf);
    memmove(c->buf, c->buf + used, c->have - used); /* frames sent right behind the request */
    c->have -= used;
    c->open = 1;
    if (write_all(c, resp, (size_t)n) < 0)
        conn_end(c, &s->h, 1006, "write error");
    else
        frames(c, &s->h);
}

int ws_server_poll(struct ws_server *s, int timeout_ms)
{
    fd_set r;
    struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
    int top = s->listen_fd;
    if (s->listen_fd < 0)
        return -1;
    FD_ZERO(&r);
    FD_SET(s->listen_fd, &r);
    for (int i = 0; i < WS_MAX_CONNS; i++)
        if (s->conns[i].fd >= 0) {
            FD_SET(s->conns[i].fd, &r);
            if (s->conns[i].fd > top)
                top = s->conns[i].fd;
        }
    int n = select(top + 1, &r, 0, 0, timeout_ms < 0 ? 0 : &tv);
    if (n <= 0)
        return n < 0 && errno == EBADF ? -1 : 0;

    if (FD_ISSET(s->listen_fd, &r)) {
        struct sockaddr_in peer;
        socklen_t len = sizeof(peer);
        int fd = accept(s->listen_fd, (struct sockaddr *)&peer, &len);
        if (fd >= 0) {
            struct ws_conn *c = 0;
            for (int i = 0; i < WS_MAX_CONNS && !c; i++)
                if (s->conns[i].fd < 0)
                    c = &s->conns[i];
            if (c) {
                conn_reset(c, fd);
                c->peer = peer;
            } else {
                static const char busy[] = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\n\r\n";
                send(fd, busy, sizeof(busy) - 1, 0);
                close(fd);
            }
        }
    }
    for (int i = 0; i < WS_MAX_CONNS; i++) {
        struct ws_conn *c = &s->conns[i];
        if (c->fd < 0 || !FD_ISSET(c->fd, &r))
            continue;
        if (fill(c, &s->h) < 0)
            continue;
        if (c->open)
            frames(c, &s->h);
        else
            handshake(s, c);
    }
    return n;
}

void ws_server_broadcast(struct ws_server *s, int opcode, const void *data, uint32_t len)
{
    for (int i = 0; i < WS_MAX_CONNS; i++)
        if (s->conns[i].fd >= 0 && s->conns[i].open && !s->conns[i].closing)
            ws_send(&s->conns[i], opcode, data, len);
}

void ws_server_shutdown(struct ws_server *s)
{
    for (int i = 0; i < WS_MAX_CONNS; i++) {
        ws_close(&s->conns[i], 1001, "going away");
        conn_end(&s->conns[i], &s->h, 1001, "going away");
    }
    if (s->listen_fd >= 0)
        close(s->listen_fd);
    s->listen_fd = -1;
}

/* ---- client ------------------------------------------------------------------------ */

int ws_connect(struct ws_conn *c, const char *host, uint16_t port, const char *uri,
               const char *origin, const char *protocol, int timeout_ms)
{
    struct addrinfo hints = { 0 }, *res = 0;
    char portstr[8];
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(portstr, sizeof(portstr), "%u", port);
    pthread_mutex_init(&c->send_lock, 0);
    conn_reset(c, -1);
    if (getaddrinfo(host, portstr, &hints, &res) != 0 || !res) {
        errno = EHOSTUNREACH;
        return -1;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0 || connect(fd, res->ai_addr, res->ai_addrlen) < 0) {
        int e = errno;
        freeaddrinfo(res);
        if (fd >= 0)
            close(fd);
        errno = e;
        return -1;
    }
    conn_reset(c, fd);
    c->client = 1;
    memcpy(&c->peer, res->ai_addr, sizeof(c->peer));
    freeaddrinfo(res);

    uint8_t raw[16];
    char key[25], expect[29], req[1024];
    some_random(raw, sizeof(raw));
    base64(raw, sizeof(raw), key);
    accept_value(key, expect);
    int n = snprintf(req, sizeof(req), "GET %s HTTP/1.1\r\nHost: %s:%u\r\nUpgrade: websocket\r\n"
                     "Connection: Upgrade\r\nSec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n",
                     uri, host, port, key);
    if (origin)
        n += snprintf(req + n, sizeof(req) - (size_t)n, "Origin: %s\r\n", origin);
    if (protocol)
        n += snprintf(req + n, sizeof(req) - (size_t)n, "Sec-WebSocket-Protocol: %s\r\n", protocol);
    n += snprintf(req + n, sizeof(req) - (size_t)n, "\r\n");
    if (n >= (int)sizeof(req) || write_all(c, req, (size_t)n) < 0) {
        close(fd);
        c->fd = -1;
        errno = EMSGSIZE;
        return -1;
    }

    /* the answer: 101, with the right Sec-WebSocket-Accept */
    uint64_t deadline = ClockTime() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 10000) * 1000000ULL;
    char *end = 0;
    while (!end) {
        uint64_t now = ClockTime();
        fd_set r;
        long left = now < deadline ? (long)((deadline - now) / 1000000) : 0;
        struct timeval tv = { left / 1000, (left % 1000) * 1000 };
        FD_ZERO(&r);
        FD_SET(fd, &r);
        if (left <= 0 || select(fd + 1, &r, 0, 0, &tv) <= 0) {
            close(fd);
            c->fd = -1;
            errno = ETIMEDOUT;
            return -1;
        }
        long got = recv(fd, c->buf + c->have, sizeof(c->buf) - 1 - c->have, 0);
        if (got <= 0) {
            close(fd);
            c->fd = -1;
            errno = ECONNRESET;
            return -1;
        }
        c->have += (uint32_t)got;
        c->buf[c->have] = 0;
        end = strstr((char *)c->buf, "\r\n\r\n");
        if (!end && c->have >= sizeof(c->buf) - 1)
            break;
    }
    char val[64];
    if (end)
        end[2] = 0;
    const char *resp = (const char *)c->buf;
    if (!end || strncmp(resp, "HTTP/1.1 101", 12) || !header(resp, "Sec-WebSocket-Accept", val, sizeof(val)) ||
        strcmp(val, expect)) {
        close(fd);
        c->fd = -1;
        errno = EPROTO;                         /* the server did not upgrade */
        return -1;
    }
    uint32_t used = (uint32_t)(end + 4 - (char *)c->buf);
    memmove(c->buf, c->buf + used, c->have - used);
    c->have -= used;
    c->open = 1;
    return 0;
}

int ws_client_poll(struct ws_conn *c, const struct ws_handler *h, int timeout_ms)
{
    if (c->fd < 0)
        return -1;
    if (c->have && frames(c, h) < 0)            /* frames that came with the handshake */
        return -1;
    fd_set r;
    struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
    FD_ZERO(&r);
    FD_SET(c->fd, &r);
    int n = select(c->fd + 1, &r, 0, 0, timeout_ms < 0 ? 0 : &tv);
    if (n < 0) {
        conn_end(c, h, 1006, "select failed");
        return -1;
    }
    if (n == 0)
        return 0;
    if (fill(c, h) < 0 || frames(c, h) < 0)
        return -1;
    return 0;
}
