/*
 * MMU. 4 KiB granule, 39-bit addresses, three levels (1 GiB, 2 MiB, 4 KiB).
 *
 * Upper half (TTBR1_EL1), shared by everything, EL1 only:
 *   KERNEL_BASE + physical address, for the first GiB of RAM and the devices
 *     kernel text            read + execute
 *     kernel rodata, IFS     read only (also RAM below the kernel)
 *     data, bss, heap, RAM   read + write, never executable
 *     UART, GIC              device memory, 2 MiB around each
 *   The kernel heap uses 4 KiB pages so single pages can be unmapped as
 *   guard pages under kernel-thread stacks.
 *
 * Lower half (TTBR0_EL1), one table per process:
 *   the program's segments and its stack, EL0 accessible. Kernel threads
 *   run with an empty lower half, so address 0 is never mapped for them.
 *
 * mmu_init() runs before the MMU is on, at the physical load address, with
 * the kernel linked high. That works because the code only uses PC-relative
 * addressing: symbols and static tables then evaluate to physical addresses.
 * kva_off is 0 until the MMU is on and KERNEL_BASE afterwards; P2V()/V2P()
 * and the mmio macros go through it.
 *
 * Not done yet: ASIDs (the TLB is flushed on every address-space switch),
 * cache invalidation before enabling on platforms that require it.
 */
#include "kernel.h"

uint64_t kva_off;

#define GB              (1UL << 30)
#define MB2             (1UL << 21)
#define ADDR_MASK       0x0000fffffffff000UL

#define DESC_BLOCK      1UL
#define DESC_TABLE      3UL
#define DESC_PAGE       3UL
#define ATTR_IDX(n)     ((uint64_t)(n) << 2)    /* index into MAIR_EL1 */
#define AP_USER         (1UL << 6)
#define AP_RO           (1UL << 7)
#define SH_INNER        (3UL << 8)
#define AF              (1UL << 10)
#define NG              (1UL << 11)
#define PXN             (1UL << 53)
#define SW_DEVICE       (1UL << 55)             /* ours: not a page from the pool */
#define SW_DMA          (1UL << 56)             /* ours: uncached DMA memory */
#define UXN             (1UL << 54)

#define MEM_DEVICE      (ATTR_IDX(0) | AF | PXN | UXN)
#define MEM_RW          (ATTR_IDX(1) | AF | SH_INNER | PXN | UXN)
#define MEM_RO          (MEM_RW | AP_RO)
#define MEM_RX          (ATTR_IDX(1) | AF | SH_INNER | AP_RO | UXN)
#define MEM_BOOT        (ATTR_IDX(1) | AF | SH_INNER | UXN)     /* identity map: RWX */
#define MEM_USER        (ATTR_IDX(1) | AF | SH_INNER | NG | AP_USER | PXN)

#define NTABLES         16
static uint64_t tables[NTABLES][512] __attribute__((aligned(4096)));
static int ntables;
/* PC-relative references give physical roots before the jump high on every CPU. */
static uint64_t kl1[512] __attribute__((aligned(4096)));
static uint64_t boot_l1[512] __attribute__((aligned(4096)));
static uint64_t empty_l1[512] __attribute__((aligned(4096)));

extern char __image_start[], __text_end[], __rodata_end[], __heap_start[], __heap_end[];

static void mmu_panic(const char *why, uint64_t va)
{
    kprintf("mmu: %s at %lx, halting\n", why, va);
    for (;;) __asm__ volatile("wfe");
}

/* ------------------------------------------------------------ kernel half */

static uint64_t *new_table(uint64_t va)
{
    if (ntables == NTABLES)
        mmu_panic("out of kernel page tables", va);
    return tables[ntables++];           /* .bss, already zero */
}

static uint64_t *next_level(uint64_t *entry, uint64_t va)
{
    if (!*entry)
        *entry = V2P(new_table(va)) | DESC_TABLE;
    else if ((*entry & 3) != DESC_TABLE)
        mmu_panic("mapping overlaps a block", va);
    return P2V(*entry & ADDR_MASK);
}

