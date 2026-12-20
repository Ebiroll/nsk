/* esp32sim's S31 StationLink model only. The physical PHY needs Espressif's
 * radio initialization and calibration, which are absent from this build. */
#ifdef ESP32SIM_RAW_PSRAM
#include "kernel.h"

#define MAC(off) (*(volatile unsigned *)(0x20104000u + (off)))
static const uint8_t station[] = {2, 0x4e, 0x53, 0x4b, 0, 1};
static const uint8_t broadcast[] = {255,255,255,255,255,255};
static uint8_t ap[6];
static _Alignas(16) volatile unsigned rxdesc[4], txdesc[4];
static _Alignas(16) uint8_t rx[2048], packet[128];
static unsigned sequence;

static void arm(void)
{
    rxdesc[1] = (uintptr_t)rx;
    rxdesc[2] = (uintptr_t)rxdesc;
    __atomic_store_n(&rxdesc[0], 0x80000000 | sizeof(rx), __ATOMIC_RELEASE);
    MAC(0x84) = (uintptr_t)rxdesc & 0xfffff;
    MAC(0x80) = 1;
}

static int exchange(unsigned type, const void *body, unsigned len, unsigned expected)
{
    uint8_t *frame = packet + 8;
    memset(packet, 0, sizeof(packet));
    packet[0] = len + 24;
    frame[0] = type;
    frame[1] = type >> 8;
    memcpy(frame+4, ap, 6);
    memcpy(frame+10, station, 6);
    memcpy(frame+16, type == 0x108 ? broadcast : ap, 6);
    frame[22] = ++sequence << 4;
    frame[23] = sequence >> 4;
    memcpy(frame+24, body, len);
    txdesc[1] = (uintptr_t)packet;
    txdesc[0] = (len + 32) << 14;
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    MAC(0xd70) = 0xc0000000 | ((uintptr_t)txdesc & 0xfffff);
    uint64_t deadline = ClockTime() + 200000000;
    while (ClockTime() < deadline) {
        unsigned word = __atomic_load_n(&rxdesc[0], __ATOMIC_ACQUIRE);
        if (word & (1u << 30)) {
            MAC(0xc4c) = (1 << 14) | (1 << 7);
            MAC(0xcb8) = 1;
            unsigned n = (word >> 14) & 0x3fff;
            if (n >= 92 && n <= sizeof(rx) && rx[64] == expected &&
                !memcmp(rx+68, station, 6) &&
                (type == 0x40 || !memcmp(rx+74, ap, 6)))
                return n - 68;
            arm();
        }
        delay(1);
    }
    return -1;
}

int wifi_join(const char *ssid)
{
    unsigned n = strlen(ssid);
    if (!n || n > 32) return -EINVAL;
    uint8_t req[42] = {1, 0, 10, 0, 0, n};
    memcpy(req+6, ssid, n);
    memcpy(req+6+n, (uint8_t[]){1, 2, 0x82, 0x84}, 4);
    MAC(0xde0) = 2;
    memcpy(ap, broadcast, 6);
    arm();
    int got = exchange(0x40, req+4, n+6, 0x50);
    if (got < (int)n+38 || rx[100] || rx[101] != n || memcmp(rx+102, ssid, n))
        return -ENOENT;
    if (rx[98] & 16) return -ENOSYS; /* open AP only */
    memcpy(ap, rx+74, 6);
    arm();
    if (exchange(0xb0, (uint8_t[]){0,0,1,0,0,0}, 6, 0xb0) < 30 ||
        rx[92] || rx[93]) return -EIO;
    arm();
    if (exchange(0, req, n+10, 0x10) < 30 || rx[90] || rx[91]) return -EIO;
    kprintf("Wi-Fi associated with %s (simulator)\n", ssid);
    /* Resolve the simulator gateway from StationLink's default guest IP. */
    uint8_t arp[36] = {0xaa,0xaa,3,0,0,0,8,6, 0,1,8,0,6,4,0,1};
    memcpy(arp+16, station, 6);
    memcpy(arp+22, (uint8_t[]){10,0,2,15}, 4);
    memcpy(arp+32, (uint8_t[]){10,0,2,2}, 4);
    arm();
    if (exchange(0x108, arp, sizeof(arp), 8) < 60 ||
        memcmp(rx+88, arp, 8) || rx[103] != 2 || memcmp(rx+110, arp+32, 4))
        return -EIO;
    kprintf("ARP reply from 10.0.2.2\n");
    return 0;
}
#endif
