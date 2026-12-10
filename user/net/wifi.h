/* Wi-Fi in io-net (wifi.c): the interface wl0 and the WPA control interface */
#pragma once
struct netif;

void wifi_init(int coid, int pulse_code);       /* starts the threads; they send the pulse to io-net's channel */
void wifi_service(void (*status)(struct netif *));  /* in io-net's thread: on the pulse, and on every tick */
struct netif *wifi_netif(void);                 /* once the chip runs; else 0 */

/* main.c: how an interface gets its address (fixed, or DHCP) */
struct sock_ifconfig;
void net_address(struct netif *netif);              /* call when the link comes up */
int  net_ifconfig(const struct sock_ifconfig *want);    /* 0 or -errno */
