/*
 * Processes: an address space (lower half) and the EL0 threads running in
 * it. Programs are static ELF64 executables read from the image filesystem.
 *
 * In QNX the process manager is the "proc" half of procnto and is reached
 * by messages; here it is a kernel call (nsk_run) until there is a path
 * manager to send those messages to.
 *
 * The ELF loader is our own: about a hundred lines for static, non-PIE
 * executables. The structures follow the ELF-64 specification.
 */
#include "kernel.h"

#define ALIGN_UP(x, a)   (((x) + (a) - 1) & ~((uint64_t)(a) - 1))
#define ALIGN_DOWN(x, a) ((x) & ~((uint64_t)(a) - 1))

/* ------------------------------------------------------------ user memory access */

/* May EL0 code of process p access [va, va + n)? */
int proc_ok(struct process *p, uint64_t va, size_t n, int write)
{
    uint64_t end = va + n;
    if (end < va || end > USER_LIMIT)
        return 0;
    for (uint64_t a = va & ~(PAGE_SIZE - 1); a < end; a += PAGE_SIZE)
        if (!mmu_user_ptr(p, a, write))
            return 0;
    return 1;
}

/* May thread t (NULL or a kernel thread: always) access [p, p + n)? */
int user_ok(struct thread *t, const void *p, size_t n, int write)
{
    return !t || !t->proc || proc_ok(t->proc, (uint64_t)p, n, write);
}

/*
 * Copy n bytes between two address spaces; NULL means the pointer is a
 * kernel pointer. User pages are reached through the kernel's own mapping
 * of physical memory, so neither address space has to be the current one.
 * Returns 0 or -EFAULT.
 */
int xcopy_p(struct process *dp, void *dst, struct process *sp, const void *src, size_t n)
{
    uint64_t d = (uint64_t)dst, s = (uint64_t)src;

    while (n) {
        size_t chunk = n;
        void *kd = (void *)d;
        const void *ks = (const void *)s;
        if (dp) {
            size_t room = PAGE_SIZE - (d & (PAGE_SIZE - 1));
            if (chunk > room) chunk = room;
            if (!(kd = mmu_user_ptr(dp, d, 1)))
                return -EFAULT;
        }
        if (sp) {
            size_t room = PAGE_SIZE - (s & (PAGE_SIZE - 1));
            if (chunk > room) chunk = room;
            if (!(ks = mmu_user_ptr(sp, s, 0)))
                return -EFAULT;
        }
        memcpy(kd, ks, chunk);
        d += chunk; s += chunk; n -= chunk;
    }
    return 0;
}

/* The same between two threads, either of which may be a kernel thread. */
int xcopy(struct thread *dt, void *dst, struct thread *st, const void *src, size_t n)
{
    return xcopy_p(dt ? dt->proc : 0, dst, st ? st->proc : 0, src, n);
}

/* Copy a NUL-terminated string from thread t. Returns its length or -EFAULT. */
int copy_in_str(struct thread *t, char *dst, const char *src, size_t max)
{
    for (size_t i = 0; i < max; i++) {
        if (xcopy(0, dst + i, t, src + i, 1))
            return -EFAULT;
        if (!dst[i])
            return (int)i;
    }
    dst[max - 1] = 0;
    return (int)max - 1;
}

/* ------------------------------------------------------------ ELF */

struct elf64_ehdr {
    uint8_t  e_ident[16];
    uint16_t e_type, e_machine;
    uint32_t e_version;
    uint64_t e_entry, e_phoff, e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
};

struct elf64_phdr {
    uint32_t p_type, p_flags;
    uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align;
};

#define ET_EXEC     2
#define EM_AARCH64  183
#define PT_LOAD     1
#define PT_TLS      7
#define PF_X        1
#define PF_W        2

