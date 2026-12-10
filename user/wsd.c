/*
 * wsd: a WebSocket server on TCP port 1234, on the lines of the Server
 * class of MengRao/websocket's examples: it logs each connection, answers
 * "ping" with "pong", echoes every other message to its sender, and once a
 * second broadcasts a performance message to all clients:
 *
 *   {"type":"perf","uptime_ms":...,"switches":...,"free_kib":...,"clients":...}
 *
 * Start it from the shell with "run /proc/boot/wsd"; connect from a browser
 * console with  ws = new WebSocket("ws://<board>:1234/"); ws.onmessage = e =>
 * console.log(e.data); ws.send("ping").
 *
 * "run /proc/boot/wsd 1" runs the self test instead: a client of the same
 * library against this server over loopback (handshake, text and binary
 * messages up to the size limit, ping, close codes).
 */
#ifdef __USAGE
%C - a WebSocket server on TCP port 1234: echo, ping, perf messages

%C          serve; from a browser: new WebSocket("ws://<board>:1234/")
%C 1        self test over loopback
#endif
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <nsk.h>
#include "neutrino.h"
#include "nskinfo.h"
#include "ws.h"

#define PORT 1234

static int clients;

static int on_connect(struct ws_conn *c, const char *uri, const char *host, const char *origin,
                      const char *protocol, void *ctx)
{
    (void)ctx;
    printf("wsd: connection from %s:%u, uri %s, host %s%s%s%s%s\n", inet_ntoa(c->peer.sin_addr),
           ntohs(c->peer.sin_port), uri, host, origin ? ", origin " : "", origin ? origin : "",
           protocol ? ", protocol " : "", protocol ? protocol : "");
    clients++;
    return 1;
}

static void on_message(struct ws_conn *c, int opcode, const uint8_t *data, uint32_t len, void *ctx)
{
    (void)ctx;
    if (opcode == WS_TEXT && len == 4 && !memcmp(data, "ping", 4))
        ws_send_text(c, "pong");
    else
        ws_send(c, opcode, data, len);          /* echo */
}

static void on_close(struct ws_conn *c, int code, const char *reason, void *ctx)
{
    (void)ctx;
    clients--;
    printf("wsd: %s:%u closed, code %d%s%s\n", inet_ntoa(c->peer.sin_addr), ntohs(c->peer.sin_port), code,
           *reason ? ", " : "", reason);
}

static int serve(void)
{
    static struct ws_server server;
    struct ws_handler h = { on_connect, on_message, on_close, 0 };
    if (ws_server_init(&server, "0.0.0.0", PORT, &h) < 0) {
        printf("wsd: cannot listen on port %d (errno %d)\n", PORT, errno);
        return 1;
    }
    pthread_setname_np(0, "wsd");
    printf("wsd: WebSocket server on port %d\n", PORT);
    uint64_t next = ClockTime() + 1000000000ULL;
    for (;;) {
        uint64_t now = ClockTime();
        int wait = now < next ? (int)((next - now) / 1000000) : 0;
        if (ws_server_poll(&server, wait) < 0)
            return 1;
        if (ClockTime() >= next) {
            struct nsk_sys_info sys;
            char perf[160];
            nsk_info(NSK_INFO_SYS, 0, &sys);
            snprintf(perf, sizeof(perf),
                     "{\"type\":\"perf\",\"uptime_ms\":%lu,\"switches\":%lu,\"free_kib\":%lu,\"clients\":%d}",
                     (unsigned long)(ClockTime() / 1000000), (unsigned long)sys.thread_switches,
                     (unsigned long)sys.pages_free * 4, clients);
            if (clients)
                ws_server_broadcast(&server, WS_TEXT, perf, (uint32_t)strlen(perf));
            next += 1000000000ULL;
        }
    }
}

/* ---- self test --------------------------------------------------------------------- */