/* Map [va, va + size) to pa with the largest blocks that fit. */
static void map(uint64_t *l1, uint64_t va, uint64_t pa, uint64_t size, uint64_t attr,
                int pages_only)
{
    uint64_t end = va + size;
    for (; va < end; ) {
        uint64_t *e1 = &l1[(va >> 30) & 511], step;
        if (!pages_only && !*e1 && !((va | pa) & (GB - 1)) && end - va >= GB) {
            *e1 = pa | attr | DESC_BLOCK;
            step = GB;
        } else {
            uint64_t *e2 = &next_level(e1, va)[(va >> 21) & 511];
            if (!pages_only && !*e2 && !((va | pa) & (MB2 - 1)) && end - va >= MB2) {
                *e2 = pa | attr | DESC_BLOCK;
                step = MB2;
            } else {
                next_level(e2, va)[(va >> 12) & 511] = pa | attr | DESC_PAGE;
                step = PAGE_SIZE;
            }
        }
        va += step;
        pa += step;
    }
}

static int mapped(uint64_t *l1, uint64_t va)
{
    uint64_t e = l1[(va >> 30) & 511];
    if ((e & 3) != DESC_TABLE)
        return (int)(e & 1);
    e = ((uint64_t *)P2V(e & ADDR_MASK))[(va >> 21) & 511];
    if ((e & 3) != DESC_TABLE)
        return (int)(e & 1);
    return (int)(((uint64_t *)P2V(e & ADDR_MASK))[(va >> 12) & 511] & 1);
}

static void map_device(uint64_t pa)
{
    pa &= ~(MB2 - 1);
    if (!mapped(kl1, KERNEL_BASE + pa))
        map(kl1, KERNEL_BASE + pa, pa, MB2, MEM_DEVICE, 0);
}

/* RAM above what mmu_init() mapped, found in the device tree: into the
 * kernel's half, whole GiB as one block each. Before the other CPUs start. */
void mmu_map_ram(uint64_t pa, uint64_t size)
{
    uint64_t end = pa + size;
    pa = (pa + MB2 - 1) & ~(MB2 - 1);
    end &= ~(MB2 - 1);
    while (pa < end) {
        uint64_t *e1 = &kl1[((KERNEL_BASE + pa) >> 30) & 511];
        if (!(pa & (GB - 1)) && end - pa >= GB && !*e1) {
            *e1 = pa | MEM_RW | DESC_BLOCK;
            pa += GB;
        } else {
            uint64_t step = GB - (pa & (GB - 1));
            if (step > end - pa)
                step = end - pa;
            map(kl1, KERNEL_BASE + pa, pa, step, MEM_RW, 0);
            pa += step;
        }
    }
    __asm__ volatile("dsb ishst; isb");
}

int mmu_tables_used(void) { return ntables + 3; }  /* includes the three roots */

/* Called from boot.S with the MMU off. Everything here is physical. */
void mmu_init(void)
{
    uint64_t text = (uint64_t)__image_start, text_end = (uint64_t)__text_end;
    uint64_t ro_end = (uint64_t)__rodata_end;
    uint64_t heap = (uint64_t)__heap_start, heap_end = (uint64_t)__heap_end;
    uint64_t ram_end = RAM_BASE + RAM_SIZE;
    const uint64_t K = KERNEL_BASE;

#ifndef NO_MAP_BELOW_TEXT
    if (text > RAM_BASE)                            /* firmware data, maybe the DTB */
        map(kl1, K + RAM_BASE, RAM_BASE, text - RAM_BASE, MEM_RO, 0);
#endif
    map(kl1, K + text, text, text_end - text, MEM_RX, 0);
    map(kl1, K + text_end, text_end, ro_end - text_end, MEM_RO, 0);
    map(kl1, K + ro_end, ro_end, heap - ro_end, MEM_RW, 0);
    map(kl1, K + heap, heap, heap_end - heap, MEM_RW, 1);
    map(kl1, K + heap_end, heap_end, ram_end - heap_end, MEM_RW, 0);    /* page pool, DTB */
    map_device(UART_BASE);
    map_device(GICD_BASE);
#ifdef GICR_BASE
    for (uint64_t pa = GICR_BASE & ~(MB2 - 1); pa < GICR_BASE + GICR_SIZE; pa += MB2)
        map_device(pa);                             /* the redistributors */
#else
    map_device(GICC_BASE);
#endif

    /* One-to-one map of the GiB we are running in, until kmain drops it. */
    boot_l1[(text >> 30) & 511] = (text & ~(GB - 1)) | MEM_BOOT | DESC_BLOCK;

    kva_off = K;
    __asm__ volatile("dsb sy" ::: "memory");
}

