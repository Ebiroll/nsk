/* wl: a Wi-Fi driver as io-net sees it. On the ESP32-S31 that is
 * Espressif's, behind esp/wl_esp.c; the rest of this file is about the other.
 *
 * The Raspberry Pi 5's Wi-Fi chip (CYW43455, a "FullMAC" chip: its
 * firmware does scanning, association and the WPA2 handshake) as a small
 * driver without a network stack around it. wl_sdio.c implements it on the
 * SDIO host of sdhc.c. Used by io-net (user/net/wifi.c) and by wifi-test.
 *
 * All calls are safe from any thread. Somebody must call wl_poll() every
 * few milliseconds: the chip is polled, as in the QNX driver this comes from. */
#pragma once
#include <stdint.h>
#include <stddef.h>

enum wl_state {
    WL_OFF,             /* not started, or the chip failed */
    WL_DISCONNECTED,    /* running, no network */
    WL_ASSOCIATING,     /* a join is under way */
    WL_HANDSHAKE,       /* associated; the firmware's WPA2 handshake is under way */
    WL_COMPLETED,       /* connected: frames flow */
};

struct wl_bss {
    uint8_t  bssid[6];
    uint8_t  channel;
    int16_t  rssi;              /* dBm */
    uint16_t freq;              /* MHz */
    uint8_t  security;          /* WL_SEC_ bits */
    char     ssid[33];
};
#define WL_SEC_PRIVACY  1       /* the capability bit: some encryption */
#define WL_SEC_WPA      2
#define WL_SEC_WPA2     4
#define WL_SEC_PSK      8
#define WL_SEC_EAP      16
#define WL_SEC_SAE      32      /* WPA3 */

/* Pins, chip reset, firmware (three files in fwdir), radio up. 0, or -1 and a message. */
int  wl_start(const char *fwdir, int verbose);
void wl_stop(void);                         /* radio down */
int  wl_country(const char *cc);            /* two letters, as "SE" */
void wl_counters(unsigned *rx, unsigned *tx, unsigned *tx_drops);
const char *wl_rx_errors(unsigned *errors, unsigned *gloms);    /* the last one's message */
void wl_poll(void);                         /* events and received frames */
enum wl_state wl_state(void);
const uint8_t *wl_mac(void);
const char *wl_firmware(void);              /* the firmware's version line */

int  wl_scan(void);                         /* starts one; 0 or -1 */
int  wl_scanning(void);
int  wl_scan_results(struct wl_bss *list, int max);    /* of the last scan: how many */

/* psk: a WPA2 passphrase (8 to 63 characters), or 0 or "" for an open network */
int  wl_join(const char *ssid, const char *psk);
int  wl_leave(void);
const char *wl_key_mgmt(void);              /* of the connection: "WPA2-PSK", "SAE" ... */
int  wl_link(uint8_t bssid[6], int *rssi, int *channel);    /* of the connection; -1 without one */
const char *wl_failure(void);               /* why the last join did not complete, or "" */

int  wl_tx(const void *frame, size_t len);  /* an Ethernet frame; 0, or -1 if it could not go */
/* Called from wl_poll(). wl_rx must not call back into the driver: it queues the frame. */
extern void (*wl_rx)(const uint8_t *frame, size_t len);
extern void (*wl_link_change)(int up);
