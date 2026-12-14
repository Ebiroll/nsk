/* The SD card behind an SDHCI controller; see sdhci.c. 512-byte sectors. */
#pragma once
#include <stdint.h>

int      sd_init(uint64_t reg_base, uint32_t clock_hz);    /* 0, or a negative step number */
int      sd_read(uint32_t sector, uint8_t *buf, unsigned count);
int      sd_write(uint32_t sector, const uint8_t *buf, unsigned count);
uint64_t sd_sectors(void);
int sd_sync(void);                      /* a driver that gathers writes (umass.c): put them on the disk */
