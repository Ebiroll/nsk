/*
 * get: fetches a web page, to show programs using the network. Join a
 * network first, with the wifi command.
 *     run get example.com/index.html
 *     run get 192.168.1.10:8000/
 * No https.
 */
#include <errno.h>
#include <netdb.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "neutrino.h"

static char line[256], data[1460];

int main(void)
{
    nsk_cmdline(line, sizeof(line));
    char *host = strchr(line, ' '), *path = "", *port = "80";
    while (host && *host == ' ')
        host++;
    if (!host || !*host) {
        printf("run get <host>[:<port>][/<path>]\n");
        return 2;
    }
    if (!strncmp(host, "http://", 7))
        host += 7;
    if (strchr(host, '/')) {
        path = strchr(host, '/');
        *path++ = 0;
    }
    if (strchr(host, ':')) {
        port = strchr(host, ':');
        *port++ = 0;
    }

    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *to;
    int err = getaddrinfo(host, port, &hints, &to);
    if (err) {
        printf("get: %s: %s\n", host, gai_strerror(err));
        return 1;
    }
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0 || connect(s, to->ai_addr, to->ai_addrlen)) {
        printf("get: %s port %s: %s\n", host, port, strerror(errno));
        return 1;
    }
    int n = snprintf(data, sizeof(data), "GET /%s HTTP/1.0\r\nHost: %s\r\n\r\n", path, host);
    if (send(s, data, n, 0) != n) {
        printf("get: cannot send: %s\n", strerror(errno));
        return 1;
    }
    uint64_t start = ClockTime();
    unsigned total = 0, sum = 0;
    while ((n = recv(s, data, sizeof(data), 0)) > 0) {
        for (int i = 0; i < n; i++)
            sum += (unsigned char)data[i];
        if (total < 4096)                           /* the beginning is enough to look at */
            fwrite(data, 1, n, stdout);
        total += n;
    }
    printf("\nget: %u bytes in %u ms, sum %u\n", total, (unsigned)((ClockTime() - start) / 1000000), sum);
    close(s);
    return n ? 1 : 0;
}