static int load_segment(struct process *p, const struct elf64_phdr *ph,
                        const uint8_t *file, size_t file_size)
{
    uint64_t start = ph->p_vaddr, fend = start + ph->p_filesz, mend = start + ph->p_memsz;

    if (ph->p_filesz > ph->p_memsz || ph->p_offset > file_size ||
        ph->p_filesz > file_size - ph->p_offset ||
        start < PAGE_SIZE || mend < start ||
        mend > USER_STACK_TOP - USER_STACK_SLOTS * USER_STACK_SPACING)
        return -ENOEXEC;

    for (uint64_t va = start & ~(PAGE_SIZE - 1); va < mend; va += PAGE_SIZE) {
        /* Linkers may put two segments with the same permissions on one
         * page (data, then bss after the TLS image): reuse that page. */
        uint8_t *page = mmu_user_ptr(p, va, 0);
        int shared = page != 0;
        if (shared) {
            if (!(ph->p_flags & PF_W) != !mmu_user_ptr(p, va, 1))
                return -ENOEXEC;
        } else if (!(page = page_alloc())) {
            return -ENOMEM;
        }
        uint64_t lo = va > start ? va : start;
        uint64_t hi = va + PAGE_SIZE < fend ? va + PAGE_SIZE : fend;
        if (hi > lo)
            memcpy(page + (lo - va), file + ph->p_offset + (lo - start), hi - lo);
        if (ph->p_flags & PF_X)
            mmu_sync_code(page, PAGE_SIZE);
        if (shared)
            continue;
        int r = mmu_user_map(p, va, page, ph->p_flags & PF_W, ph->p_flags & PF_X);
        if (r) {
            page_free(page);
            return r;
        }
    }
    return 0;
}

/* ------------------------------------------------------------ threads */

/*
 * Create an EL0 thread in process p. As in QNX, the kernel provides the
 * stack (unless the caller passes one) and builds the thread's TLS at its
 * top:
 *
 *   stack top
 *     struct _thread_local_storage      errno, tid, pid, ...
 *     __thread variables                copy of the program's PT_TLS image
 *     16-byte TCB  <- TPIDR_EL0         first word points at the struct above
 *     ... stack grows down from here
 *   stack base; below it nothing is mapped
 */
int proc_thread_create(struct process *p, uint64_t entry, long arg0, long arg1,
                       const struct _thread_attr *at, int def_prio, int def_policy,
                       const char *name)
{
    struct uthread_args a = { 0 };
    a.entry = entry;
    a.arg0 = arg0;
    a.arg1 = arg1;
    a.lr = at ? (uint64_t)at->__exitfunc : 0;
    a.prio = at && at->__param.sched_priority ? at->__param.sched_priority : def_prio;
    a.policy = at && at->__policy ? at->__policy : def_policy;
    a.name = name;
    a.slot = -1;
    a.fpu = at && (at->__flags & NSK_THREAD_FPU);
    a.detached = at && (at->__flags & PTHREAD_CREATE_DETACHED);
    a.stack_size = ALIGN_UP(at && at->__stacksize ? at->__stacksize : USER_STACK_SIZE, PAGE_SIZE);

    if (a.prio < 1 || a.prio >= NPRIO || (a.policy != SCHED_FIFO && a.policy != SCHED_RR) ||
        entry >= USER_LIMIT || a.stack_size > USER_STACK_MAX)
        return -EINVAL;

    if (at && at->__stackaddr) {                    /* caller-supplied stack */
        a.stack = (uint64_t)at->__stackaddr;
        a.stack_size = at->__stacksize & ~15UL;
        if ((a.stack & 15) || a.stack_size < MIN_STACK || !proc_ok(p, a.stack, a.stack_size, 1))
            return -EINVAL;
    } else {
        for (int i = 0; i < USER_STACK_SLOTS && a.slot < 0; i++)
            if (!(p->stack_slots & (1u << i)))
                a.slot = i;
        if (a.slot < 0)
            return -EAGAIN;
        a.stack = USER_STACK_TOP - (uint64_t)a.slot * USER_STACK_SPACING - a.stack_size;
        for (size_t off = 0; off < a.stack_size; off += PAGE_SIZE) {
            void *page = page_alloc();
            if (!page || mmu_user_map(p, a.stack + off, page, 1, 0)) {
                if (page) page_free(page);
                mmu_user_unmap(p, a.stack, a.stack_size / PAGE_SIZE);
                return -ENOMEM;
            }
        }
        p->stack_slots |= 1u << a.slot;
    }

    uint64_t top = a.stack + a.stack_size;
    uint64_t align = p->tls_align > 16 ? p->tls_align : 16;
    uint64_t tls_va = ALIGN_DOWN(top - sizeof(struct _thread_local_storage), 16);
    uint64_t tls_off = ALIGN_UP(16, p->tls_align ? p->tls_align : 1);   /* local-exec ABI */
    a.tp = ALIGN_DOWN(tls_va - tls_off - p->tls_memsz, align);
    a.sp = a.tp;

    int r = a.tp < a.stack + MIN_STACK / 2 ? -EINVAL : 0;
    static const uint8_t zeros[64];
    for (uint64_t va = a.tp; va < top && !r; va += sizeof(zeros))       /* tbss, TCB, padding */
        r = xcopy_p(p, (void *)va, 0, zeros, top - va < sizeof(zeros) ? top - va : sizeof(zeros));
    if (!r && p->tls_filesz)
        r = xcopy_p(p, (void *)(a.tp + tls_off), p, (const void *)p->tls_vaddr, p->tls_filesz);
    if (!r)
        r = xcopy_p(p, (void *)a.tp, 0, &tls_va, sizeof(tls_va));

    int tid = r ? r : uthread_create(p, &a);
    if (tid > 0) {
        struct _thread_local_storage tls = { 0 };
        tls.__exitfunc = at ? at->__exitfunc : 0;
        tls.__arg = (void *)arg0;
        tls.__errptr = (int *)(tls_va + offsetof(struct _thread_local_storage, __errval));
        tls.__pid = p->pid;
        tls.__tid = tid;
        tls.__stackaddr = (void *)a.stack;
        xcopy_p(p, (void *)tls_va, 0, &tls, sizeof(tls));               /* range checked above */
        return tid;
    }
    if (a.slot >= 0) {
        mmu_user_unmap(p, a.stack, a.stack_size / PAGE_SIZE);
        p->stack_slots &= ~(1u << a.slot);
    }
    return tid;
}