static int passed, failed;
#define CHECK(c) do { if (c) passed++; else { failed++; \
    printf("wsd: FAILED line %d: %s (errno %d)\n", __LINE__, #c, errno); } } while (0)

static struct ws_server tserver;
static volatile int tstop;
static char last_uri[64], last_proto[32];
static int closes, last_close_code;

static int t_connect(struct ws_conn *c, const char *uri, const char *host, const char *origin,
                     const char *protocol, void *ctx)
{
    (void)c; (void)host; (void)origin; (void)ctx;
    snprintf(last_uri, sizeof(last_uri), "%s", uri);
    snprintf(last_proto, sizeof(last_proto), "%s", protocol ? protocol : "");
    return strcmp(uri, "/forbidden") != 0;
}

static void t_close(struct ws_conn *c, int code, const char *reason, void *ctx)
{
    (void)c; (void)reason; (void)ctx;
    closes++;
    last_close_code = code;
}

static void *t_server(void *arg)
{
    (void)arg;
    while (!tstop)
        ws_server_poll(&tserver, 20);
    return 0;
}

/* what the client receives */
static uint8_t got[WS_MAX_MSG];
static uint32_t got_len;
static int got_op, got_n, client_closed, client_close_code;

static void c_message(struct ws_conn *c, int opcode, const uint8_t *data, uint32_t len, void *ctx)
{
    (void)c; (void)ctx;
    memcpy(got, data, len);
    got_len = len;
    got_op = opcode;
    got_n++;
}

static void c_close(struct ws_conn *c, int code, const char *reason, void *ctx)
{
    (void)c; (void)reason; (void)ctx;
    client_closed++;
    client_close_code = code;
}

/* Poll the client until a message (or a close) has come, up to a second. */
static int await(struct ws_conn *c, const struct ws_handler *h)
{
    int before = got_n, closed = client_closed;
    for (int i = 0; i < 50 && got_n == before && client_closed == closed; i++)
        if (ws_client_poll(c, h, 20) < 0)
            break;
    return got_n != before;
}

static int selftest(void)
{
    struct ws_handler sh = { t_connect, on_message, t_close, 0 };
    struct ws_handler ch = { 0, c_message, c_close, 0 };
    static struct ws_conn c;
    static uint8_t big[WS_MAX_MSG + 1];
    pthread_t th;

    CHECK(ws_server_init(&tserver, "127.0.0.1", PORT + 1, &sh) == 0);
    pthread_create(&th, 0, t_server, 0);

    /* handshake, with a sub-protocol */
    CHECK(ws_connect(&c, "localhost", PORT + 1, "/room/1", 0, "nsk, other", 2000) == 0);
    CHECK(!strcmp(last_uri, "/room/1") && !strcmp(last_proto, "nsk, other"));

    /* text, ping-pong, a 125/126/65535-boundary-crossing binary message, the limit */
    CHECK(ws_send_text(&c, "hello") == 0 && await(&c, &ch) && got_op == WS_TEXT && got_len == 5 &&
          !memcmp(got, "hello", 5));
    CHECK(ws_send_text(&c, "ping") == 0 && await(&c, &ch) && got_len == 4 && !memcmp(got, "pong", 4));
    for (unsigned i = 0; i < sizeof(big); i++)
        big[i] = (uint8_t)(i * 13 + 5);
    static const uint32_t sizes[] = { 0, 125, 126, 1000, 4096, WS_MAX_MSG };
    for (unsigned k = 0; k < sizeof(sizes) / sizeof(sizes[0]); k++)
        CHECK(ws_send(&c, WS_BINARY, big, sizes[k]) == 0 && await(&c, &ch) && got_op == WS_BINARY &&
              got_len == sizes[k] && !memcmp(got, big, sizes[k]));

    /* too big: the server closes with 1009 as soon as it has the header, so
       the rest of the send may well fail with ECONNRESET */
    int closed_before = client_closed;
    errno = 0;
    CHECK(ws_send(&c, WS_BINARY, big, WS_MAX_MSG + 1) == 0 || errno == ECONNRESET || errno == EPIPE);
    for (int i = 0; i < 50 && client_closed == closed_before; i++)
        ws_client_poll(&c, &ch, 20);
    CHECK(client_closed == closed_before + 1 && client_close_code == 1009);

    /* a clean close from the client: the server sees code 1000 */
    int server_closes = closes;
    CHECK(ws_connect(&c, "127.0.0.1", PORT + 1, "/", 0, 0, 2000) == 0);
    ws_close(&c, 1000, "bye");
    for (int i = 0; i < 50 && c.fd >= 0; i++)
        ws_client_poll(&c, &ch, 20);
    usleep(100000);
    CHECK(c.fd < 0 && closes == server_closes + 1 && last_close_code == 1000);

    /* refused by on_connect, and a server that is not there */
    errno = 0;
    CHECK(ws_connect(&c, "127.0.0.1", PORT + 1, "/forbidden", 0, 0, 2000) == -1 && errno == EPROTO);
    errno = 0;
    CHECK(ws_connect(&c, "127.0.0.1", PORT + 2, "/", 0, 0, 2000) == -1 && errno == ECONNREFUSED);

    tstop = 1;
    pthread_join(th, 0);
    ws_server_shutdown(&tserver);
    printf("wsd: %d checks passed, %d failed\n", passed, failed);
    return failed;
}

int main(void)
{
    return __nsk_arg[0] == 1 ? selftest() : serve();
}
