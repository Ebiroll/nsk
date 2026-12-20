/*
 * wl.h on the ESP32-S31: the radio in the chip, with Espressif's driver
 * and its WPA supplicant (WPA2 and WPA3 with a passphrase, or open). The
 * driver is a set of libraries without source; freertos.c and os.c give it
 * the operating system it expects. It needs no polling: frames and events
 * come from its own threads.
 */
#include <stdio.h>
#include <string.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_private/wifi.h"
#include "esp_wifi.h"
#include "psa/crypto.h"
#include "os.h"
#include "../wl.h"

void (*wl_rx)(const uint8_t *frame, size_t len);
void (*wl_link_change)(int up);

extern esp_log_level_t esp_log_default_level;
void nsk_radio_power(void);

#define MAX_FOUND 48
static struct wl_bss found[MAX_FOUND];
static int found_count;
static volatile int state = WL_OFF, scanning;
static int key_mgmt;                    /* a wifi_auth_mode_t */
static char failure[80];
static uint8_t mac[6];
static unsigned rx_frames, tx_frames, tx_drops;

static const char *reason_text(int reason, int joined)
{
    switch (reason) {
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_MIC_FAILURE:
    case WIFI_REASON_AUTH_FAIL:
        return joined ? "the keys were lost" : "wrong passphrase";
    case WIFI_REASON_NO_AP_FOUND:                           return "no such network in range";
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:     return "the network wants another kind of security";
    case WIFI_REASON_BEACON_TIMEOUT:                        return "the access point is out of range";
    case WIFI_REASON_ASSOC_TOOMANY:                         return "the access point is full";
    }
    return "the access point ended it";
}

static int security_of(int auth)
{
    switch (auth) {
    case WIFI_AUTH_OPEN:            return 0;
    case WIFI_AUTH_WPA_PSK:         return WL_SEC_PRIVACY | WL_SEC_WPA | WL_SEC_PSK;
    case WIFI_AUTH_WPA2_PSK:        return WL_SEC_PRIVACY | WL_SEC_WPA2 | WL_SEC_PSK;
    case WIFI_AUTH_WPA_WPA2_PSK:    return WL_SEC_PRIVACY | WL_SEC_WPA | WL_SEC_WPA2 | WL_SEC_PSK;
    case WIFI_AUTH_WPA3_PSK:        return WL_SEC_PRIVACY | WL_SEC_WPA2 | WL_SEC_SAE;
    case WIFI_AUTH_WPA2_WPA3_PSK:   return WL_SEC_PRIVACY | WL_SEC_WPA2 | WL_SEC_PSK | WL_SEC_SAE;
    case WIFI_AUTH_ENTERPRISE:
    case WIFI_AUTH_WPA3_ENTERPRISE:
    case WIFI_AUTH_WPA2_WPA3_ENTERPRISE:
        return WL_SEC_PRIVACY | WL_SEC_WPA2 | WL_SEC_EAP;
    }
    return WL_SEC_PRIVACY;
}

static void scan_done(void)
{
    static wifi_ap_record_t r;
    int n = 0;
    while (n < MAX_FOUND && esp_wifi_scan_get_ap_record(&r) == ESP_OK) {
        struct wl_bss b = { .channel = r.primary, .rssi = r.rssi, .security = security_of(r.authmode) };
        b.freq = r.primary > 14 ? 5000 + 5 * r.primary : r.primary == 14 ? 2484 : 2407 + 5 * r.primary;
        memcpy(b.bssid, r.bssid, 6);
        memcpy(b.ssid, r.ssid, sizeof(b.ssid) - 1);
        os_lock();
        found[n++] = b;
        os_unlock();
    }
    esp_wifi_clear_ap_list();
    found_count = n;
    scanning = 0;
}

static esp_err_t frame_in(void *frame, uint16_t len, void *buffer)
{
    rx_frames++;
    wl_rx(frame, len);
    if (buffer)
        esp_wifi_internal_free_rx_buffer(buffer);
    return ESP_OK;
}

static void event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == WIFI_EVENT_SCAN_DONE) {
        scan_done();
    } else if (id == WIFI_EVENT_STA_CONNECTED) {
        key_mgmt = ((wifi_event_sta_connected_t *)data)->authmode;
        esp_wifi_internal_reg_rxcb(WIFI_IF_STA, frame_in);
        state = WL_COMPLETED;
        wl_link_change(1);
    } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
        int reason = ((wifi_event_sta_disconnected_t *)data)->reason, joined = state == WL_COMPLETED;
        esp_wifi_internal_reg_rxcb(WIFI_IF_STA, 0);
        if (reason == WIFI_REASON_ASSOC_LEAVE)
            failure[0] = 0;                             /* wl_leave() */
        else
            snprintf(failure, sizeof(failure), "%s (%d)", reason_text(reason, joined), reason);
        state = WL_DISCONNECTED;
        wl_link_change(0);
    }
}