/* ------------------------------------------------------------ processes */

static struct process procs[MAX_PROCS];
static int next_pid = 1;

struct process *proc_by_pid(int pid)
{
    for (int i = 0; i < MAX_PROCS; i++)
        if (procs[i].used && procs[i].pid == pid)
            return &procs[i];
    return 0;
}

static void proc_destroy(struct process *p)
{
    trace_proc_end((uint32_t)p->pid);
    mmu_user_destroy(p);
    p->used = 0;
}

/* A thread of p has ended. Its stack goes back; so does the whole process
 * when that was the last thread. Returns whether the process lives on. */
int proc_thread_gone(struct process *p, uint64_t stack, size_t size, int slot)
{
    if (--p->nthreads == 0) {
        proc_destroy(p);
        return 0;
    }
    if (slot >= 0) {
        mmu_user_unmap(p, stack, size / PAGE_SIZE);
        p->stack_slots &= ~(1u << slot);
    }
    return 1;
}

/* mmap_device_memory: map `len` bytes of device registers at physical
 * address pa into a privileged process. Returns the user address. */
long proc_mmap_device(struct process *p, uint64_t pa, size_t len)
{
    if (!p || !p->io)
        return -EPERM;
    uint64_t first = ALIGN_DOWN(pa, PAGE_SIZE), end = ALIGN_UP(pa + len, PAGE_SIZE);
    if (!len || len > (16UL << 20) || end <= first)
        return -EINVAL;
    /* Memory is not a device. But the top of the Raspberry Pi's first GiB is
     * the VideoCore's, not ours (the page pool ends below it), and in it is
     * the framebuffer the firmware hands out: that may be mapped. */
#ifdef VC_MEM_BASE
    uint64_t ours_end = VC_MEM_BASE;
#else
    uint64_t ours_end = RAM_BASE + RAM_SIZE;
#endif
    int shared = 0;
#ifdef SHARED_MEM_BASE
    /* RAM the board keeps out of the pool for its other processors (their
     * firmware and the memory they share with us): mapped as memory. */
    shared = first >= SHARED_MEM_BASE && end <= SHARED_MEM_END;
#endif
    if (!shared && first < ours_end && end > RAM_BASE)
        return -EINVAL;
    uint64_t va = p->dev_next;
    for (uint64_t off = 0; off < end - first; off += PAGE_SIZE) {
        int r = shared ? mmu_user_map_shared(p, va + off, first + off)
                       : mmu_user_map_device(p, va + off, first + off);
        if (r)
            return r;
    }
    p->dev_next = va + (end - first) + PAGE_SIZE;   /* a hole between mappings */
    return (long)(va + (pa - first));
}

