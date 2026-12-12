/* select() on sockets, for reading: io-net answers when one of them has
 * data, a connection to accept, an error or end of file, or the time is up.
 * Write and exception sets are not watched: a socket is always reported
 * writable (send() blocks instead), and never exceptional.
 * One descriptor that is not a socket can be waited for alone, if its
 * server answers _IO_NOTIFY (devc-serusb does): a serial port with a time
 * limit. Sockets and such a device in one call: not possible. */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <stdint.h>
#include <string.h>
#include <sys/time.h>

#define FD_SETSIZE      128             /* a descriptor is a connection id: at most 64 */
typedef struct { uint64_t bits[FD_SETSIZE / 64]; } fd_set;

#define FD_ZERO(s)      memset((s), 0, sizeof(fd_set))
#define FD_SET(fd, s)   ((s)->bits[(unsigned)(fd) / 64] |= 1ULL << ((unsigned)(fd) % 64))
#define FD_CLR(fd, s)   ((s)->bits[(unsigned)(fd) / 64] &= ~(1ULL << ((unsigned)(fd) % 64)))
#define FD_ISSET(fd, s) (((s)->bits[(unsigned)(fd) / 64] >> ((unsigned)(fd) % 64)) & 1)

int select(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds, struct timeval *timeout);
#ifdef __cplusplus
}
#endif