void mmu_enable(void)
{
    uint64_t mmfr0;
    __asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(mmfr0));
    uint64_t ips = mmfr0 & 0xf;                     /* physical address size */
    if (ips > 5) ips = 5;

    /* 0: device nGnRE, 1: normal write-back, 2: normal uncached (DMA) */
    uint64_t mair = 0x04 | (0xffUL << 8) | (0x44UL << 16);
    uint64_t tcr = 25 | (1UL << 8) | (1UL << 10) | (3UL << 12)              /* TTBR0: 39 bits */
                 | (25UL << 16) | (1UL << 24) | (1UL << 26) | (3UL << 28)   /* TTBR1: 39 bits */
                 | (2UL << 30)                                              /* TG1: 4 KiB */
                 | (ips << 32);
    __asm__ volatile("msr mair_el1, %0" :: "r"(mair));
    __asm__ volatile("msr tcr_el1, %0" :: "r"(tcr));
    __asm__ volatile("msr ttbr1_el1, %0" :: "r"(kl1));
    __asm__ volatile("dsb ishst; msr ttbr0_el1, %0" :: "r"(boot_l1));
    __asm__ volatile("isb; tlbi vmalle1; dsb nsh; isb");

    uint64_t sctlr;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    sctlr |= (1UL << 0) | (1UL << 2) | (1UL << 12); /* MMU, data cache, instruction cache */
    sctlr |= 1UL << 26;                             /* UCI: EL0 may clean and invalidate its own cache lines (drivers with cached DMA buffers) */
    __asm__ volatile("msr sctlr_el1, %0; isb" :: "r"(sctlr) : "memory");
}

static void load_ttbr0(uint64_t pa)
{
    if (pa == this_cpu()->ttbr0)
        return;
    __asm__ volatile("dsb ishst; msr ttbr0_el1, %0; isb; tlbi vmalle1; dsb nsh; isb" :: "r"(pa) : "memory");
    this_cpu()->ttbr0 = pa;
}

/* Called from kmain, now running high: drop the one-to-one boot mapping. */
void mmu_drop_identity(void)
{
    load_ttbr0(V2P(empty_l1));
}

/* Lower half of `p`, or the empty one for kernel threads (p == NULL). */
void mmu_user_switch(struct process *p)
{
    load_ttbr0(p ? V2P(p->l1) : V2P(empty_l1));
}

/* The 4 KiB entry for a kernel va, whether or not it is currently valid. */
static uint64_t *page_entry(uint64_t *l1, uint64_t va)
{
    uint64_t e1 = l1[(va >> 30) & 511];
    if ((e1 & 3) != DESC_TABLE)
        return 0;
    uint64_t e2 = ((uint64_t *)P2V(e1 & ADDR_MASK))[(va >> 21) & 511];
    if ((e2 & 3) != DESC_TABLE)
        return 0;
    return &((uint64_t *)P2V(e2 & ADDR_MASK))[(va >> 12) & 511];
}

