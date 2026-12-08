/*
 * lwIP configuration for NSK's io-net.
 *
 * NO_SYS = 1: lwIP runs in one thread, the io-net main loop, and is driven
 * through its callback ("raw") API. Nothing else may call into it. That
 * needs no locking and no OS glue beyond a millisecond clock (sys_now).
 */
#pragma once

#define NO_SYS                      1
#define SYS_LIGHTWEIGHT_PROT        0
#define LWIP_NETCONN                0
#define LWIP_SOCKET                 0

#define LWIP_IPV4                   1
#define LWIP_IPV6                   0
#define LWIP_ARP                    1
#define LWIP_ETHERNET               1
#define LWIP_ICMP                   1
#define LWIP_UDP                    1
#define LWIP_TCP                    1
#define LWIP_DHCP                   1
#define LWIP_DNS                    1   /* getaddrinfo(); servers from DHCP */
#define DNS_LOCAL_HOSTLIST          1
#define DNS_LOCAL_HOSTLIST_INIT     { DNS_LOCAL_HOSTLIST_ELEM("localhost", IPADDR4_INIT_BYTES(127, 0, 0, 1)) }
#define LWIP_RAW                    0
#define LWIP_NETIF_STATUS_CALLBACK  1
#define LWIP_NETIF_HOSTNAME         1
#define LWIP_SINGLE_NETIF           0
/* 127.0.0.1, and packets to our own address: queued and delivered by
 * netif_poll_all() in the main loop */
#define LWIP_HAVE_LOOPIF            1
#define LWIP_NETIF_LOOPBACK         1
#define LWIP_LOOPBACK_MAX_PBUFS     0

/* memory: all static, inside the io-net process */
#define MEM_ALIGNMENT               8
#define MEM_SIZE                    (512 * 1024)
#define MEMP_NUM_PBUF               32
#define MEMP_NUM_UDP_PCB            12  /* DNS takes one */
#define MEMP_NUM_TCP_PCB            24
#define MEMP_NUM_TCP_PCB_LISTEN     8
#define MEMP_NUM_TCP_SEG            256
#define PBUF_POOL_SIZE              64
#define PBUF_POOL_BUFSIZE           1600

#define TCP_MSS                     1460
#define TCP_WND                     (8 * TCP_MSS)
/* what one connection may have on its way: with 8 segments a sender got
 * 1 MB/s, too little for camera frames */
#define TCP_SND_BUF                 (44 * TCP_MSS)
#define TCP_SND_QUEUELEN            176
#define TCP_LISTEN_BACKLOG          0

#define LWIP_STATS                  0
#define LWIP_CHKSUM_ALGORITHM       2
#define ETH_PAD_SIZE                0
#define LWIP_DHCP_DOES_ACD_CHECK    0
#define LWIP_ACD                    0