/* mmap(MAP_ANON): `len` bytes of zeroed, private memory for a process.
 * Pages are allocated at once, not on first touch. Addresses are handed
 * out upwards and not reused; with 39-bit addresses that lasts. With `exec`
 * (PROT_EXEC) EL0 may also run code there: a program that loads code at run
 * time (user/solib) writes it and then cleans the caches itself. */
long proc_mmap_anon(struct process *p, size_t len, int exec)
{
    size_t pages = ALIGN_UP(len, PAGE_SIZE) / PAGE_SIZE;
    if (!p || !len || pages > (256UL << 20) / PAGE_SIZE)
        return -EINVAL;
    if (page_free_count() < pages + 16)             /* keep some for page tables */
        return -ENOMEM;
    uint64_t va = p->mmap_next;
    for (size_t i = 0; i < pages; i++) {
        void *page = page_alloc();
        if (!page || mmu_user_map(p, va + i * PAGE_SIZE, page, 1, exec)) {
            if (page) page_free(page);
            mmu_user_unmap(p, va, i);
            return -ENOMEM;
        }
    }
    p->mmap_next = va + pages * PAGE_SIZE + PAGE_SIZE;      /* an unmapped page in between */
    return (long)va;
}

/* munmap(): give anonymous memory back. Whole pages inside the mmap area. */
long proc_munmap(struct process *p, uint64_t va, size_t len)
{
    uint64_t end = va + ALIGN_UP(len, PAGE_SIZE);
    if (!p || !len || (va & (PAGE_SIZE - 1)) || end < va ||
        va < USER_MMAP_BASE || end > p->mmap_next)
        return -EINVAL;
    mmu_user_unmap(p, va, (end - va) / PAGE_SIZE);
    return 0;
}

/* DMA memory for a driver: physically contiguous, uncached, with its
 * physical address reported so it can be given to the device. (QNX:
 * mmap() with MAP_PHYS | MAP_ANON, then mem_offset().) */
#define DMA_MAX_PAGES 16384                 /* one allocation: 64 MiB (a model's weights for the NPU) */
long proc_mmap_dma(struct process *p, size_t len, uint64_t *phys, int cached)
{
    if (!p || !p->io)
        return -EPERM;
    size_t pages = ALIGN_UP(len, PAGE_SIZE) / PAGE_SIZE;
    if (!len || pages > DMA_MAX_PAGES)
        return -EINVAL;
    uint8_t *mem = page_alloc_contig(pages);
    if (!mem)
        return -ENOMEM;
    uint64_t va = p->dev_next;
    for (size_t i = 0; i < pages; i++) {
        int r = mmu_user_map_dma(p, va + i * PAGE_SIZE, mem + i * PAGE_SIZE, cached);
        if (r) {                                    /* out of page-table memory */
            for (size_t j = i; j < pages; j++)      /* the mapped part goes with the process */
                page_free(mem + j * PAGE_SIZE);
            return r;
        }
    }
    p->dev_next = va + pages * PAGE_SIZE + PAGE_SIZE;
    *phys = V2P(mem);
    return (long)va;
}

/* Give DMA memory back: the whole of one proc_mmap_dma() allocation, which
 * the driver's device must no longer be using. */
long proc_munmap_dma(struct process *p, uint64_t va, size_t len)
{
    size_t pages = ALIGN_UP(len, PAGE_SIZE) / PAGE_SIZE;
    if (!p || !p->io)
        return -EPERM;
    if (!len || pages > DMA_MAX_PAGES || (va & (PAGE_SIZE - 1)) || va < USER_DEV_BASE || va + pages * PAGE_SIZE > p->dev_next)
        return -EINVAL;
    void *mem = mmu_user_unmap_dma(p, va, pages);
    if (!mem)
        return -EINVAL;
    page_free_contig(mem, pages);
    return 0;
}

/* The program's path: a command line up to its first space. */
static int cmdline_path(const char *cmdline, char *path, size_t size)
{
    size_t n = 0;
    while (cmdline[n] && cmdline[n] != ' ' && n < size - 1) {
        path[n] = cmdline[n];
        n++;
    }
    path[n] = 0;
    return cmdline[n] && cmdline[n] != ' ' ? -1 : 0;        /* -1: longer than a path may be */
}