/* Unmap (on = 1) or map back (on = 0) one kernel heap page. */
void mmu_guard(void *page, int on)
{
    uint64_t va = (uint64_t)page;
    uint64_t *e = page_entry(kl1, va);
    if (!e)
        mmu_panic("guard page is not a 4K mapping", va);
    *e = on ? 0 : (V2P(va) | MEM_RW | DESC_PAGE);
    __asm__ volatile("dsb ishst; tlbi vaae1is, %0; dsb ish; isb" :: "r"((va >> 12) & 0xfffffffffffUL) : "memory");
}

/* ------------------------------------------------------------ page pool */

/* Two runs of physical memory, each handed out upwards once: the low one,
 * from the end of the kernel image, and (page_init_high) the RAM above the
 * part mmu_init() mapped, on boards that have it. Single pages come from
 * the high run first, so that the low one, whose addresses fit 32 bits,
 * lasts for DMA (page_alloc_contig takes from it only). */
static struct run { uint64_t start, next, end; } pool, high;
#define pool_next pool.next
#define pool_end  pool.end
#define NHOLES 32
static struct { uint64_t start, end; } holes[NHOLES];   /* inside a run but not ours: the device tree,
                                                           what the firmware keeps, gaps between banks */
static int nholes;
static void *pool_free;                 /* freed pages, linked through their first word */
static size_t pool_nfree, pool_total;

static void recount(void)
{
    uint64_t pages = (pool.end - pool.start) / PAGE_SIZE + (high.end - high.start) / PAGE_SIZE;
    for (int i = 0; i < nholes; i++)
        for (int r = 0; r < 2; r++) {
            const struct run *run = r ? &high : &pool;
            const uint64_t from = holes[i].start > run->start ? holes[i].start : run->start;
            const uint64_t to = holes[i].end < run->end ? holes[i].end : run->end;
            if (from < to)
                pages -= (to - from) / PAGE_SIZE;
        }
    pool_nfree = pool_total = pages;
}

