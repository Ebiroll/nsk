/*
 * relay: joins two TCP endpoints and copies bytes both ways, in the manner
 * of socat. Each endpoint is either a port to listen on or an address to
 * connect to. When a connection ends the pair is set up again, forever.
 *
 * From the shell (which packs the endpoints into the two arguments):
 *     relay L:8022 192.168.1.10:22      a port forward: whoever connects to
 *                                       port 8022 here reaches that machine
 *     relay 10.0.0.5:7000 127.0.0.1:22  connect out to both and join them
 *
 * With no arguments it is the board's end of a REVERSE TUNNEL, which makes
 * its SSH server reachable from anywhere. /sd/tunnel.conf holds one line:
 *     <address of the relay machine>:<port> <token>
 * The board connects OUT to tools/tunnel-server.py on that machine, so no
 * port has to be opened in the router in front of the board. When somebody
 * connects to the server's public port, the server says GO and this program
 * joins that connection to 127.0.0.1:22. While it waits, the server sends
 * PING lines, which keep the router's connection entry alive; when they
 * stop, the board connects again. SSH's own encryption and host key check
 * run end to end through the tunnel: the relay machine sees only
 * ciphertext. The tunnel is refused unless the board has a file of
 * authorized SSH keys, since it puts the SSH server on the Internet.
 *
 * Addresses are numbers: there is no name resolver yet.
 */
#ifdef __USAGE
%C - join two TCP ends and copy both ways, like socat

The shell's relay command packs the ends:
  relay L:8022 192.168.1.10:22      listen on 8022, connect each caller there
  relay 10.0.0.5:7000 127.0.0.1:22  connect out to both and join them
  start tunnel                      SSH from anywhere through /sd/tunnel.conf
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <nsk.h>

#define CONF        "/sd/tunnel.conf"
#define EP_LISTEN   (1L << 48)          /* in a packed endpoint: listen on the port */
#define SILENCE_S   150                 /* tunnel: no PING for this long = connect again */

struct ep { int listen, lsock; uint32_t ip; uint16_t port; };

static struct ep unpack(long a)
{
    struct ep e = { (a & EP_LISTEN) != 0, -1, htonl((uint32_t)(a >> 16)), (uint16_t)a };
    return e;
}

static const char *ep_name(const struct ep *e, char *buf, size_t n)
{
    struct in_addr in = { e->ip };
    if (e->listen)
        snprintf(buf, n, "port %u", e->port);
    else
        snprintf(buf, n, "%s:%u", inet_ntoa(in), e->port);
    return buf;
}

/* A connected socket for the endpoint, or -1. */
static int establish(struct ep *e)
{
    struct sockaddr_in a = { sizeof(a), AF_INET, htons(e->port), { e->ip }, { 0 } };
    int one = 1;
    if (e->listen) {
        if (e->lsock < 0) {
            a.sin_addr.s_addr = INADDR_ANY;
            e->lsock = socket(AF_INET, SOCK_STREAM, 0);
            if (e->lsock < 0 || bind(e->lsock, (struct sockaddr *)&a, sizeof(a)) < 0 ||
                listen(e->lsock, 1) < 0) {
                printf("relay: cannot listen on port %u (error %d)\n", e->port, errno);
                exit(1);
            }
        }
        int c = accept(e->lsock, 0, 0);
        if (c >= 0)
            setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        return c;
    }
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0)
        return -1;
    if (connect(s, (struct sockaddr *)&a, sizeof(a)) < 0) {
        close(s);
        return -1;
    }
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    return s;
}

static int send_all(int s, const char *p, long n)
{
    while (n > 0) {
        long w = send(s, p, (size_t)n, 0);
        if (w <= 0)
            return -1;
        p += w;
        n -= w;
    }
    return 0;
}

struct pump { int from, to; unsigned long bytes; };

static void *pump(void *arg)
{
    struct pump *p = arg;
    static __thread char buf[2048];
    long n;
    while ((n = recv(p->from, buf, sizeof(buf), 0)) > 0 && !send_all(p->to, buf, n))
        p->bytes += (unsigned long)n;
    close(p->from);                     /* ends the other direction's recv() too */
    close(p->to);
    return 0;
}

/* Copy both ways until either side closes. */
static void join(int a, int b)
{
    struct pump ab = { a, b, 0 }, ba = { b, a, 0 };
    pthread_t t;
    pthread_create(&t, 0, pump, &ba);
    pump(&ab);
    pthread_join(t, 0);
    printf("relay: connection closed (%lu bytes one way, %lu the other)\n", ab.bytes, ba.bytes);
}

/* ---- the reverse tunnel ------------------------------------------------------ */

static volatile uint64_t last_heard;
static volatile int watched = -1;

/* Closes the tunnel's socket when the server has been silent too long, so
 * that the main thread's recv() returns and it connects again. */
