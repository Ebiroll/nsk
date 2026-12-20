/*
 * Wi-Fi in io-net (Raspberry Pi 5, and the ESP32-S31 with the driver in
 * user/wifi/esp, which needs no polling and no files): the interface wl0 on the chip's driver
 * (user/wifi/wl_sdio.c), and what in QNX is wpa_supplicant: the list of
 * known networks, scanning, choosing one, and the control interface of
 * <wpa_ctrl.h> under /var/run/wpa_supplicant/wlan0. The WPA2 handshake
 * itself is done by the chip's firmware, which is given the passphrase.
 *
 * Three threads:
 *   io-net's own    lwIP: frames in from the queue here, frames out to wl_tx()
 *   wifi            polls the chip (it has no interrupt line in use), and
 *                   every 100 ms looks whether to scan, join or give up
 *   wpa_ctrl        answers the commands
 * Known networks are kept in /sd/wpa_supplicant.conf (SAVE_CONFIG writes
 * it); without that file, ssid= and psk= lines of /sd/wifi.conf are one
 * network. The firmware files are read from /sd/firmware.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <nsk.h>
#include "neutrino.h"
#include "iomsg.h"
#include <wpa_ctrl.h>
#include "wl.h"
#include "wifi.h"

#include "lwip/netif.h"
#include "lwip/dhcp.h"
#include "lwip/etharp.h"
#include "lwip/pbuf.h"
#include "netif/ethernet.h"

#define FW_DIR      "/sd/firmware"
#define CONF        "/sd/wpa_supplicant.conf"
#define CONF_SIMPLE "/sd/wifi.conf"
#define MAX_NETS    8
#define MAX_BSS     48
#define JOIN_MS     15000           /* from the join to the keys in place */
#ifdef WL_ESP                       /* the ESP32-S31 (user/wifi/esp): the driver is part of io-net */
#define RADIO       "the radio"
#else
#define RADIO       "the chip"
#endif

/* ---- state ------------------------------------------------------------------------ */

static struct network {
    int   used, disabled;
    int   open;                     /* key_mgmt=NONE */
    int   priority;
    int   failures;                 /* joins in a row that did not complete */
    uint64_t hold_until;            /* "temporarily disabled" after a failure, in ms */
    char  ssid[33];
    char  psk[65];                  /* passphrase, or 64 hex digits */
} nets[MAX_NETS];

static pthread_mutex_t lock;        /* nets[] and the variables below */
static int      main_coid, pulse_code;
static int      present;            /* 0: starting, 1: the chip runs, -1: it does not, -2: switched off */
static char     absent_why[64] = "starting";
static int      want_start = 1, want_stop;
static int      verbose;
static int      stay_away;          /* DISCONNECT: no joins until RECONNECT, REASSOCIATE or SELECT_NETWORK */
static int      current = -1;       /* the network being joined, or joined */
static int      choose;             /* pick a network when the scan under way ends */
static int      was_scanning;
static uint64_t next_scan, join_start;
static enum wl_state last_state;
static uint8_t  cur_bssid[6];
static char     country[3];

static uint64_t now_ms(void) { return ClockTime() / 1000000ULL; }

/* ---- unsolicited messages: the last ones, numbered ------------------------------- */

#define EVENTS 32
static char     events[EVENTS][160];
static uint32_t event_seq;          /* number of the newest */

