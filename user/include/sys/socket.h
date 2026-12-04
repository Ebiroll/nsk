/* BSD sockets, the blocking subset: no select/poll, no non-blocking mode,
 * and TCP_NODELAY as the only socket option. A socket descriptor is a connection to io-net, so
 * read(), write() and close() work on TCP sockets too. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define AF_INET         2
#define SOCK_STREAM     1
#define SOCK_DGRAM      2

typedef unsigned socklen_t;
struct sockaddr { uint8_t sa_len; uint8_t sa_family; char sa_data[14]; };

int  socket(int domain, int type, int protocol);
int  setsockopt(int fd, int level, int name, const void *value, socklen_t len);
int  bind(int fd, const struct sockaddr *addr, socklen_t len);
int  listen(int fd, int backlog);
int  accept(int fd, struct sockaddr *addr, socklen_t *len);
int  connect(int fd, const struct sockaddr *addr, socklen_t len);
long send(int fd, const void *buf, size_t n, int flags);
long recv(int fd, void *buf, size_t n, int flags);
long sendto(int fd, const void *buf, size_t n, int flags, const struct sockaddr *to, socklen_t len);
long recvfrom(int fd, void *buf, size_t n, int flags, struct sockaddr *from, socklen_t *len);
