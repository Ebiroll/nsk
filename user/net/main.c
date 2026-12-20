/*
 * io-net: the network process. It holds the Ethernet driver and the lwIP
 * TCP/IP stack in one address space (as QNX's io-pkt and io-sock hold the
 * stack and the devn-* drivers) and gives other programs sockets, through
 * the name /dev/socket (sock.c). The remote shell is such a program:
 * telnetd.
 *
 * Everything runs in one loop around MsgReceive:
 *     pulse from the Ethernet interrupt -> received frames into lwIP
 *     pulse from the tick thread, 100 Hz -> lwIP's timers (ARP, DHCP, TCP)
 *     socket calls from programs        -> sock.c
 * lwIP is used with NO_SYS = 1, so only this thread ever calls it.
 *
 * Started by init as: io-net <register base> <irq>, with I/O privilege on
 * boards with Ethernet. With base 0 there is only the loopback interface
 * (127.0.0.1), which is enough for programs on the board to talk to each
 * other. The Ethernet address comes from DHCP (QEMU's user network hands
 * out 10.0.2.15).
 */
#ifdef __USAGE
%C - the network process: the Ethernet driver and lwIP (started by init)

runio %C <register base> <irq | driver << 16>
Base 0: loopback only. The address comes from DHCP.
On the ESP32-S31 Wi-Fi only. On the Raspberry Pi 5 also Wi-Fi, with firmware in /sd/firmware and networks
in /sd/wpa_supplicant.conf: see the shell's wifi command.
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <pthread.h>
#include <nsk.h>
#include "neutrino.h"
#include "iomsg.h"
#include "sockmsg.h"
#include "sock.h"
#include "genet.h"
#include "gem.h"
#include "rtl8125.h"
#include "wifi.h"

#include "lwip/init.h"
#include "lwip/netif.h"
#include "lwip/dhcp.h"
#include "lwip/dns.h"
#include "lwip/etharp.h"
#include "lwip/timeouts.h"
#include "lwip/pbuf.h"
#include "netif/ethernet.h"

#define PULSE_IRQ       1
#define PULSE_POLL      3           /* from the ticker, between ticks, when there is no interrupt */
#define PULSE_TICK      2
#define PULSE_WIFI      4           /* from wifi.c: frames or a change of state wait */

static int chid, coid;
static struct netif nif;
static int wired;                   /* nif is in use */

/* ---- what lwIP needs from the platform -------------------------------------- */

u32_t sys_now(void)
{
    return (u32_t)(ClockTime() / 1000000ULL);
}

unsigned nsk_rand(void)
{
#ifdef WL_ESP
    uint32_t esp_random(void);
    return esp_random();            /* the chip has a generator, fed by the radio's noise */
#endif
    static uint64_t state;
    if (!state)
        state = ClockTime() | 1;
    state = state * 6364136223846793005ULL + 1442695040888963407ULL;
    return (unsigned)(state >> 33);
}

/* ---- the Ethernet interface --------------------------------------------------- */

/* The MAC drivers. Which one is used comes with the start arguments: the
 * second is <driver number> << 16 | <interrupt>. */
static const struct driver {
    const char *name;
    int      (*init)(uint64_t base, uint8_t mac[6]);
    int      (*link)(int *speed);
    int      (*send)(const void *frame, size_t len);
    size_t   (*recv)(void *buf);
    uint32_t (*irq_ack)(void);
    int      (*irq_setup)(void);    /* for a driver that finds its interrupt itself; else NULL */
    unsigned   irq_flags;
    void     (*tick)(void);     /* once a second, or NULL */
} drivers[4] = {
#ifndef WL_ESP                      /* the ESP32-S31 has Wi-Fi only */
    { "GENET", genet_init, genet_link, genet_send, genet_recv, genet_irq_ack, 0, 0, 0 },   /* Pi 4 */
    { "GEM (in RP1)", gem_init, gem_link, gem_send, gem_recv, gem_irq_ack, gem_irq_setup,
      NSK_INTR_FLAGS_EDGE, 0 },                                                            /* Pi 5 */
    { "RTL8125 (PCIe)", rtl8125_init, rtl8125_link, rtl8125_send, rtl8125_recv, rtl8125_irq_ack,
      0, 0, rtl8125_tick },                                                                           /* ROCK 5B */
#endif
}, *drv = &drivers[0];

static err_t link_output(struct netif *netif, struct pbuf *p)
{
    static uint8_t frame[GENET_MTU_FRAME];
    (void)netif;
    if (p->tot_len > sizeof(frame))
        return ERR_BUF;
    pbuf_copy_partial(p, frame, p->tot_len, 0);
    return drv->send(frame, p->tot_len) ? ERR_BUF : ERR_OK;    /* a full ring drops; TCP resends */
}

