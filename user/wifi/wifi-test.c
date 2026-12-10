/*
 * wifi-test: the Wi-Fi driver (wl_sdio.c) on its own, without io-net:
 * powers the chip, loads its firmware and lists the networks in range.
 * Not while io-net has the chip (wifi status says so).
 */
#ifdef __USAGE
%C - test the Wi-Fi chip without the network process: firmware load and a scan

runio %C [verbosity 0..3]
The firmware files are read from /sd/firmware. Stop Wi-Fi in io-net first: wifi off
#endif
#include <stdio.h>
#include <unistd.h>
#include <nsk.h>
#include "wl.h"

int main(void)
{
    static struct wl_bss list[48];
    int verbose = (int)__nsk_arg[0], n;
    const uint8_t *m;

    if (wl_start("/sd/firmware", verbose ? verbose : 1) != 0)
        return 1;
    m = wl_mac();
    printf("MAC %02x:%02x:%02x:%02x:%02x:%02x\nfirmware: %s\n", m[0], m[1], m[2], m[3], m[4], m[5], wl_firmware());
    if (wl_scan() != 0) {
        printf("could not start a scan\n");
        return 1;
    }
    while (wl_scanning()) {
        wl_poll();
        usleep(5000);
    }
    n = wl_scan_results(list, 48);
    printf("%d networks\nbssid              freq  rssi  security  ssid\n", n);
    for (int i = 0; i < n; i++)
        printf("%02x:%02x:%02x:%02x:%02x:%02x  %4u  %4d  %-8s  %s\n", list[i].bssid[0], list[i].bssid[1],
               list[i].bssid[2], list[i].bssid[3], list[i].bssid[4], list[i].bssid[5], list[i].freq, list[i].rssi,
               list[i].security & WL_SEC_EAP ? "EAP" : list[i].security & WL_SEC_WPA2 ? "WPA2" :
               list[i].security & WL_SEC_WPA ? "WPA" : list[i].security ? "WEP" : "open", list[i].ssid);
    wl_stop();
    return 0;
}
