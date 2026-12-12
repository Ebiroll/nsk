#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <stddef.h>
#include <stdint.h>

#define MAP_FAILED      ((void *)-1)
#define PROT_READ       1
#define PROT_WRITE      2
#define PROT_EXEC       4       /* code may run there (anonymous memory): see user/solib */
#define PROT_NOCACHE    0x800
#define MAP_PRIVATE     0x02
#define MAP_ANON        0x80000
#define NOFD            (-1)

/* Anonymous memory only: mmap(0, len, PROT_READ | PROT_WRITE,
 * MAP_ANON | MAP_PRIVATE, NOFD, 0). Zeroed, page granular, read/write,
 * at an address the kernel picks. malloc() is built on it. */
void *mmap(void *addr, size_t len, int prot, int flags, int fd, long offset);
int   munmap(void *addr, size_t len);

/* Map device registers at physical address `physical`, as in QNX. addr,
 * prot and flags are accepted and ignored: the kernel picks the address
 * and the mapping is always read/write device memory. Needs I/O privilege
 * (errno EPERM without it). */
void *mmap_device_memory(void *addr, size_t len, int prot, int flags, uint64_t physical);

/* DMA memory: physically contiguous and uncached, with its physical
 * address stored in *phys for the device. Needs I/O privilege. (In QNX:
 * mmap() with MAP_PHYS | MAP_ANON, then mem_offset().) */
void *nsk_dma_alloc(size_t len, uint64_t *phys);
/* Cached DMA memory, for bulk data: call nsk_dma_sync() on a buffer after
 * writing it for the device, and before reading what the device wrote. */
void *nsk_dma_alloc_cached(size_t len, uint64_t *phys);
void  nsk_dma_sync(const void *p, size_t len);
/* Give a whole allocation back, once the device no longer uses it. */
int   nsk_dma_free(void *p, size_t len);
#ifdef __cplusplus
}
#endif