static void *watchdog(void *arg)
{
    (void)arg;
    for (;;) {
        sleep(10);
        if (watched >= 0 && ClockTime() - last_heard > (uint64_t)SILENCE_S * 1000000000UL) {
            int s = watched;
            watched = -1;
            close(s);
        }
    }
    return 0;
}

static int have_keys(void)
{
    static const char *const files[] = { "/sd/authorized_keys", "/sd/authorized_keys.txt",
                                         "/sd/ssh/authorized_keys" };
    for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        int fd = open(files[i], O_RDONLY);
        if (fd >= 0) {
            close(fd);
            return 1;
        }
    }
    return 0;
}

/* One line from the server, without its newline. -1: the connection is gone. */
static int get_line(int s, char *line, size_t max)
{
    size_t n = 0;
    char c;
    for (;;) {
        if (recv(s, &c, 1, 0) != 1)
            return -1;
        last_heard = ClockTime();
        if (c == '\n')
            break;
        if (n + 1 < max && c != '\r')
            line[n++] = c;
    }
    line[n] = 0;
    return (int)n;
}

static int tunnel(void)
{
    char conf[160], line[64], hello[128], *token, *colon;
    struct ep server = { 0, -1, 0, 0 }, local = { 0, -1, htonl(INADDR_LOOPBACK), 22 };
    pthread_t t;
    int fd = -1, announced = 0;

    for (int i = 0; i < 50 && fd < 0; i++) {    /* at boot the card server may still be starting */
        fd = open(CONF, O_RDONLY);
        if (fd < 0) {
            int sd = open("/sd", O_RDONLY), board = open("/dev/board", O_RDONLY);
            if (sd >= 0) close(sd);
            if (board >= 0) close(board);
            if (sd >= 0 || board < 0)
                return 0;               /* the card is there without the file, or there is
                                           no card: no tunnel wanted, nothing to say */
            usleep(100000);
        }
    }
    if (fd < 0)
        return 0;
    long n = read(fd, conf, sizeof(conf) - 1);
    close(fd);
    conf[n > 0 ? n : 0] = 0;
    conf[strcspn(conf, "\r\n")] = 0;
    token = strchr(conf, ' ');
    if (token)
        *token++ = 0;
    colon = strchr(conf, ':');
    if (!colon || !token || !*token) {
        printf("relay: " CONF " should be one line: <address>:<port> <token>\n");
        return 1;
    }
    *colon = 0;
    server.ip = inet_addr(conf);
    server.port = (uint16_t)atoi(colon + 1);
    if (!have_keys()) {
        printf("relay: no tunnel: the board has no authorized SSH keys (/sd/authorized_keys),\n"
               "       and a tunnel would let anyone on the Internet log in\n");
        return 1;
    }
    snprintf(hello, sizeof(hello), "NSK-TUNNEL %s\n", token);
    pthread_create(&t, 0, watchdog, 0);

    for (;;) {
        int s = establish(&server);
        if (s < 0) {
            if (!announced)
                printf("relay: tunnel server %s:%u does not answer yet; trying every 15 s\n",
                       conf, server.port);
            announced = 1;
            sleep(15);
            continue;
        }
        last_heard = ClockTime();
        watched = s;
        if (send_all(s, hello, (long)strlen(hello)) || get_line(s, line, sizeof(line)) < 0 ||
            strcmp(line, "OK")) {
            printf("relay: tunnel server refused us (wrong token?); again in 60 s\n");
            watched = -1;
            close(s);
            sleep(60);
            continue;
        }
        if (announced != 2)
            printf("relay: tunnel up: SSH on this board is reachable through %s\n", conf);
        announced = 2;
        int go = 0;
        while (get_line(s, line, sizeof(line)) >= 0)    /* PING ... PING ... GO */
            if (!strcmp(line, "GO")) {
                go = 1;
                break;
            }
        watched = -1;
        if (!go) {                      /* the server went away, or fell silent */
            close(s);
            sleep(2);
            continue;
        }
        int l = establish(&local);
        if (l < 0) {
            close(s);
            continue;
        }
        printf("relay: a connection through the tunnel\n");
        join(s, l);
    }
}

int main(void)
{
    char na[32], nb[32];
    pthread_setname_np(0, "relay");
    if (!__nsk_arg[0])
        return tunnel();

    struct ep a = unpack(__nsk_arg[0]), b = unpack(__nsk_arg[1]);
    printf("relay: %s <-> %s\n", ep_name(&a, na, sizeof(na)), ep_name(&b, nb, sizeof(nb)));
    for (int failures = 0;;) {
        int sa = establish(&a);
        int sb = sa >= 0 ? establish(&b) : -1;
        if (sa < 0 || sb < 0) {
            if (sa >= 0)
                close(sa);
            if (failures++ == 0)
                printf("relay: cannot reach %s; trying every 5 s\n", sa < 0 ? na : nb);
            sleep(5);
            continue;
        }
        failures = 0;
        join(sa, sb);
    }
}