int wl_start(const char *fwdir, int verbose)
{
    static int initialised;
    esp_err_t err = ESP_OK;
    esp_log_default_level = verbose ? ESP_LOG_INFO : ESP_LOG_ERROR;
    if (!initialised) {
        wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
        /* As on a chip with one core: an interrupt runs to its end before
         * a thread of the driver goes on. */
        os_one_cpu();
        os_irq_start();
        nsk_radio_power();
        if (psa_crypto_init() != PSA_SUCCESS) {
            printf("wifi: no cryptography\n");
            return -1;
        }
        if ((err = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, event, 0)) == ESP_OK &&
            (err = esp_wifi_init(&config)) == ESP_OK &&
            (err = esp_wifi_set_storage(WIFI_STORAGE_RAM)) == ESP_OK &&
            (err = esp_wifi_set_mode(WIFI_MODE_STA)) == ESP_OK)
            initialised = 1;
    }
    if (err == ESP_OK && (err = esp_wifi_start()) == ESP_OK) {
        esp_wifi_set_ps(WIFI_PS_NONE);
        esp_wifi_get_mac(WIFI_IF_STA, mac);
        state = WL_DISCONNECTED;
        return 0;
    }
    printf("wifi: the driver did not start: error 0x%x\n", err);
    return -1;
}

void wl_stop(void)
{
    esp_wifi_disconnect();
    esp_wifi_stop();
    state = WL_OFF;
    scanning = 0;
}

int wl_country(const char *cc) { return esp_wifi_set_country_code(cc, true) == ESP_OK ? 0 : -1; }

void wl_counters(unsigned *rx, unsigned *tx, unsigned *drops)
{
    *rx = rx_frames;
    *tx = tx_frames;
    *drops = tx_drops;
}

const char *wl_rx_errors(unsigned *errors, unsigned *gloms)
{
    *errors = *gloms = 0;
    return "";
}

void wl_poll(void) { }
enum wl_state wl_state(void) { return state; }
const uint8_t *wl_mac(void) { return mac; }
const char *wl_firmware(void) { return "Espressif ESP32-S31 Wi-Fi driver"; }

const char *wl_key_mgmt(void)
{
    return key_mgmt == WIFI_AUTH_OPEN ? "NONE" : key_mgmt == WIFI_AUTH_WPA3_PSK ? "SAE" :
           key_mgmt == WIFI_AUTH_WPA_PSK ? "WPA-PSK" : "WPA2-PSK";
}

int wl_scan(void)
{
    if (scanning || state == WL_OFF)
        return -1;
    scanning = 1;
    if (esp_wifi_scan_start(0, false) == ESP_OK)
        return 0;
    scanning = 0;
    return -1;
}

int wl_scanning(void) { return scanning; }

int wl_scan_results(struct wl_bss *list, int max)
{
    os_lock();
    int n = found_count < max ? found_count : max;
    memcpy(list, found, n * sizeof(*list));
    os_unlock();
    return n;
}

int wl_join(const char *ssid, const char *psk)
{
    wifi_config_t c = { .sta = {
        .scan_method = WIFI_ALL_CHANNEL_SCAN, .sort_method = WIFI_CONNECT_AP_BY_SIGNAL,
        .sae_pwe_h2e = WPA3_SAE_PWE_BOTH, .pmf_cfg.capable = true,
    } };
    size_t n = strlen(ssid), k = psk ? strlen(psk) : 0;
    failure[0] = 0;
    if (n > sizeof(c.sta.ssid) || k > sizeof(c.sta.password)) {
        snprintf(failure, sizeof(failure), "the name or passphrase is too long");
        return -1;
    }
    memcpy(c.sta.ssid, ssid, n);
    memcpy(c.sta.password, psk ? psk : "", k);
    c.sta.threshold.authmode = k ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
    state = WL_ASSOCIATING;
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &c);
    if (err == ESP_OK)
        err = esp_wifi_connect();
    if (err == ESP_OK)
        return 0;
    state = WL_DISCONNECTED;
    snprintf(failure, sizeof(failure), "the driver refused: error 0x%x", err);
    return -1;
}

int wl_leave(void) { return esp_wifi_disconnect() == ESP_OK ? 0 : -1; }

int wl_link(uint8_t bssid[6], int *rssi, int *channel)
{
    wifi_ap_record_t ap;
    if (state != WL_COMPLETED || esp_wifi_sta_get_ap_info(&ap) != ESP_OK)
        return -1;
    memcpy(bssid, ap.bssid, 6);
    *rssi = ap.rssi;
    *channel = ap.primary;
    return 0;
}

const char *wl_failure(void) { return failure; }

int wl_tx(const void *frame, size_t len)
{
    if (state != WL_COMPLETED || esp_wifi_internal_tx(WIFI_IF_STA, (void *)frame, len) != ESP_OK) {
        tx_drops++;
        return -1;
    }
    tx_frames++;
    return 0;
}
