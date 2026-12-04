# Sockets

Programs get BSD sockets from the network process, `io-net`, the way QNX programs get them from io-pkt or io-sock: by message. Tested on QEMU only.

```c
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

int fd = socket(AF_INET, SOCK_STREAM, 0);
struct sockaddr_in a = { sizeof(a), AF_INET, htons(80), { inet_addr("10.0.2.2") }, { 0 } };
if (connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0) {
    write(fd, "GET / HTTP/1.0\r\n\r\n", 18);
    long n = read(fd, buf, sizeof(buf));        /* 0: the peer closed */
}
close(fd);
```

## What works

| Call | Notes |
|---|---|
| `socket` | `AF_INET` with `SOCK_STREAM` (TCP) or `SOCK_DGRAM` (UDP) |
| `bind`, `listen`, `accept`, `connect` | `accept` and `connect` block. A refused connection gives `ECONNREFUSED`. |
| `send`, `recv`, `read`, `write` | Block: `recv` until there is data (0 when the peer closed), `send` until all of it is in the send buffer |
| `sendto`, `recvfrom` | UDP. A datagram longer than the buffer is cut. At most 1024 bytes sent, 2048 received. |
| `setsockopt` | `IPPROTO_TCP`, `TCP_NODELAY` only |
| `close` | Also done for you when the process ends |
| `htons`, `htonl`, `inet_addr`, `inet_ntoa` | |

Not there: `select`/`poll`, non-blocking mode, `shutdown`, `getsockname`/`getpeername`, other socket options, DNS (`getaddrinfo`), IPv6. Without `select`, a program that waits on two things uses two threads, as `user/telnetd.c` does.

Limits: 16 sockets in the whole system; one thread blocked in a receive and one in a send per socket.

## How it works

- A socket descriptor is a connection to io-net's channel, found under the name `/dev/socket`. That is why `read`, `write` and `close` work on it.
- Each call is one `_IO_SOCK` message (`include/sockmsg.h`); `user/lib/socket.c` builds them.
- io-net (`user/net/sock.c`) keeps one socket per client connection. A call that has to wait is not answered until lwIP's callback fires, so the caller stays REPLY-blocked: no polling anywhere.
- `accept()` opens a new connection first and sends the request on it; that connection becomes the new socket.
- When a process ends without closing, the kernel sends io-net a `_PULSE_CODE_DISCONNECT` pulse per connection and the socket is freed. `nettest` checks this by exiting with bound sockets and running a second time.
- The loopback interface (127.0.0.1) exists on every board, so programs can talk to each other without Ethernet.

## Test

`run /proc/boot/nettest` (also run twice at boot): 41 checks over loopback, including 100 kB through an 11 kB TCP window and a session with the remote shell in both of its modes.
