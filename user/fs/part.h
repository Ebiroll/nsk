/* Partition tables: MBR and GPT. */
#pragma once
#include <stdint.h>

struct part { uint64_t start, sectors; };

/* Fills `out` with the partitions (in table order, empty ones left out).
 * `rd` reads 512-byte sectors. Returns how many, or -1 if the disk cannot be read.
 * A disk with no partition table gives 0. */
int part_scan(int (*rd)(uint64_t sector, void *buf, unsigned count), struct part *out, int max);
