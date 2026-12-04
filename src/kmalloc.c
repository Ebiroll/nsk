/*
 * Kernel heap: first-fit allocator over the region the linker script
 * reserves after the image. Used for thread stacks and FP contexts.
 * Callers run with interrupts masked (inside the kernel), so no locking.
 */
#include "kernel.h"

struct blk {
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

void *kmalloc(size_t n)
{
    n = ALIGN16(n ? n : 1);
    for (struct blk *b = heap; b; b = b->next) {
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
        while (b->free && b->next && b->next->free) {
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
    return (size_t)(__heap_end - __heap_start);
}