static void event(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void event(const char *fmt, ...)
{
    va_list ap;
    char *e;

    va_start(ap, fmt);
    e = events[(event_seq + 1) % EVENTS];
    vsnprintf(e, sizeof(events[0]), fmt, ap);
    va_end(ap);
    event_seq++;
    if (verbose)
        printf("wifi: %s\n", e + (e[0] == '<' ? 3 : 0));
}

/* ---- the configuration file -------------------------------------------------------- */

/* value: "quoted", or bare. Returns the length, or -1. */
static int unquote(const char *v, char *out, size_t size)
{
    size_t n = strlen(v);
    if (n >= 2 && v[0] == '"' && v[n - 1] == '"') {
        v++;
        n -= 2;
    }
    if (n >= size)
        return -1;
    memcpy(out, v, n);
    out[n] = 0;
    return (int)n;
}

static int psk_ok(const char *p)
{
    size_t n = strlen(p);
    if (n == 64) {
        for (size_t i = 0; i < n; i++)
            if (!strchr("0123456789abcdefABCDEF", p[i]))
                return 0;
        return 1;
    }
    return n >= 8 && n <= 63;
}

/* One variable of a network: 0, or -1 if the name or value is not accepted */
static int net_set(struct network *n, const char *var, const char *val, int from_file)
{
    char tmp[80];
    if (!strcmp(var, "ssid")) {
        /* the control interface wants quotes (bare means hex there); the simple file has none */
        if (!from_file && val[0] != '"')
            return -1;
        if (unquote(val, tmp, sizeof(n->ssid)) <= 0)
            return -1;
        strcpy(n->ssid, tmp);
    } else if (!strcmp(var, "psk")) {
        if (unquote(val, tmp, sizeof(n->psk)) < 0 || !psk_ok(tmp))
            return -1;
        if (val[0] != '"' && strlen(tmp) != 64 && !from_file)
            return -1;
        strcpy(n->psk, tmp);
        n->open = 0;
    } else if (!strcmp(var, "key_mgmt")) {
        if (!strcmp(val, "NONE"))
            n->open = 1;
        else if (!strcmp(val, "WPA-PSK") || !strcmp(val, "WPA-PSK WPA-PSK-SHA256"))
            n->open = 0;
        else
            return -1;                          /* no EAP, no SAE: the firmware has neither here */
    } else if (!strcmp(var, "priority")) {
        n->priority = atoi(val);
    } else if (!strcmp(var, "disabled")) {
        n->disabled = atoi(val) != 0;
    } else if (!strcmp(var, "scan_ssid") || !strcmp(var, "proto") || !strcmp(var, "pairwise") ||
               !strcmp(var, "group") || !strcmp(var, "auth_alg") || !strcmp(var, "mode") ||
               !strcmp(var, "id_str") || !strcmp(var, "ieee80211w")) {
        ;                                       /* accepted, and of no effect */
    } else {
        return -1;
    }
    return 0;
}

static char *trim(char *s)
{
    char *e;
    while (*s == ' ' || *s == '\t')
        s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t'))
        *--e = 0;
    return s;
}

/* Reads a file in wpa_supplicant.conf's form: network={ ... } blocks. Lines
 * ssid= and psk= outside a block (the simple file) make one network. */
static int config_load(const char *path)
{
    FILE *f = fopen(path, "r");
    char line[200];
    struct network *n = 0, *simple = 0;
    int count = 0;

    if (!f)
        return -1;
    memset(nets, 0, sizeof(nets));
    while (fgets(line, sizeof(line), f)) {
        char *s = trim(line), *eq;
        if (!*s || *s == '#')
            continue;
        if (!strncmp(s, "network={", 9)) {
            n = 0;
            for (int i = 0; i < MAX_NETS && !n; i++)
                if (!nets[i].used)
                    n = &nets[i];
            if (n) {
                n->used = 1;
                count++;
            }
            continue;
        }
        if (*s == '}') {
            n = 0;
            continue;
        }
        if (!(eq = strchr(s, '=')))
            continue;
        *eq++ = 0;
        if (n) {
            if (net_set(n, s, eq, 1))
                printf("wifi: %s: %s is not understood\n", path, s);    /* not the value: it may be a secret */
        } else if (!strcmp(s, "country") && strlen(eq) == 2) {
            strcpy(country, eq);
        } else if (!strcmp(s, "ssid") || !strcmp(s, "psk")) {
            if (!simple) {
                for (int i = 0; i < MAX_NETS && !simple; i++)
                    if (!nets[i].used)
                        simple = &nets[i];
                if (!simple)
                    continue;
                simple->used = 1;
                simple->open = 1;               /* until a psk line says otherwise */
                count++;
            }
            if (net_set(simple, s, eq, 1))
                printf("wifi: %s: %s is not understood\n", path, s);
        }
    }
    fclose(f);
    for (int i = 0; i < MAX_NETS; i++)
        if (nets[i].used && (!nets[i].ssid[0] || (!nets[i].open && !nets[i].psk[0]))) {
            nets[i].used = 0;                   /* half a network */
            count--;
        }
    return count;
}

static int config_save(void)
{
    FILE *f = fopen(CONF ".new", "w");
    if (!f)
        return -1;
    fprintf(f, "# Wi-Fi networks of this board. Written by SAVE_CONFIG (shell: wifi save).\n"
               "ctrl_interface=/var/run/wpa_supplicant\nupdate_config=1\n");
    if (country[0])
        fprintf(f, "country=%s\n", country);
    for (int i = 0; i < MAX_NETS; i++) {
        struct network *n = &nets[i];
        if (!n->used || !n->ssid[0])
            continue;
        fprintf(f, "\nnetwork={\n\tssid=\"%s\"\n", n->ssid);
        if (n->open)
            fprintf(f, "\tkey_mgmt=NONE\n");
        else if (strlen(n->psk) == 64)
            fprintf(f, "\tpsk=%s\n", n->psk);
        else
            fprintf(f, "\tpsk=\"%s\"\n", n->psk);
        if (n->priority)
            fprintf(f, "\tpriority=%d\n", n->priority);
        if (n->disabled)
            fprintf(f, "\tdisabled=1\n");
        fprintf(f, "}\n");
    }
    if (fclose(f))
        return -1;
    unlink(CONF);
    return rename(CONF ".new", CONF);
}

/* ---- the interface: frames between the driver and lwIP ---------------------------- */

static struct netif wlif;
static int      wlif_added;

#define RXQ 64
static struct { uint16_t len; uint8_t data[1600]; } rxq[RXQ];
static unsigned rx_head, rx_tail;   /* written by the wifi thread, and by io-net's */
static int      rx_told;
static unsigned rx_dropped;

static void tell_main(void)
{
    if (!__atomic_exchange_n(&rx_told, 1, __ATOMIC_SEQ_CST))
        MsgSendPulse(main_coid, 10, pulse_code, 0);
}

/* From the driver, in the wifi thread: into the queue */
static void frame_in(const uint8_t *frame, size_t len)
{
    unsigned head = __atomic_load_n(&rx_head, __ATOMIC_RELAXED);
    unsigned next = (head + 1) % RXQ;

    if (len > sizeof(rxq[0].data) || next == __atomic_load_n(&rx_tail, __ATOMIC_ACQUIRE)) {
        rx_dropped++;
        return;
    }
    rxq[head].len = (uint16_t)len;
    memcpy(rxq[head].data, frame, len);
    __atomic_store_n(&rx_head, next, __ATOMIC_RELEASE);
    tell_main();
}

static void link_changed(int up)
{
    (void)up;
    tell_main();                    /* io-net's thread looks at wl_state() itself */
}

static err_t frame_out(struct netif *netif, struct pbuf *p)
{
    static uint8_t frame[1600];
    (void)netif;
    if (p->tot_len > sizeof(frame))
        return ERR_BUF;
    pbuf_copy_partial(p, frame, p->tot_len, 0);
    return wl_tx(frame, p->tot_len) ? ERR_BUF : ERR_OK;     /* no room in the chip: dropped; TCP resends */
}

static err_t wlif_setup(struct netif *netif)
{
    netif->name[0] = 'w';
    netif->name[1] = 'l';
    netif->hostname = "nsk";
    netif->mtu = 1500;
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET;
    netif->hwaddr_len = 6;
    netif->output = etharp_output;
    netif->linkoutput = frame_out;
    return ERR_OK;
}

struct netif *wifi_netif(void)
{
    return wlif_added ? &wlif : 0;
}

/* In io-net's thread, on the pulse and on every tick */
void wifi_service(void (*status)(struct netif *))
{
    int up;

    __atomic_store_n(&rx_told, 0, __ATOMIC_SEQ_CST);
    if (present != 1 && !wlif_added)
        return;
    if (!wlif_added) {
        memcpy(wlif.hwaddr, wl_mac(), 6);
        netif_add(&wlif, 0, 0, 0, 0, wlif_setup, ethernet_input);
        netif_set_status_callback(&wlif, status);
        netif_set_up(&wlif);
        wlif_added = 1;
    }
    up = present == 1 && wl_state() == WL_COMPLETED;
    if (up && !netif_is_link_up(&wlif)) {
        netif_set_link_up(&wlif);
        net_address(&wlif);
    } else if (!up && netif_is_link_up(&wlif)) {
        dhcp_release_and_stop(&wlif);           /* the address belongs to the network that is gone */
        netif_set_link_down(&wlif);
        __atomic_store_n(&rx_tail, __atomic_load_n(&rx_head, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
    }
    for (;;) {
        unsigned tail = __atomic_load_n(&rx_tail, __ATOMIC_RELAXED);
        struct pbuf *p;

        if (tail == __atomic_load_n(&rx_head, __ATOMIC_ACQUIRE))
            break;
        if (up && (p = pbuf_alloc(PBUF_RAW, rxq[tail].len, PBUF_POOL)) != 0) {
            pbuf_take(p, rxq[tail].data, rxq[tail].len);
            if (wlif.input(p, &wlif) != ERR_OK)
                pbuf_free(p);
        }
        __atomic_store_n(&rx_tail, (tail + 1) % RXQ, __ATOMIC_RELEASE);
    }
}

/* ---- choosing and joining: the wifi thread ----------------------------------------- */

static const char *mac_str(const uint8_t *m, char *buf)
{
    sprintf(buf, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
    return buf;
}

static int enabled_networks(void)
{
    int n = 0;
    for (int i = 0; i < MAX_NETS; i++)
        n += nets[i].used && !nets[i].disabled && nets[i].ssid[0];
    return n;
}

/* The scan is over: the best known network in range, by priority, then signal */
static void choose_network(void)
{
    static struct wl_bss bss[MAX_BSS];
    int count = wl_scan_results(bss, MAX_BSS), best = -1, best_bss = -1;
    uint64_t now = now_ms();
    char mac[20];

    for (int i = 0; i < MAX_NETS; i++) {
        struct network *n = &nets[i];
        if (!n->used || n->disabled || !n->ssid[0] || now < n->hold_until)
            continue;
        for (int b = 0; b < count; b++) {
            if (strcmp(bss[b].ssid, n->ssid))
                continue;
            if (best < 0 || n->priority > nets[best].priority ||
                (n->priority == nets[best].priority && bss[b].rssi > bss[best_bss].rssi)) {
                best = i;
                best_bss = b;
            }
        }
    }
    if (best < 0) {
        event("<3>" WPA_EVENT_NETWORK_NOT_FOUND);
        next_scan = now + 10000;
        return;
    }
    current = best;
    join_start = now;
    event("<3>Trying to associate with %s (SSID='%s' freq=%u MHz)", mac_str(bss[best_bss].bssid, mac),
          nets[best].ssid, bss[best_bss].freq);
    if (wl_join(nets[best].ssid, nets[best].open ? 0 : nets[best].psk)) {
        event("<3>" WPA_EVENT_ASSOC_REJECT "%s", wl_failure());
        current = -1;
        next_scan = now + 10000;
    }
}

static void join_failed(const char *why)
{
    struct network *n = &nets[current];
    unsigned hold = n->failures < 4 ? 10U << n->failures : 120;     /* 10, 20, 40, 80, 120 s */

    n->failures++;
    n->hold_until = now_ms() + hold * 1000ULL;
    event("<3>" WPA_EVENT_TEMP_DISABLED "id=%d ssid=\"%s\" auth_failures=%d duration=%u reason=%s",
          current, n->ssid, n->failures, hold, why);
    (void)wl_leave();
    current = -1;
    next_scan = now_ms() + 2000;
}

/* Every 100 ms, with the lock */
static void supplicant_step(void)
{
    enum wl_state st = wl_state();
    uint64_t now = now_ms();
    int scanning = wl_scanning(), rssi, channel;
    char mac[20];

    if (was_scanning && !scanning) {
        event("<3>" WPA_EVENT_SCAN_RESULTS);
        if (choose && st == WL_DISCONNECTED && !stay_away)
            choose_network();
        choose = 0;
        st = wl_state();
    }
    was_scanning = scanning;

    if (st != last_state) {
        if (st == WL_COMPLETED && current >= 0) {
            if (wl_link(cur_bssid, &rssi, &channel))
                memset(cur_bssid, 0, 6);
            nets[current].failures = 0;
            event("<3>" WPA_EVENT_CONNECTED "- Connection to %s completed [id=%d id_str=]", mac_str(cur_bssid, mac), current);
        } else if (last_state == WL_COMPLETED) {
            event("<3>" WPA_EVENT_DISCONNECTED "bssid=%s reason=%s", mac_str(cur_bssid, mac),
                  wl_failure()[0] ? wl_failure() : "0 locally_generated=1");
            current = -1;
            next_scan = now + 1000;
        } else if (st == WL_DISCONNECTED && current >= 0) {     /* the join ended before it completed */
            join_failed(wl_failure()[0] ? wl_failure() : "CONN_FAILED");
        }
        last_state = wl_state();
        st = last_state;
    }
    if ((st == WL_ASSOCIATING || st == WL_HANDSHAKE) && current >= 0) {
        if (st == WL_HANDSHAKE && strstr(wl_failure(), "handshake"))
            join_failed("WRONG_KEY");
        else if (now - join_start > JOIN_MS)
            join_failed(st == WL_HANDSHAKE ? "WRONG_KEY" : "CONN_FAILED");
        last_state = wl_state();
        return;
    }
    if (st == WL_DISCONNECTED && !stay_away && !scanning && now >= next_scan && enabled_networks()) {
        if (wl_scan() == 0) {
            event("<3>" WPA_EVENT_SCAN_STARTED);
            choose = 1;
            was_scanning = 1;
        }
        next_scan = now + 15000;
    }
}

static void chip_start(void)
{
#ifndef WL_ESP
    /* The card's file server may start after io-net: wait for the firmware a while */
    for (int i = 0; i < 100; i++) {
        int fd = open(FW_DIR "/brcmfmac43455-sdio.bin", O_RDONLY);
        if (fd >= 0) {
            close(fd);
            break;
        }
        if (i == 99) {
            snprintf(absent_why, sizeof(absent_why), "no firmware in " FW_DIR);
            present = -1;
            return;
        }
        usleep(100000);
    }
#endif
    if (wl_start(FW_DIR, verbose)) {
        snprintf(absent_why, sizeof(absent_why), RADIO " did not start");
        present = -1;
        return;
    }
    pthread_mutex_lock(&lock);
    if (config_load(CONF) < 0)
        (void)config_load(CONF_SIMPLE);
    if (country[0])
        (void)wl_country(country);
    last_state = WL_DISCONNECTED;
    current = -1;
    stay_away = choose = was_scanning = 0;
    next_scan = 0;
    pthread_mutex_unlock(&lock);
    present = 1;
    {
        const uint8_t *m = wl_mac();
        printf("io-net: Wi-Fi %02x:%02x:%02x:%02x:%02x:%02x, %d known network%s (wifi status)\n",
               m[0], m[1], m[2], m[3], m[4], m[5], enabled_networks(), enabled_networks() == 1 ? "" : "s");
    }
    tell_main();
}

static void *wifi_thread(void *arg)
{
    uint64_t last_step = 0;

    (void)arg;
    pthread_setname_np(0, "wifi");
    wl_rx = frame_in;
    wl_link_change = link_changed;
    for (;;) {
        if (present != 1) {
            if (want_start) {
                want_start = 0;
                present = 0;
                snprintf(absent_why, sizeof(absent_why), "starting");
                chip_start();
            } else {
                usleep(100000);
            }
            continue;
        }
        if (want_stop) {
            want_stop = 0;
            wl_stop();
            present = -2;
            snprintf(absent_why, sizeof(absent_why), "switched off");
            event("<3>" WPA_EVENT_TERMINATING);
            tell_main();
            continue;
        }
        wl_poll();
        if (wl_state() == WL_OFF) {             /* the driver gave the chip up */
            present = -1;
            snprintf(absent_why, sizeof(absent_why), RADIO " stopped answering");
            printf("io-net: Wi-Fi: %s\n", absent_why);
            tell_main();
            continue;
        }
        if (now_ms() - last_step >= 100) {
            last_step = now_ms();
            pthread_mutex_lock(&lock);
            supplicant_step();
            pthread_mutex_unlock(&lock);
        }
#ifdef WL_ESP
        usleep(20000);                          /* the driver has threads of its own */
#else
        usleep(wl_state() == WL_COMPLETED ? 1000 : 5000);
#endif
    }
    return 0;
}

/* ---- the control interface ---------------------------------------------------------- */

static const char *state_name(void)
{
    if (present != 1)
        return "INTERFACE_DISABLED";
    switch (wl_state()) {
    case WL_ASSOCIATING: return "ASSOCIATING";
    case WL_HANDSHAKE:   return "4WAY_HANDSHAKE";
    case WL_COMPLETED:   return "COMPLETED";
    default:             return wl_scanning() ? "SCANNING" : enabled_networks() && !stay_away ? "DISCONNECTED" : "INACTIVE";
    }
}

static const char *flags_of(const struct wl_bss *b, char *buf)
{
    buf[0] = 0;
    if (b->security & WL_SEC_WPA)
        sprintf(buf + strlen(buf), "[WPA-%s-TKIP]", b->security & WL_SEC_EAP ? "EAP" : "PSK");
    if (b->security & WL_SEC_WPA2)
        sprintf(buf + strlen(buf), "[WPA2-%s-CCMP]", b->security & WL_SEC_EAP ? "EAP" :
                !(b->security & WL_SEC_SAE) ? "PSK" : b->security & WL_SEC_PSK ? "PSK+SAE" : "SAE");
    if (!(b->security & (WL_SEC_WPA | WL_SEC_WPA2)) && b->security)
        strcat(buf, "[WEP]");
    strcat(buf, "[ESS]");
    return buf;
}

#define OUT(...) (len += (size_t)snprintf(out + len, len < size ? size - len : 0, __VA_ARGS__), len = len < size ? len : size - 1)

/* id, or "all" (-2 where that is allowed); -1: no such network */
static int net_id(const char *s, int all)
{
    char *end;
    long id;
    if (all && (!strcmp(s, "all") || !strcmp(s, "any")))
        return -2;
    id = strtol(s, &end, 10);
    if (end == s || (*end && *end != ' ') || id < 0 || id >= MAX_NETS || !nets[id].used)
        return -1;
    return (int)id;
}

static void rejoin(void)                    /* with the lock: drop what there is and look again */
{
    if (present == 1 && wl_state() > WL_DISCONNECTED)
        (void)wl_leave();
    stay_away = 0;
    next_scan = 0;
    for (int i = 0; i < MAX_NETS; i++) {
        nets[i].hold_until = 0;
        nets[i].failures = 0;
    }
}

/* One command; the answer's length */
static size_t command(char *cmd, char *out, size_t size)
{
    static struct wl_bss bss[MAX_BSS];
    size_t len = 0;
    char mac[20], flags[64], *arg = strchr(cmd, ' ');
    int id, rssi = 0, channel = 0, count;
    uint8_t bssid[6];

    if (arg)
        *arg++ = 0;
    else
        arg = cmd + strlen(cmd);
    out[0] = 0;

    if (!strcmp(cmd, "PING")) {
        OUT("PONG\n");
    } else if (!strcmp(cmd, "INTERFACES") || !strcmp(cmd, "IFNAME")) {
        OUT("wlan0\n");
    } else if (!strcmp(cmd, "LEVEL") || !strcmp(cmd, "LOG_LEVEL")) {
        if (*arg)
            verbose = strcmp(arg, "INFO") && strcmp(arg, "WARNING") && strcmp(arg, "ERROR") && strcmp(arg, "4") && strcmp(arg, "3");
        OUT(*arg ? "OK\n" : "Current level: %s\n", verbose ? "DEBUG" : "INFO");
    } else if (!strcmp(cmd, "START")) {         /* ours: after TERMINATE, or after firmware was put on the card */
        if (present < 0)
            want_start = 1;
        OUT("OK\n");
    } else if (!strcmp(cmd, "STATUS") || !strcmp(cmd, "STATUS-VERBOSE")) {
        if (present == 1 && wl_state() >= WL_HANDSHAKE && !wl_link(bssid, &rssi, &channel)) {
            OUT("bssid=%s\nfreq=%d\n", mac_str(bssid, mac),
                channel > 14 ? 5000 + 5 * channel : channel == 14 ? 2484 : 2407 + 5 * channel);
            if (current >= 0)
                OUT("ssid=%s\nid=%d\n", nets[current].ssid, current);
            OUT("mode=station\n");
            if (current >= 0 && nets[current].open)
                OUT("pairwise_cipher=NONE\ngroup_cipher=NONE\nkey_mgmt=NONE\n");
            else
                OUT("pairwise_cipher=CCMP\ngroup_cipher=CCMP\nkey_mgmt=%s\n", wl_key_mgmt());
        }
        OUT("wpa_state=%s\n", state_name());
        if (wlif_added && netif_is_link_up(&wlif) && !ip4_addr_isany_val(*netif_ip4_addr(&wlif)))
            OUT("ip_address=%s\n", ip4addr_ntoa(netif_ip4_addr(&wlif)));
        if (present == 1)
            OUT("address=%s\n", mac_str(wl_mac(), mac));
        else
            OUT("reason=%s\n", absent_why);     /* ours: why there is no interface */
        if (!strcmp(cmd, "STATUS-VERBOSE") && present == 1) {
            unsigned rx, tx, drops, errors, gloms;
            const char *last = wl_rx_errors(&errors, &gloms);
            wl_counters(&rx, &tx, &drops);
            OUT("firmware=%s\nrx_frames=%u\ntx_frames=%u\ntx_dropped=%u\nrx_dropped=%u\nrx_gloms=%u\nrx_errors=%u\n",
                wl_firmware(), rx, tx, drops, rx_dropped, gloms, errors);
            if (errors)
                OUT("rx_last_error=%s\n", last);
        }
    } else if (!strcmp(cmd, "TERMINATE")) {
        if (present == 1)
            want_stop = 1;
        OUT("OK\n");
    } else if (present != 1 && (!strcmp(cmd, "SCAN") || !strcmp(cmd, "SCAN_RESULTS") || !strcmp(cmd, "SIGNAL_POLL") ||
               !strcmp(cmd, "BSS"))) {
        OUT("FAIL\n");
    } else if (!strcmp(cmd, "SCAN")) {
        if (wl_scanning()) {
            OUT("FAIL-BUSY\n");
        } else if (wl_scan()) {
            OUT("FAIL\n");
        } else {
            was_scanning = 1;
            event("<3>" WPA_EVENT_SCAN_STARTED);
            OUT("OK\n");
        }
    } else if (!strcmp(cmd, "SCAN_RESULTS")) {
        count = wl_scan_results(bss, MAX_BSS);
        OUT("bssid / frequency / signal level / flags / ssid\n");
        for (int i = 0; i < count; i++)
            OUT("%s\t%u\t%d\t%s\t%s\n", mac_str(bss[i].bssid, mac), bss[i].freq, bss[i].rssi, flags_of(&bss[i], flags), bss[i].ssid);
    } else if (!strcmp(cmd, "BSS")) {
        count = wl_scan_results(bss, MAX_BSS);
        for (int i = 0; i < count; i++) {
            if (strchr(arg, ':') ? strcmp(arg, mac_str(bss[i].bssid, mac)) : atoi(arg) != i)
                continue;
            OUT("id=%d\nbssid=%s\nfreq=%u\nlevel=%d\nflags=%s\nssid=%s\n", i, mac_str(bss[i].bssid, mac), bss[i].freq,
                bss[i].rssi, flags_of(&bss[i], flags), bss[i].ssid);
            break;
        }
    } else if (!strcmp(cmd, "SIGNAL_POLL")) {
        if (wl_link(bssid, &rssi, &channel))
            OUT("FAIL\n");
        else
            OUT("RSSI=%d\nLINKSPEED=0\nNOISE=9999\nFREQUENCY=%d\n", rssi,
                channel > 14 ? 5000 + 5 * channel : channel == 14 ? 2484 : 2407 + 5 * channel);
    } else if (!strcmp(cmd, "LIST_NETWORKS")) {
        OUT("network id / ssid / bssid / flags\n");
        for (int i = 0; i < MAX_NETS; i++)
            if (nets[i].used)
                OUT("%d\t%s\tany\t%s\n", i, nets[i].ssid, i == current && wl_state() == WL_COMPLETED ? "[CURRENT]" :
                    nets[i].disabled ? "[DISABLED]" : now_ms() < nets[i].hold_until ? "[TEMP-DISABLED]" : "");
    } else if (!strcmp(cmd, "ADD_NETWORK")) {
        for (id = 0; id < MAX_NETS && nets[id].used; id++)
            ;
        if (id == MAX_NETS) {
            OUT("FAIL\n");
        } else {
            memset(&nets[id], 0, sizeof(nets[id]));
            nets[id].used = 1;
            nets[id].disabled = 1;              /* as in wpa_supplicant: until ENABLE_NETWORK or SELECT_NETWORK */
            OUT("%d\n", id);
        }
    } else if (!strcmp(cmd, "SET_NETWORK")) {
        char *var = strchr(arg, ' '), *val = var ? strchr(var + 1, ' ') : 0;
        if ((id = net_id(arg, 0)) < 0 || !val) {
            OUT("FAIL\n");
        } else {
            *var++ = 0;
            *val++ = 0;
            OUT(net_set(&nets[id], var, val, 0) ? "FAIL\n" : "OK\n");
        }
    } else if (!strcmp(cmd, "GET_NETWORK")) {
        char *var = strchr(arg, ' ');
        if ((id = net_id(arg, 0)) < 0 || !var)
            OUT("FAIL\n");
        else if (!strcmp(++var, "ssid"))
            OUT("\"%s\"\n", nets[id].ssid);
        else if (!strcmp(var, "psk"))
            OUT(nets[id].psk[0] ? "*\n" : "FAIL\n");        /* never the passphrase itself */
        else if (!strcmp(var, "key_mgmt"))
            OUT("%s\n", nets[id].open ? "NONE" : "WPA-PSK");
        else if (!strcmp(var, "priority"))
            OUT("%d\n", nets[id].priority);
        else if (!strcmp(var, "disabled"))
            OUT("%d\n", nets[id].disabled);
        else
            OUT("FAIL\n");
    } else if (!strcmp(cmd, "REMOVE_NETWORK") || !strcmp(cmd, "ENABLE_NETWORK") || !strcmp(cmd, "DISABLE_NETWORK") ||
               !strcmp(cmd, "SELECT_NETWORK")) {
        if ((id = net_id(arg, 1)) == -1) {
            OUT("FAIL\n");
        } else {
            for (int i = 0; i < MAX_NETS; i++) {
                int hit = id == -2 || id == i;
                if (!nets[i].used)
                    continue;
                if (cmd[0] == 'R' && hit) {
                    if (i == current)
                        rejoin();
                    memset(&nets[i], 0, sizeof(nets[i]));
                } else if (cmd[0] == 'E' && hit) {
                    nets[i].disabled = 0;
                    nets[i].hold_until = 0;
                } else if (cmd[0] == 'D' && hit) {
                    nets[i].disabled = 1;
                    if (i == current)
                        rejoin();
                } else if (cmd[0] == 'S') {     /* this one, and no other */
                    nets[i].disabled = !hit;
                }
            }
            if (cmd[0] == 'S')
                rejoin();
            else if (cmd[0] == 'E')
                next_scan = 0;
            OUT("OK\n");
        }
    } else if (!strcmp(cmd, "DISCONNECT")) {
        stay_away = 1;
        if (present == 1)
            (void)wl_leave();
        OUT("OK\n");
    } else if (!strcmp(cmd, "RECONNECT")) {
        if (stay_away) {
            stay_away = 0;
            next_scan = 0;
        }
        OUT("OK\n");
    } else if (!strcmp(cmd, "REASSOCIATE") || !strcmp(cmd, "REATTACH")) {
        rejoin();
        OUT("OK\n");
    } else if (!strcmp(cmd, "SAVE_CONFIG")) {
        OUT(config_save() ? "FAIL\n" : "OK\n");
    } else if (!strcmp(cmd, "RECONFIGURE")) {
        if (config_load(CONF) < 0 && config_load(CONF_SIMPLE) < 0) {
            OUT("FAIL\n");
        } else {
            current = -1;
            rejoin();
            OUT("OK\n");
        }
    } else if (!strcmp(cmd, "SET")) {
        if (!strncmp(arg, "country ", 8) && strlen(arg + 8) == 2) {
            strcpy(country, arg + 8);
            OUT(present == 1 && wl_country(country) ? "FAIL\n" : "OK\n");
        } else {
            OUT("FAIL\n");
        }
    } else if (!strcmp(cmd, "GET")) {
        OUT(!strcmp(arg, "country") && country[0] ? "%s\n" : "FAIL\n", country);
    } else if (!strncmp(cmd, "P2P_", 4) || !strncmp(cmd, "WPS_", 4) || !strcmp(cmd, "PREAUTH") || !strcmp(cmd, "MIB") ||
               !strcmp(cmd, "PMKSA") || !strcmp(cmd, "LOGON") || !strcmp(cmd, "LOGOFF") || !strcmp(cmd, "AP_SCAN") ||
               !strncmp(cmd, WPA_CTRL_RSP, strlen(WPA_CTRL_RSP))) {
        OUT("FAIL\n");                          /* known commands for what this supplicant has not: P2P, WPS, EAP */
    } else {
        OUT("UNKNOWN COMMAND\n");
    }
    return len;
}

static void *ctrl_thread(void *arg)
{
    static union {
        uint16_t type;
        struct { struct _io_wpa h; char text[512]; } m;
    } msg;
    static char out[WPA_REPLY_MAX];
    static struct { struct wpa_event_head h; char text[160]; } ev;
    struct _msg_info info;
    int chid = ChannelCreate(0);

    (void)arg;
    pthread_setname_np(0, "wpa_ctrl");
    if (chid < 0 || nsk_path_attach(WPA_CTRL_PATH, chid) < 0) {
        printf("io-net: cannot make %s\n", WPA_CTRL_PATH);
        return 0;
    }
    for (;;) {
        int rcvid = MsgReceive(chid, &msg, sizeof(msg) - 1, &info);
        size_t n;

        if (rcvid <= 0)
            continue;
        if (msg.type == _IO_CONNECT) {
            MsgReply(rcvid, 0, 0, 0);
            continue;
        }
        if (msg.type != _IO_WPA || info.msglen < (int)sizeof(msg.m.h)) {
            MsgError(rcvid, ENOSYS);
            continue;
        }
        if (msg.m.h.op == WPA_OP_EVENT) {
            uint32_t newest = event_seq, seq = msg.m.h.seq;

            ev.h.len = 0;
            ev.h.seq = newest;
            if (seq != 0xffffffffu && seq != newest) {
                if (newest - seq > EVENTS - 1)          /* fell behind: the oldest still kept */
                    seq = newest - (EVENTS - 1);
                ev.h.seq = seq + 1;
                ev.h.len = (uint32_t)strlen(events[(seq + 1) % EVENTS]);
                memcpy(ev.text, events[(seq + 1) % EVENTS], ev.h.len);
            }
            MsgReply(rcvid, 0, &ev, sizeof(ev.h) + ev.h.len);
            continue;
        }
        n = (size_t)info.msglen - sizeof(msg.m.h);
        while (n && (msg.m.text[n - 1] == '\n' || msg.m.text[n - 1] == '\r' || msg.m.text[n - 1] == 0))
            n--;
        msg.m.text[n] = 0;
        pthread_mutex_lock(&lock);
        n = command(msg.m.text, out, sizeof(out));
        pthread_mutex_unlock(&lock);
        memset(&msg, 0, sizeof(msg));                   /* it may have held a passphrase */
        MsgReply(rcvid, (long)n, out, n);
    }
    return 0;
}

void wifi_init(int coid, int code)
{
    pthread_t t;

    main_coid = coid;
    pulse_code = code;
    pthread_mutex_init(&lock, 0);
    pthread_create(&t, 0, wifi_thread, 0);
    pthread_create(&t, 0, ctrl_thread, 0);
}