static err_t netif_setup(struct netif *netif)
{
    netif->name[0] = 'e';
    netif->name[1] = 'n';
    netif->hostname = "nsk";
    netif->mtu = 1500;
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET;
    netif->hwaddr_len = 6;
    netif->output = etharp_output;
    netif->linkoutput = link_output;
    return ERR_OK;
}

static void receive_frames(void)
{
    static uint8_t frame[GENET_MTU_FRAME];
    size_t len;
    while ((len = drv->recv(frame)) != 0) {
        struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)len, PBUF_POOL);
        if (!p) {                                       /* out of buffers: drop */
            static unsigned dropped, said;
            dropped++;
            if (ClockTime() / 1000000000ULL != said) {
                said = (unsigned)(ClockTime() / 1000000000ULL);
                printf("io-net: out of packet buffers, %u frames dropped so far\n", dropped);
            }
            continue;
        }
        pbuf_take(p, frame, (u16_t)len);
        if (nif.input(p, &nif) != ERR_OK)
            pbuf_free(p);
    }
}

/* How each interface gets its address: by DHCP unless SOCK_OP_IFCONFIG (the
 * shell's ip command) has given it a fixed one. Kept by the two letters of
 * the interface's name, so that it can be said before the interface exists
 * (Wi-Fi comes late) and holds each time the link comes up. */
static struct sock_ifconfig ifconf[2] = { { "en", 0, 0, 0, 0 }, { "wl", 0, 0, 0, 0 } };

static struct sock_ifconfig *ifconf_of(const char *name)
{
    for (unsigned i = 0; i < 2; i++)
        if (ifconf[i].name[0] == name[0] && ifconf[i].name[1] == name[1])
            return &ifconf[i];
    return 0;
}

/* The link is up, or the configuration changed: the fixed address, or ask DHCP */
void net_address(struct netif *netif)
{
    struct sock_ifconfig *c = ifconf_of(netif->name);

    if (c && c->fixed) {
        ip4_addr_t a, k, g;
        ip4_addr_set_u32(&a, c->addr);
        ip4_addr_set_u32(&k, c->mask);
        ip4_addr_set_u32(&g, c->gw);
        dhcp_release_and_stop(netif);
        netif_set_addr(netif, &a, &k, &g);
    } else if (netif_is_link_up(netif)) {
        if (!dhcp_supplied_address(netif))
            netif_set_addr(netif, 0, 0, 0);     /* a fixed address that is no longer wanted */
        dhcp_start(netif);
    }
}

int net_ifconfig(const struct sock_ifconfig *want)
{
    struct sock_ifconfig *c = ifconf_of(want->name);
    struct netif *n;

    if (!strncmp(want->name, "dns", 3)) {
        ip_addr_t a;
        ip4_addr_set_u32(ip_2_ip4(&a), want->addr);
        dns_setserver(0, &a);
        return 0;
    }
    if (!c)
        return -ENODEV;
    if (want->fixed && (!want->addr || !want->mask))
        return -EINVAL;
    c->fixed = want->fixed;
    c->addr = want->addr;
    c->mask = want->mask;
    c->gw = want->gw;
    NETIF_FOREACH(n)
        if (n->name[0] == c->name[0] && n->name[1] == c->name[1])
            net_address(n);
    return 0;
}

/* Packets for elsewhere than a connected network leave through the default
 * interface: Ethernet if it has a router, else Wi-Fi if that has one. */
static void choose_default(void)
{
    struct netif *wl = wifi_netif(), *best = &nif;

    if (wl && netif_is_link_up(wl) && !ip4_addr_isany_val(*netif_ip4_gw(wl)) &&
        !(netif_is_link_up(&nif) && !ip4_addr_isany_val(*netif_ip4_gw(&nif))))
        best = wl;
    if (!wired)
        best = wl;
    if (best && netif_default != best)
        netif_set_default(best);
}

static void status_changed(struct netif *netif)
{
    if (netif_is_up(netif) && !ip4_addr_isany_val(*netif_ip4_addr(netif)))
        printf("io-net: %s address %s\n", netif == &nif ? "Ethernet" : "Wi-Fi", ip4addr_ntoa(netif_ip4_addr(netif)));
    choose_default();
}

/* ---- main loop -------------------------------------------------------------------- */

static volatile int polled;                 /* the MAC has no interrupt: the ticker asks for polls */

static void *ticker(void *arg)
{
    (void)arg;
    for (unsigned n = 0;; n++) {
        if (!polled) {
            usleep(10000);
            MsgSendPulse(coid, 10, PULSE_TICK, 0);
        } else {                                /* no interrupt: look for frames every ms */
            usleep(1000);
            MsgSendPulse(coid, 10, n % 10 ? PULSE_POLL : PULSE_TICK, 0);
        }
    }
    return 0;
}

