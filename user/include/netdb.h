/* Name lookups: getaddrinfo() asks io-net, which asks the DNS servers DHCP
 * gave it (lwIP's resolver). IPv4 only; the service must be a port number. */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <sys/socket.h>
#include <netinet/in.h>

struct addrinfo {
    int              ai_flags, ai_family, ai_socktype, ai_protocol;
    socklen_t        ai_addrlen;
    struct sockaddr *ai_addr;
    char            *ai_canonname;
    struct addrinfo *ai_next;
};

#define AI_PASSIVE      0x01
#define AI_CANONNAME    0x02
#define AI_NUMERICHOST  0x04
#define AI_NUMERICSERV  0x08

#define EAI_AGAIN       (-3)
#define EAI_FAIL        (-4)
#define EAI_FAMILY      (-6)
#define EAI_MEMORY      (-10)
#define EAI_NONAME      (-2)
#define EAI_SERVICE     (-8)
#define EAI_SOCKTYPE    (-7)
#define EAI_SYSTEM      (-11)

int  getaddrinfo(const char *node, const char *service, const struct addrinfo *hints,
                 struct addrinfo **res);
void freeaddrinfo(struct addrinfo *res);
const char *gai_strerror(int err);
#ifdef __cplusplus
}
#endif
