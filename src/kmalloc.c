/*
 * Kernel heap: first-fit allocator over the region the linker script
 * reserves after the image. Used for thread stacks and FP contexts.
 * Callers hold the big kernel lock.
 */
#include "kernel.h"

struct __attribute__((aligned(16))) blk {
    size_t      size;       /* payload bytes */
    struct blk *next;       /* next block by address */
    uint64_t    free;
    uint64_t    magic;
};
#define BLK_MAGIC 0x6b6d616c6c6f6321ULL
#define ALIGN16(x) (((x) + 15) & ~(size_t)15)

extern char __heap_start[], __heap_end[];
static struct blk *heap;

void kmalloc_init(void)
{
    heap = (struct blk *)__heap_start;
    heap->size = (size_t)(__heap_end - __heap_start) - sizeof(struct blk);
    heap->next = 0;
    heap->free = 1;
    heap->magic = BLK_MAGIC;
}

#ifdef NSK_RV32
static size_t external_size;

size_t kheap_internal_free(void)
{
    size_t n = 0;
    for (struct blk *b = heap; b && (uintptr_t)b < PSRAM_BASE; b = b->next)
        if (b->free) n += b->size;
    return n;
}

/* Add the PSRAM extent before scheduling. Keep internal SRAM first so
 * ordinary thread stacks and synchronization objects stay on chip. */
void kheap_add_psram(size_t bytes)
{
    struct blk *last = heap;
    while (last->next)
        last = last->next;
    struct blk *ext = (void *)(PSRAM_BASE + PROGRAM_SIZE);
    *ext = (struct blk){ .size = bytes - sizeof(*ext), .free = 1, .magic = BLK_MAGIC };
    last->next = ext;
    external_size = bytes;
}
#endif

static void *take(struct blk *b, size_t n)
{
    if (n > SIZE_MAX - 15)
        return 0;
    n = ALIGN16(n ? n : 1);
    for (; b; b = b->next) {
        if (!b->free || b->size < n)
            continue;
        if (b->size >= n + sizeof(struct blk) + 64) {       /* split */
            struct blk *r = (struct blk *)((uint8_t *)(b + 1) + n);
            r->size = b->size - n - sizeof(struct blk);
            r->next = b->next;
            r->free = 1;
            r->magic = BLK_MAGIC;
            b->size = n;
            b->next = r;
        }
        b->free = 0;
        return b + 1;
    }
    return 0;
}

void *kmalloc(size_t n) { return take(heap, n); }

#ifdef NSK_RV32
/* PSRAM only. Programs must not use up the internal SRAM. */
void *kmalloc_psram(size_t n)
{
    struct blk *b = heap;
    while (b && (uintptr_t)b < PSRAM_BASE)
        b = b->next;
    return take(b, n);
}
#endif

void kfree(void *p)
{
    if (!p)
        return;
    struct blk *b = (struct blk *)p - 1;
    if (b->magic != BLK_MAGIC || b->free) {
        kprintf("kfree: bad pointer %p\n", p);
        return;
    }
    b->free = 1;
    for (b = heap; b; b = b->next)                          /* coalesce */
        while (b->free && b->next && b->next->free &&
               (uintptr_t)(b + 1) + b->size == (uintptr_t)b->next) {
            b->size += sizeof(struct blk) + b->next->size;
            b->next = b->next->next;
        }
}

size_t kheap_free(void)
{
    size_t n = 0;
    for (struct blk *b = heap; b; b = b->next)
        if (b->free)
            n += b->size;
    return n;
}

size_t kheap_size(void)
{
    size_t size = (size_t)(__heap_end - __heap_start);
#ifdef NSK_RV32
    size += external_size;
#endif
    return size;
}