/* Start a program in a new process. `cmdline` is the program's path in the
 * image filesystem and, after a space, arguments if any: the process can
 * ask for the whole line (nsk_cmdline). Returns its pid. */
int proc_spawn(const char *cmdline, long arg0, long arg1, int io, const char *stdio)
{
    struct ifs_entry f;
    char path[64];
    if (cmdline_path(cmdline, path, sizeof(path)))
        return -ENOENT;
    if (ifs_lookup(path, &f) || !S_ISREG(f.mode))
        return -ENOENT;
    return proc_spawn_image(f.data, f.size, cmdline, arg0, arg1, io, stdio);
}

/* The same from an ELF image anywhere in kernel memory: the image
 * filesystem, or a copy of a file a program read from the SD card. */
int proc_spawn_image(const uint8_t *image, size_t image_size, const char *cmdline, long arg0, long arg1,
                     int io, const char *stdio)
{
    char path[64];
    cmdline_path(cmdline, path, sizeof(path));      /* too long: the name is cut, no more */
    struct { const uint8_t *data; size_t size; } f = { image, image_size };
    struct elf64_ehdr eh;

    if (f.size < sizeof(eh))
        return -ENOEXEC;
    memcpy(&eh, f.data, sizeof(eh));
    if (memcmp(eh.e_ident, "\177ELF", 4) || eh.e_ident[4] != 2 /* 64-bit */ ||
        eh.e_ident[5] != 1 /* little endian */ || eh.e_type != ET_EXEC ||
        eh.e_machine != EM_AARCH64 || eh.e_phentsize != sizeof(struct elf64_phdr) ||
        eh.e_phoff > f.size || eh.e_phnum > (f.size - eh.e_phoff) / sizeof(struct elf64_phdr))
        return -ENOEXEC;

    struct process *p = 0;
    for (int i = 0; i < MAX_PROCS && !p; i++)
        if (!procs[i].used)
            p = &procs[i];
    if (!p)
        return -EAGAIN;
    memset(p, 0, sizeof(*p));
    if (!(p->l1 = page_alloc()))
        return -ENOMEM;
    p->used = 1;
    p->pid = next_pid++;
    p->io = io;
    for (size_t i = 0; i < NAME_LEN - 1 && stdio[i]; i++)
        p->stdio[i] = stdio[i];
    for (size_t i = 0; i < CMDLINE_LEN - 1 && cmdline[i]; i++)
        p->cmdline[i] = cmdline[i];
    p->dev_next = USER_DEV_BASE;
    p->mmap_next = USER_MMAP_BASE;

    int r = 0;
    for (int i = 0; i < eh.e_phnum && !r; i++) {
        struct elf64_phdr ph;
        memcpy(&ph, f.data + eh.e_phoff + (size_t)i * sizeof(ph), sizeof(ph));
        if (ph.p_type == PT_LOAD) {
            r = load_segment(p, &ph, f.data, f.size);
        } else if (ph.p_type == PT_TLS) {
            /* lies inside a PT_LOAD segment; remembered for every new thread */
            if (ph.p_filesz > ph.p_memsz || ph.p_memsz > 16 * PAGE_SIZE ||
                (ph.p_align & (ph.p_align - 1)) || ph.p_align > PAGE_SIZE)
                r = -ENOEXEC;
            p->tls_vaddr = ph.p_vaddr;
            p->tls_filesz = ph.p_filesz;
            p->tls_memsz = ph.p_memsz;
            p->tls_align = ph.p_align;
        }
    }
    if (!r && p->tls_filesz && !proc_ok(p, p->tls_vaddr, p->tls_filesz, 0))
        r = -ENOEXEC;
    mmu_flush_icache();

    const char *name = path;
    for (const char *c = path; *c; c++)
        if (*c == '/')
            name = c + 1;
    for (size_t i = 0; i < THREAD_NAME_LEN - 1 && name[i]; i++)
        p->name[i] = name[i];
    if (!r) {
        r = proc_thread_create(p, eh.e_entry, arg0, arg1, 0, 10, SCHED_RR, name);
        if (r > 0)
            return p->pid;
    }
    proc_destroy(p);
    return r;
}
