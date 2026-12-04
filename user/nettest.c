/*
 * nettest: the socket calls, over the loopback interface, so it runs on
 * every board. TCP (also with read/write, and a transfer large enough
 * that send() has to wait for the receiver), UDP, a refused connection,
 * and the remote shell through telnetd in both of its modes.
 *
 * It exits with two sockets still open and bound, on purpose: init runs it
 * twice, and the second run can only bind the same ports if io-net cleaned
 * up after the first.
 */
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <nsk.h>
#include "neutrino.h"

static int passed, failed;
#define CHECK(c) do { if (c) passed++; else { failed++; \
    printf("nettest: FAILED line %d: %s (errno %d)\n", __LINE__, #c, errno); } } while (0)

#define TCP_PORT    7777
#define UDP_PORT    7778
#define BULK        (100 * 1024)

static struct sockaddr_in to(uint16_t port)
{
    struct sockaddr_in a = { sizeof(a), AF_INET, htons(port), { htonl(INADDR_LOOPBACK) }, { 0 } };
    return a;
}

static int recv_all(int fd, void *buf, size_t n)
{
    char *p = buf;
    while (n) {
        long r = recv(fd, p, n, 0);
        if (r <= 0)
            return -1;
        p += r; n -= (size_t)r;
    }
    return 0;
}

static struct sockaddr_in peer;
static long server_eof = -2;

/* Echo one short message, then take a length and that many bytes and
 * answer with their sum. */
static void *server(void *arg)
{
    int l = (int)(long)arg;
    socklen_t len = sizeof(peer);
    char buf[1024];
    uint32_t total, sum = 0;

    int fd = accept(l, (struct sockaddr *)&peer, &len);
    if (fd < 0)
        return 0;
    long n = read(fd, buf, sizeof(buf));
    write(fd, buf, (size_t)n);
    recv_all(fd, &total, sizeof(total));
    usleep(50000);                              /* let the sender run into a full window */
    while (total) {
        n = recv(fd, buf, total < sizeof(buf) ? total : sizeof(buf), 0);
        if (n <= 0)
            break;
        for (long i = 0; i < n; i++)
            sum += (uint8_t)buf[i];
        total -= (uint32_t)n;
    }
    send(fd, &sum, sizeof(sum), 0);
    server_eof = recv(fd, buf, sizeof(buf), 0);     /* 0 when the client closes */
    close(fd);
    return 0;
}

static void t_tcp(void)
{
    struct sockaddr_in any = { sizeof(any), AF_INET, htons(TCP_PORT), { INADDR_ANY }, { 0 } };
    struct sockaddr_in addr = to(TCP_PORT);
    static char bulk[BULK];
    char buf[64];
    uint32_t total = BULK, sum = 0, got = 0;
    pthread_t t;

    int l = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(l > 2);
    CHECK(bind(l, (struct sockaddr *)&any, sizeof(any)) == 0);  /* fails if a dead process still holds it */
    CHECK(listen(l, 2) == 0);
    pthread_create(&t, 0, server, (void *)(long)l);

    int c = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(recv(c, buf, 1, 0) == -1 && errno == ENOTCONN);
    CHECK(connect(c, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    CHECK(connect(c, (struct sockaddr *)&addr, sizeof(addr)) == -1 && errno == EISCONN);
    CHECK(write(c, "hello", 5) == 5);
    CHECK(read(c, buf, sizeof(buf)) == 5 && !memcmp(buf, "hello", 5));
    CHECK(peer.sin_family == AF_INET && peer.sin_addr.s_addr == htonl(INADDR_LOOPBACK) && peer.sin_port);

    for (unsigned i = 0; i < BULK; i++) {
        bulk[i] = (char)(i * 7 + (i >> 8));
        sum += (uint8_t)bulk[i];
    }
    CHECK(send(c, &total, sizeof(total), 0) == sizeof(total));
    CHECK(send(c, bulk, BULK, 0) == BULK);      /* far more than the 11 kB window */
    CHECK(recv_all(c, &got, sizeof(got)) == 0 && got == sum);
    CHECK(close(c) == 0);
    pthread_join(t, 0);
    CHECK(server_eof == 0);
    CHECK(recv(c, buf, 1, 0) == -1);            /* closed descriptor */

    c = socket(AF_INET, SOCK_STREAM, 0);
    addr = to(9);                               /* nobody listens there */
    CHECK(connect(c, (struct sockaddr *)&addr, sizeof(addr)) == -1 && errno == ECONNREFUSED);
    close(c);
    CHECK(socket(AF_INET, 99, 0) == -1 && errno == EINVAL);
    /* l stays open: see the top of the file */
}

static void t_udp(void)
{
    struct sockaddr_in any = { sizeof(any), AF_INET, htons(UDP_PORT), { INADDR_ANY }, { 0 } };
    struct sockaddr_in addr = to(UDP_PORT), from;
    socklen_t len = sizeof(from);
    char buf[64];

    int a = socket(AF_INET, SOCK_DGRAM, 0), b = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(a > 2 && b > 2);
    CHECK(bind(a, (struct sockaddr *)&any, sizeof(any)) == 0);
    CHECK(sendto(b, "ping", 4, 0, (struct sockaddr *)&addr, sizeof(addr)) == 4);
    CHECK(sendto(b, "second", 6, 0, (struct sockaddr *)&addr, sizeof(addr)) == 6);
    memset(&from, 0, sizeof(from));
    CHECK(recvfrom(a, buf, sizeof(buf), 0, (struct sockaddr *)&from, &len) == 4 && !memcmp(buf, "ping", 4));
    CHECK(from.sin_addr.s_addr == htonl(INADDR_LOOPBACK) && from.sin_port && len == sizeof(from));
    CHECK(sendto(a, "pong!", 5, 0, (struct sockaddr *)&from, len) == 5);    /* answer the sender */
    CHECK(recv(b, buf, sizeof(buf), 0) == 5 && !memcmp(buf, "pong!", 5));
    CHECK(recv(a, buf, 3, 0) == 3 && !memcmp(buf, "sec", 3));               /* datagrams keep their borders */
    close(b);
    CHECK(inet_addr("10.0.2.15") == htonl(0x0a00020f) && inet_addr("1.2.3") == INADDR_NONE);
    CHECK(!strcmp(inet_ntoa(from.sin_addr), "127.0.0.1"));
    /* a stays open and bound */
}

/* Read from the remote shell until `what` has arrived (or the peer closes). */
static char text[4096];
static int wait_for(int fd, const char *what)
{
    unsigned len = 0;
    text[0] = 0;
    while (len < sizeof(text) - 1) {
        long n = recv(fd, text + len, sizeof(text) - 1 - len, 0);
        if (n <= 0)
            return 0;
        for (long i = 0; i < n; i++)            /* so that strstr works on Telnet bytes too */
            if (!text[len + i])
                text[len + i] = ' ';
        len += (unsigned)n;
        text[len] = 0;
        if (strstr(text, what))
            return 1;
    }
    return 0;
}

static void t_remote_shell(void)
{
    static const char telnet_hello[] = { (char)255, (char)253, 3, (char)255, (char)251, 31 }; /* DO SGA, WILL NAWS */
    static const char will_echo[] = { (char)255, (char)251, 1, 0 };
    static const char dont_naws[] = { (char)255, (char)254, 31, 0 };
    struct sockaddr_in addr = to(23);
    char buf[8];
    int one = 1;

    /* as nc does it: whole lines, no echo from the server */
    int c = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(c, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        printf("nettest: no telnetd, skipping the remote shell\n");
        close(c);
        return;
    }
    CHECK(wait_for(c, "nsk# "));
    CHECK(send(c, "uptime\n", 7, 0) == 7);
    CHECK(wait_for(c, "nsk# ") && strstr(text, "up ") && !strstr(text, "uptime") && !strchr(text, '\r'));
    CHECK(send(c, "exit\n", 5, 0) == 5);
    CHECK(recv(c, buf, sizeof(buf), 0) == 0);   /* the shell exited: telnetd closed the connection */
    close(c);

    /* as a Telnet client: it negotiates, then the server echoes and edits */
    c = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(connect(c, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    CHECK(setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) == 0);
    CHECK(setsockopt(c, IPPROTO_TCP, 99, &one, sizeof(one)) == -1 && errno == EOPNOTSUPP);
    CHECK(wait_for(c, "nsk# "));
    CHECK(send(c, telnet_hello, sizeof(telnet_hello), 0) == sizeof(telnet_hello));
    CHECK(wait_for(c, dont_naws) && strstr(text, will_echo));
    CHECK(send(c, "upx\177time\r", 9, 0) == 9 && send(c, "", 1, 0) == 1);  /* CR NUL, as Telnet sends Enter */
    CHECK(wait_for(c, "nsk# ") && strstr(text, "upx\b \btime\r\n") && strstr(text, "\r\nup "));
    close(c);                                   /* hang up: that shell must go away too */
}

int main(void)
{
    int note = (int)__nsk_arg[1];
    MsgSendPulse(note, 10, 1, 0);
    uint64_t t0 = ClockTime();
    t_tcp();
    uint64_t t1 = ClockTime();
    t_udp();
    uint64_t t2 = ClockTime();
    t_remote_shell();
    uint64_t t3 = ClockTime();
    printf("nettest: %d checks passed, %d failed (tcp %d ms, udp %d ms, remote shell %d ms)\n", passed,
           failed, (int)((t1 - t0) / 1000000), (int)((t2 - t1) / 1000000), (int)((t3 - t2) / 1000000));
    MsgSendPulse(note, 10, failed ? 3 : 2, passed);
    return failed;
}
