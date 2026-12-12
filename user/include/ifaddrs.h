/* getifaddrs(): the network interfaces io-net has (the ip command's list). */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <sys/socket.h>
#include <net/if.h>

struct ifaddrs {
    struct ifaddrs  *ifa_next;
    char            *ifa_name;
    unsigned int     ifa_flags;         /* IFF_* */
    struct sockaddr *ifa_addr, *ifa_netmask, *ifa_broadaddr;
    void            *ifa_data;
};

int  getifaddrs(struct ifaddrs **ifap);
void freeifaddrs(struct ifaddrs *ifa);
#ifdef __cplusplus
}
#endif
