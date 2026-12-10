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
#ifdef __USAGE
%C - socket tests over loopback: TCP, UDP, refused connections, telnetd

%C
#endif
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/select.h>
#include <sys/time.h>
#include <netdb.h>
#include <ifaddrs.h>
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

/* What a WebRTC stack (libpeer) needs beyond plain sockets: whole
 * Ethernet-sized datagrams, getsockname, select with timeouts, name lookups
 * and the interface list. All over loopback; no outside network. */
#define SEL_PORT    7779

static int late_fd;
static void *send_later(void *arg)
{
    struct sockaddr_in a = to(SEL_PORT + 1);
    (void)arg;
    usleep(20000);
    sendto(late_fd, "late", 4, 0, (struct sockaddr *)&a, sizeof(a));
    return 0;
}

static long ms_since(uint64_t t)
{
    return (long)((ClockTime() - t) / 1000000);
}

static void t_webrtc(void)
{
    struct sockaddr_in any = { sizeof(any), AF_INET, htons(SEL_PORT), { INADDR_ANY }, { 0 } };
    struct sockaddr_in me, addr = to(SEL_PORT);
    socklen_t len = sizeof(me);
    static char big[2100], got[2100];
    fd_set r;
    struct timeval tv;

    /* a full Ethernet datagram arrives whole; a bigger one is refused, not cut */
    int c = socket(AF_INET, SOCK_DGRAM, 0), d = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(c > 2 && d > 2 && bind(c, (struct sockaddr *)&any, sizeof(any)) == 0);
    for (unsigned i = 0; i < sizeof(big); i++)
        big[i] = (char)(i * 7 + 1);
    CHECK(sendto(d, big, 1472, 0, (struct sockaddr *)&addr, sizeof(addr)) == 1472);
    CHECK(recv(c, got, sizeof(got), 0) == 1472 && !memcmp(big, got, 1472));
    errno = 0;
    CHECK(sendto(d, big, 2049, 0, (struct sockaddr *)&addr, sizeof(addr)) == -1 && errno == EMSGSIZE);

    /* getsockname: the bound port, and the port a sender was given */
    CHECK(getsockname(c, (struct sockaddr *)&me, &len) == 0 && me.sin_port == htons(SEL_PORT));
    len = sizeof(me);
    CHECK(getsockname(d, (struct sockaddr *)&me, &len) == 0 && me.sin_port != 0);

    /* select: times out when nothing comes, reports only the socket with data */
    FD_ZERO(&r); FD_SET(c, &r); FD_SET(d, &r);
    tv.tv_sec = 0; tv.tv_usec = 30000;
    uint64_t t = ClockTime();
    CHECK(select(64, &r, 0, 0, &tv) == 0 && !FD_ISSET(c, &r) && !FD_ISSET(d, &r));
    long waited = ms_since(t);
    CHECK(waited >= 25 && waited < 500);
    CHECK(sendto(d, "sel", 3, 0, (struct sockaddr *)&addr, sizeof(addr)) == 3);
    FD_ZERO(&r); FD_SET(c, &r); FD_SET(d, &r);
    tv.tv_sec = 1; tv.tv_usec = 0;
    CHECK(select(64, &r, 0, 0, &tv) == 1 && FD_ISSET(c, &r) && !FD_ISSET(d, &r));
    CHECK(recv(c, got, sizeof(got), 0) == 3);
    FD_ZERO(&r); FD_SET(c, &r);
    tv.tv_sec = 0; tv.tv_usec = 0;                  /* a poll */
    CHECK(select(64, &r, 0, 0, &tv) == 0);

    /* select without a timeout wakes when another thread sends */
    struct sockaddr_in any2 = any;
    any2.sin_port = htons(SEL_PORT + 1);
    int e = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(bind(e, (struct sockaddr *)&any2, sizeof(any2)) == 0);
    late_fd = d;
    pthread_t th;
    pthread_create(&th, 0, send_later, 0);
    FD_ZERO(&r); FD_SET(e, &r);
    t = ClockTime();
    CHECK(select(64, &r, 0, 0, 0) == 1 && FD_ISSET(e, &r) && ms_since(t) >= 15);
    pthread_join(th, 0);
    CHECK(recv(e, got, sizeof(got), 0) == 4 && !memcmp(got, "late", 4));

    /* a listening socket is readable when a connection waits; a non-socket is refused */
    /* (port 0: any free port, read back with getsockname; a fixed one would
     * still be held by the first run's closed connection, TIME_WAIT) */
    struct sockaddr_in tany = { sizeof(tany), AF_INET, 0, { INADDR_ANY }, { 0 } };
    struct sockaddr_in taddr = to(0);
    int l = socket(AF_INET, SOCK_STREAM, 0), k = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(bind(l, (struct sockaddr *)&tany, sizeof(tany)) == 0 && listen(l, 2) == 0);
    len = sizeof(me);
    CHECK(getsockname(l, (struct sockaddr *)&me, &len) == 0 && me.sin_port != 0);
    taddr.sin_port = me.sin_port;
    CHECK(connect(k, (struct sockaddr *)&taddr, sizeof(taddr)) == 0);
    FD_ZERO(&r); FD_SET(l, &r);
    tv.tv_sec = 1; tv.tv_usec = 0;
    CHECK(select(64, &r, 0, 0, &tv) == 1 && FD_ISSET(l, &r));
    int acc = accept(l, 0, 0);
    CHECK(acc > 2);
    FD_ZERO(&r); FD_SET(63, &r);
    tv.tv_sec = 0; tv.tv_usec = 0;
    errno = 0;
    CHECK(select(64, &r, 0, 0, &tv) == -1 && errno == EBADF);
    close(acc); close(k); close(l); close(e); close(d); close(c);

    /* names: numbers, and localhost (lwIP's local host list: no DNS traffic) */
    struct addrinfo hints = { 0 }, *res = 0;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    CHECK(getaddrinfo("127.0.0.1", "3478", &hints, &res) == 0 && res && !res->ai_next);
    if (res) {
        struct sockaddr_in *sin = (struct sockaddr_in *)res->ai_addr;
        CHECK(sin->sin_addr.s_addr == htonl(INADDR_LOOPBACK) && sin->sin_port == htons(3478));
        freeaddrinfo(res);
    }
    res = 0;
    CHECK(getaddrinfo("localhost", 0, &hints, &res) == 0 && res &&
          ((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    freeaddrinfo(res);
    res = 0;
    CHECK(getaddrinfo("127.0.0.1", 0, 0, &res) == 0 && res && res->ai_next && !res->ai_next->ai_next);
    freeaddrinfo(res);
    CHECK(getaddrinfo("127.0.0.1", "http", 0, &res) == EAI_SERVICE);
    hints.ai_flags = AI_NUMERICHOST;
    CHECK(getaddrinfo("localhost", 0, &hints, &res) == EAI_NONAME);

    /* the interface list has the loopback interface */
    struct ifaddrs *ifs = 0, *lo = 0;
    CHECK(getifaddrs(&ifs) == 0 && ifs);
    for (struct ifaddrs *i = ifs; i; i = i->ifa_next)
        if (i->ifa_flags & IFF_LOOPBACK)
            lo = i;
    CHECK(lo && !strcmp(lo->ifa_name, "lo0") && (lo->ifa_flags & IFF_UP) &&
          ((struct sockaddr_in *)lo->ifa_addr)->sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    freeifaddrs(ifs);

    /* inet_pton/ntop and gettimeofday */
    struct in_addr a4;
    char text4[INET_ADDRSTRLEN];
    CHECK(inet_pton(AF_INET, "192.168.77.100", &a4) == 1 && a4.s_addr == htonl(0xc0a84d64));
    CHECK(inet_pton(AF_INET, "192.168.77", &a4) == 0);
    CHECK(inet_ntop(AF_INET, &a4, text4, sizeof(text4)) && !strcmp(text4, "192.168.77.100"));
    CHECK(inet_ntop(AF_INET, &a4, text4, 8) == 0);
    struct timeval t1, t2;
    gettimeofday(&t1, 0);
    usleep(2000);
    gettimeofday(&t2, 0);
    long us = (long)(t2.tv_sec - t1.tv_sec) * 1000000 + (t2.tv_usec - t1.tv_usec);
    if (us < 1500 || us >= 1000000)
        printf("nettest: gettimeofday: %ld.%06ld then %ld.%06ld, %ld us\n", (long)t1.tv_sec,
               (long)t1.tv_usec, (long)t2.tv_sec, (long)t2.tv_usec, us);
    CHECK(us >= 1500 && us < 1000000);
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
    t_webrtc();
    uint64_t t2 = ClockTime();
    t_remote_shell();
    uint64_t t3 = ClockTime();
    printf("nettest: %d checks passed, %d failed (tcp %d ms, udp %d ms, remote shell %d ms)\n", passed,
           failed, (int)((t1 - t0) / 1000000), (int)((t2 - t1) / 1000000), (int)((t3 - t2) / 1000000));
    MsgSendPulse(note, 10, failed ? 3 : 2, passed);
    return failed;
}
