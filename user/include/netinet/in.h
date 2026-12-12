#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <stdint.h>
#include <sys/socket.h>

typedef uint32_t in_addr_t;
typedef uint16_t in_port_t;
struct in_addr { in_addr_t s_addr; };
struct sockaddr_in {                    /* layout as in QNX and BSD */
    uint8_t         sin_len;
    uint8_t         sin_family;
    in_port_t       sin_port;
    struct in_addr  sin_addr;
    char            sin_zero[8];
};

/* IPv6: the types, so that portable code compiles. io-net has no IPv6:
   socket(AF_INET6, ...) fails with EAFNOSUPPORT. */
struct in6_addr { uint8_t s6_addr[16]; };
struct sockaddr_in6 {                   /* layout as in QNX and BSD */
    uint8_t         sin6_len;
    uint8_t         sin6_family;
    in_port_t       sin6_port;
    uint32_t        sin6_flowinfo;
    struct in6_addr sin6_addr;
    uint32_t        sin6_scope_id;
};
extern const struct in6_addr in6addr_any;
#define INET6_ADDRSTRLEN 46

/* Multicast: the names only; io-net does not join groups, and setsockopt()
   refuses these with EOPNOTSUPP. */
struct ip_mreq {
    struct in_addr  imr_multiaddr;
    struct in_addr  imr_interface;
};
#define IP_MULTICAST_IF   9
#define IP_ADD_MEMBERSHIP 12

#define IPPROTO_IP      0
#define IPPROTO_TCP     6
#define IPPROTO_UDP     17
#define IPPROTO_IPV6    41
#define INET_ADDRSTRLEN 16
#define TCP_NODELAY     1               /* really <netinet/tcp.h> */

#define INADDR_ANY      ((in_addr_t)0x00000000)
#define INADDR_LOOPBACK ((in_addr_t)0x7f000001)

static inline uint16_t htons(uint16_t v) { return (uint16_t)(v << 8 | v >> 8); }
static inline uint16_t ntohs(uint16_t v) { return htons(v); }
static inline uint32_t htonl(uint32_t v) { return __builtin_bswap32(v); }
static inline uint32_t ntohl(uint32_t v) { return __builtin_bswap32(v); }
#ifdef __cplusplus
}
#endif