void page_init(uint64_t start, uint64_t end)
{
    pool.start = pool.next = (start + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    pool.end = end & ~(PAGE_SIZE - 1);
    high.start = high.next = high.end = 0;
    nholes = 0;
    recount();
}

/* The second run. The caller has mapped it (mmu_map_ram). */
void page_init_high(uint64_t start, uint64_t end)
{
    high.start = high.next = (start + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    high.end = end & ~(PAGE_SIZE - 1);
    recount();
}

/* Keep [start, end) out of the pool: something the firmware left in RAM,
 * or not RAM at all. Only before the first allocation. Ranges that touch
 * become one; when there are more than NHOLES, the run the range is in
 * ends at it. */
void page_reserve(uint64_t start, uint64_t end)
{
    start &= ~(PAGE_SIZE - 1);
    end = (end + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    if (start >= end)
        return;
    for (int i = 0; i < nholes; i++)
        if (start <= holes[i].end && end >= holes[i].start) {
            start = holes[i].start < start ? holes[i].start : start;
            end = holes[i].end > end ? holes[i].end : end;
            holes[i] = holes[--nholes];
            i = -1;                             /* the larger range may touch others */
        }
    if (nholes < NHOLES) {
        holes[nholes].start = start;
        holes[nholes].end = end;
        nholes++;
    } else {
        if (start >= pool.start && start < pool.end) pool.end = start;
        if (start >= high.start && start < high.end) high.end = start;
    }
    recount();
}

/* The never-used part of a run jumps over the holes. */
static void skip_hole(struct run *run, uint64_t bytes)
{
    for (int i = 0; i < nholes; i++)
        if (run->next < holes[i].end && run->next + bytes > holes[i].start) {
            run->next = holes[i].end;
            i = -1;
        }
}

size_t page_total_count(void)
{
    return pool_total;
}

void *page_alloc(void)                  /* zeroed, kernel virtual address */
{
    void *p;
    if (pool_free) {
        p = pool_free;
        pool_free = *(void **)p;
    } else if (skip_hole(&high, PAGE_SIZE), high.next < high.end) {
        p = P2V(high.next);
        high.next += PAGE_SIZE;
    } else if (skip_hole(&pool, PAGE_SIZE), pool_next < pool_end) {
        p = P2V(pool_next);
        pool_next += PAGE_SIZE;
    } else {
        return 0;
    }
    pool_nfree--;
    memset(p, 0, PAGE_SIZE);
    return p;
}

/* Runs of contiguous pages that a driver gave back with nsk_dma_free():
 * kept as runs, so that the next page_alloc_contig() can have them again
 * (single freed pages are in no order and are of no use to it). */
#define NEXTENTS 128
static struct { uint64_t pa; size_t pages; } extents[NEXTENTS];

void page_free(void *p);

void page_free_contig(void *mem, size_t pages)
{
    uint64_t pa = V2P(mem);
    int slot = -1;
    pool_nfree += pages;
    for (int again = 1; again;) {               /* join it with the runs it touches */
        again = 0;
        for (int i = 0; i < NEXTENTS; i++) {
            if (!extents[i].pages)
                continue;
            if (extents[i].pa + extents[i].pages * PAGE_SIZE == pa) {
                pa = extents[i].pa;
            } else if (pa + pages * PAGE_SIZE != extents[i].pa) {
                continue;
            }
            pages += extents[i].pages;
            extents[i].pages = 0;
            again = 1;
        }
    }
    for (int i = 0; i < NEXTENTS && slot < 0; i++)
        if (!extents[i].pages)
            slot = i;
    if (slot < 0) {                             /* no room to remember it: single pages then */
        pool_nfree -= pages;
        for (size_t i = 0; i < pages; i++)
            page_free((uint8_t *)P2V(pa) + i * PAGE_SIZE);
        return;
    }
    extents[slot].pa = pa;
    extents[slot].pages = pages;
}

/* `pages` physically contiguous pages, zeroed and flushed out of the data
 * cache: a run given back before, or never-used memory. So this can fail
 * while single pages are still available. */
void *page_alloc_contig(size_t pages)
{
    uint64_t bytes = pages * PAGE_SIZE;
    uint8_t *p = 0;
    if (!pages)
        return 0;
    for (int i = 0; i < NEXTENTS && !p; i++)
        if (extents[i].pages >= pages) {
            p = P2V(extents[i].pa);
            extents[i].pa += bytes;
            extents[i].pages -= pages;
        }
    if (!p) {
        skip_hole(&pool, bytes);        /* (the pages before the hole are then not used) */
        if (pool_next >= pool_end || pool_end - pool_next < bytes)
            return 0;
        p = P2V(pool_next);
        pool_next += bytes;
    }
    pool_nfree -= pages;
    memset(p, 0, bytes);
    for (uint64_t off = 0; off < bytes; off += 64)
        __asm__ volatile("dc civac, %0" :: "r"(p + off));
    __asm__ volatile("dsb sy");
    return p;
}

void page_free(void *p)
{
    *(void **)p = pool_free;
    pool_free = p;
    pool_nfree++;
}

size_t page_free_count(void) { return pool_nfree; }

/* ------------------------------------------------------------ user half */

static uint64_t *user_next(uint64_t *entry, int alloc)
{
    if (!(*entry & 1)) {
        void *t = alloc ? page_alloc() : 0;
        if (!t)
            return 0;
        __asm__ volatile("dsb ishst" ::: "memory");    /* publish the zeroed child first */
        *entry = V2P(t) | DESC_TABLE;
    }
    return P2V(*entry & ADDR_MASK);
}

static uint64_t *user_pte(struct process *p, uint64_t va, int alloc)
{
    if (va >= USER_LIMIT)
        return 0;
    uint64_t *l2 = user_next(&p->l1[(va >> 30) & 511], alloc);
    uint64_t *l3 = l2 ? user_next(&l2[(va >> 21) & 511], alloc) : 0;
    return l3 ? &l3[(va >> 12) & 511] : 0;
}

/* Map one page (kernel virtual address `page`, from page_alloc) at va. */
int mmu_user_map(struct process *p, uint64_t va, void *page, int writable, int executable)
{
    uint64_t *e = user_pte(p, va, 1);
    if (!e)
        return -ENOMEM;
    if (*e & 1)
        return -EINVAL;                 /* already mapped */
    *e = V2P(page) | MEM_USER | (writable ? 0 : AP_RO) | (executable ? 0 : UXN) | DESC_PAGE;
    __asm__ volatile("dsb ishst" ::: "memory");
    return 0;
}

/* Map one page of device registers at va: device memory, EL0 read/write. */
int mmu_user_map_device(struct process *p, uint64_t va, uint64_t pa)
{
    uint64_t *e = user_pte(p, va, 1);
    if (!e)
        return -ENOMEM;
    if (*e & 1)
        return -EINVAL;
    *e = pa | ATTR_IDX(0) | AF | NG | AP_USER | PXN | UXN | SW_DEVICE | DESC_PAGE;
    __asm__ volatile("dsb ishst" ::: "memory");
    return 0;
}

/* Map one page of the RAM set aside for the board's other processors (the
 * board header's SHARED_MEM range) at va: ordinary memory, uncached, never
 * a page from the pool, so it is not freed with the process. */
int mmu_user_map_shared(struct process *p, uint64_t va, uint64_t pa)
{
    uint64_t *e = user_pte(p, va, 1);
    if (!e)
        return -ENOMEM;
    if (*e & 1)
        return -EINVAL;
    *e = pa | ATTR_IDX(2) | AF | SH_INNER | NG | AP_USER | PXN | UXN | SW_DEVICE | DESC_PAGE;
    __asm__ volatile("dsb ishst" ::: "memory");
    return 0;
}

/* Map one page of DMA memory at va: ordinary RAM, but uncached, so that
 * the device and the driver always see the same bytes. The kernel never
 * touches it through its own (cached) mapping while it is mapped here. */
int mmu_user_map_dma(struct process *p, uint64_t va, void *page, int cached)
{
    uint64_t *e = user_pte(p, va, 1);
    if (!e)
        return -ENOMEM;
    if (*e & 1)
        return -EINVAL;
    *e = V2P(page) | ATTR_IDX(cached ? 1 : 2) | AF | SH_INNER | NG | AP_USER | PXN | UXN | SW_DMA | DESC_PAGE;
    __asm__ volatile("dsb ishst" ::: "memory");
    return 0;
}

/* Kernel pointer for a user address, or NULL if EL0 may not access it.
 * Device mappings are never touched by the kernel on a process's behalf. */
void *mmu_user_ptr(struct process *p, uint64_t va, int write)
{
    uint64_t *e = user_pte(p, va, 0);
    if (!e || !(*e & 1) || !(*e & AP_USER) || (*e & (SW_DEVICE | SW_DMA)) ||
        (write && (*e & AP_RO)))
        return 0;
    return (uint8_t *)P2V(*e & ADDR_MASK) + (va & (PAGE_SIZE - 1));
}

/* Unmap and free `pages` pages starting at va (a thread's stack). */
void mmu_user_unmap(struct process *p, uint64_t va, size_t pages)
{
    for (; pages; pages--, va += PAGE_SIZE) {
        uint64_t *e = user_pte(p, va, 0);
        if (e && (*e & 1)) {
            uint64_t old = *e;
            *e = 0;
            /* No CPU may use the old translation once the page enters the pool. */
            __asm__ volatile("dsb ishst; tlbi vaae1is, %0; dsb ish; isb"
                             :: "r"(va >> 12) : "memory");
            if (!(old & (SW_DEVICE | SW_DMA)))  /* DMA memory: see mmu_user_destroy() */
                page_free(P2V(old & ADDR_MASK));
        }
    }
}

/* Take DMA memory out of a process again: `pages` pages at va that were
 * mapped by one mmu_user_map_dma() run, so they are contiguous. Returns the
 * first page (kernel address), or NULL if that is not what is there, and
 * then nothing is changed. */
void *mmu_user_unmap_dma(struct process *p, uint64_t va, size_t pages)
{
    uint64_t first = 0;
    for (size_t i = 0; i < pages; i++) {
        uint64_t *e = user_pte(p, va + i * PAGE_SIZE, 0);
        if (!e || !(*e & 1) || !(*e & SW_DMA))
            return 0;
        if (i == 0)
            first = *e & ADDR_MASK;
        else if ((*e & ADDR_MASK) != first + i * PAGE_SIZE)
            return 0;
    }
    for (size_t i = 0; i < pages; i++) {
        uint64_t a = va + i * PAGE_SIZE;
        *user_pte(p, a, 0) = 0;
        __asm__ volatile("dsb ishst; tlbi vaae1is, %0; dsb ish; isb" :: "r"(a >> 12) : "memory");
    }
    return P2V(first);
}

/* The first mapped page of ordinary memory at or after va, or ~0 if there
 * is none: how a dumper finds what a process has. */
uint64_t mmu_user_next(struct process *p, uint64_t va)
{
    for (uint64_t i = (va >> 30) & 511; i < 512; i++, va = i << 30) {
        if (!(p->l1[i] & 1))
            continue;
        uint64_t *l2 = P2V(p->l1[i] & ADDR_MASK);
        for (uint64_t j = (va >> 21) & 511; j < 512; j++, va = i << 30 | j << 21) {
            if (!(l2[j] & 1))
                continue;
            uint64_t *l3 = P2V(l2[j] & ADDR_MASK);
            for (uint64_t k = (va >> 12) & 511; k < 512; k++)
                if ((l3[k] & 1) && !(l3[k] & (SW_DEVICE | SW_DMA)))
                    return i << 30 | j << 21 | k << 12;
        }
    }
    return ~0UL;
}

/* Free every page and table of a process's lower half.
 *
 * DMA memory is not freed. Its device may still be using it: a driver that
 * is killed, or that ends without stopping its controller, leaves a USB or
 * Ethernet controller writing into those pages. Back in the pool they would
 * be handed to another process or to the kernel and be overwritten there
 * (this froze the ROCK 5B when a running camera driver was slain). So they
 * are lost until the next boot: a few MB per driver start. A driver that
 * has stopped its device gives them back itself: nsk_dma_free(). */
void mmu_user_destroy(struct process *p)
{
    if (this_cpu()->ttbr0 == V2P(p->l1))
        mmu_user_switch(0);
    for (int i = 0; i < 512; i++) {
        if (!(p->l1[i] & 1))
            continue;
        uint64_t *l2 = P2V(p->l1[i] & ADDR_MASK);
        for (int j = 0; j < 512; j++) {
            if (!(l2[j] & 1))
                continue;
            uint64_t *l3 = P2V(l2[j] & ADDR_MASK);
            for (int k = 0; k < 512; k++)
                if ((l3[k] & 1) && !(l3[k] & (SW_DEVICE | SW_DMA)))
                    page_free(P2V(l3[k] & ADDR_MASK));
            page_free(l3);
        }
        page_free(l2);
    }
    page_free(p->l1);
    p->l1 = 0;
}

/* Instructions were written to [p, p + len) as data. Push them out of the
 * data cache to where instruction fetches look; mmu_flush_icache() then
 * drops whatever the instruction cache held for those addresses. Without
 * this a real Cortex-A72 can fetch the page's old contents (QEMU has no
 * caches, so it never showed). */
void mmu_sync_code(void *p, size_t len)
{
    for (uint64_t a = (uint64_t)p & ~63UL; a < (uint64_t)p + len; a += 64)
        __asm__ volatile("dc cvau, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb ish" ::: "memory");
}

/* New instructions were written through the kernel's view of user pages. */
void mmu_flush_icache(void)
{
    __asm__ volatile("ic ialluis; dsb ish; isb" ::: "memory");
}