int main(void)
{
    uint64_t base = (uint64_t)__nsk_arg[0];
    int irq = (int)(__nsk_arg[1] & 0xffff), id = -1;    /* 0: no interrupt, the tick polls */
    drv = &drivers[(__nsk_arg[1] >> 16) & 3];
    uint8_t mac[6];
    struct sigevent ev;
    pthread_t t;

    pthread_setname_np(0, "io-net");
    chid = ChannelCreate(0);
    coid = ConnectAttach(0, 0, chid, 0, 0);
    if (chid < 0 || coid < 0)
        return 2;

    lwip_init();                                /* brings up the loopback interface, 127.0.0.1 */
    if (base && drv->init(base, mac) == 0) {
        if (!irq && drv->irq_setup)
            irq = drv->irq_setup();
        printf("io-net: %s at %lx, ", drv->name, (unsigned long)base);
        if (irq)
            printf("irq %d", irq);
        else
            printf("polled");
        printf(", MAC %02x:%02x:%02x:%02x:%02x:%02x\n", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        polled = !irq;
        if (irq) {
            SIGEV_PULSE_INIT(&ev, coid, 21, PULSE_IRQ, 0);
            id = InterruptAttachEvent(irq, &ev, drv->irq_flags);
            if (id < 0)
                return 2;
        }
        memcpy(nif.hwaddr, mac, 6);
        netif_add(&nif, 0, 0, 0, 0, netif_setup, ethernet_input);
        netif_set_default(&nif);
        netif_set_status_callback(&nif, status_changed);
        netif_set_up(&nif);
        wired = 1;
    } else {
        if (base)
            printf("io-net: no %s Ethernet MAC at %lx\n", drv->name, (unsigned long)base);
#ifndef WL_ESP
        printf("io-net: loopback only (127.0.0.1)\n");
#endif
        base = 0;
    }
    if (nsk_path_attach("/dev/socket", chid) < 0)
        return 2;

    pthread_create(&t, 0, ticker, 0);
#ifdef WL_ESP
    wifi_init(coid, PULSE_WIFI);
#else
    /* Wi-Fi: on the Raspberry Pi 5 itself (not QEMU's, which has no such chip) */
    if (drv == &drivers[1] && (__nsk_arg[0] >> 32) == 0x1c)
        wifi_init(coid, PULSE_WIFI);
#endif
    SchedSet(0, 0, SCHED_RR, 18);

    static union {
        uint16_t         type;
        struct _pulse    pulse;
        char             raw[sizeof(struct _io_sock) + IO_SOCK_MAX];
    } msg;
    struct _msg_info info;
    int link = 0, ticks = 0;

    for (;;) {
        int rcvid = MsgReceive(chid, &msg, sizeof(msg), &info);

        if (rcvid > 0) {
            sock_message(rcvid, &info, &msg);
            if (polled)
                receive_frames();               /* a busy sender must see its ACKs */
        } else if (rcvid < 0) {
            continue;
        } else if (msg.pulse.code == _PULSE_CODE_DISCONNECT) {
            sock_gone(msg.pulse.value.sival_int);   /* a process ended with sockets open */
        } else if (msg.pulse.code == PULSE_IRQ) {
            static int seen;
            if (!seen++)                        /* proof that the interrupt path works */
                printf("io-net: first interrupt from the MAC\n");
            drv->irq_ack();
            receive_frames();
            InterruptUnmask(irq, id);
        } else if (msg.pulse.code == PULSE_POLL) {
            receive_frames();
        } else if (msg.pulse.code == PULSE_WIFI) {
            wifi_service(status_changed);
        } else if (msg.pulse.code == PULSE_TICK) {
            if (base && drv->tick && ticks % 100 == 0)
                drv->tick();
            if (base && ticks++ % 50 == 0) {    /* twice a second: has the link changed? */
                int speed = 0, now = drv->link(&speed);
                if (now != link) {
                    link = now;
                    if (link) {
                        printf("io-net: link up, %d Mbit/s\n", speed);
                        netif_set_link_up(&nif);
                        net_address(&nif);
                    } else {
                        printf("io-net: link down\n");
                        netif_set_link_down(&nif);
                    }
                }
            }
            if (base)
                receive_frames();               /* in case an interrupt was missed */
            wifi_service(status_changed);
            sys_check_timeouts();
        }
        netif_poll_all();                       /* packets sent to ourselves (loopback) */
        sock_poll();                            /* select() calls that can now be answered */
    }
}
