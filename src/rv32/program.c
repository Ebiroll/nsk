/*
 * Programs: ELF files that run as a process of their own. A process has
 * threads, channels, timers and memory, and they all go when it ends.
 * There is no memory protection: a program shares the address space and
 * the privilege of the kernel.
 *
 * Programs are linked for a fixed address at the start of PSRAM, so one
 * runs at a time and a debugger needs no load address. The network process
 * has a place of its own after it: see net.c.
 */
#include "kernel.h"

struct elf {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version, entry, phoff, shoff, flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};
struct segment {
    uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align;
};
enum { LOAD = 1, TLS = 7, EXECUTABLE = 2, RISCV = 243, FLOAT_ABI = 6 };

#define STACK 0x10000u      /* of the main thread, at the end of the program area */
#define PROGRAM_DIR "/proc/boot/"

enum { PROGRAM, NET };
static const struct { uintptr_t base, size; } areas[] = { { PROGRAM_BASE, PROGRAM_SIZE }, { NET_BASE, NET_SIZE } };
static struct process procs[2];
static int loading, next_pid = 2;
static char last[NAME_LEN];             /* the program that ran or was stored last */

/* Files received over the debug port. */
#define STORED 8
static struct stored { char name[NAME_LEN]; void *image; unsigned size; } stored[STORED];

struct map { struct map *next; void *raw; uintptr_t va; size_t pages; };
static struct map *maps[2];             /* of each process */

static uint64_t lock(void)
{
    uint64_t flags = irq_save();
    kernel_lock();
    return flags;
}

static void unlock(uint64_t flags)
{
    kernel_unlock();
    irq_restore(flags);
}

/* ---- for the kernel, which holds the lock ---- */

struct process *proc_by_pid(int pid)
{
    for (int i = 0; i < 2; ++i)
        if (procs[i].used && procs[i].pid == pid) return &procs[i];
    return 0;
}

/* Returns how many threads are left. */
int proc_thread_gone(struct process *p, uint64_t stack, size_t size, int slot)
{
    if (--p->nthreads)
        return p->nthreads;
    struct map **list = &maps[p - procs];
    while (*list) {
        struct map *m = *list;
        *list = m->next;
        kfree(m->raw);
    }
    p->used = p->stopped = p->only = p->debugger = 0;
    return 0;
}

/* Anonymous memory. The header is in front of the first page. */
long proc_mmap_anon(struct process *p, size_t len, int exec)
{
    size_t pages = (len + PAGE_SIZE - 1) / PAGE_SIZE;
    if (!p || !len || pages > (64u << 20) / PAGE_SIZE)
        return -EINVAL;
    uint8_t *raw = kmalloc_psram((pages + 1) * PAGE_SIZE + sizeof(struct map));
    if (!raw)
        return -ENOMEM;
    uintptr_t va = ((uintptr_t)raw + sizeof(struct map) + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    struct map *m = (struct map *)va - 1;
    *m = (struct map){ maps[p - procs], raw, va, pages };
    maps[p - procs] = m;
    memset((void *)va, 0, pages * PAGE_SIZE);
    return (long)va;
}

/* Only a whole mapping can go. */
long proc_munmap(struct process *p, uint64_t va, size_t len)
{
    if (!p) return -EINVAL;
    for (struct map **at = &maps[p - procs]; *at; at = &(*at)->next)
        if ((*at)->va == va && (*at)->pages == (len + PAGE_SIZE - 1) / PAGE_SIZE) {
            struct map *m = *at;
            *at = m->next;
            kfree(m->raw);
            return 0;
        }
    return -EINVAL;
}

/* ---- loading ---- */

static int belongs(int which, const struct segment *s)
{
    unsigned at = s->vaddr - areas[which].base, space = areas[which].size - STACK;
    if (at <= space && s->memsz <= space - at)
        return 1;
    at = s->vaddr - NET_SRAM;
    return which == NET && at <= NET_SRAM_SIZE && s->memsz <= NET_SRAM_SIZE - at;
}

static int load(struct process *p, const uint8_t *image, unsigned size, uintptr_t *entry)
{
    const struct elf *e = (const void *)image;
    if (size < sizeof(*e) || memcmp(image, "\177ELF\1\1", 6) || e->type != EXECUTABLE ||
        e->machine != RISCV || e->phentsize != sizeof(struct segment) || (e->phoff & 3) ||
        e->phoff > size || e->phnum > (size - e->phoff) / sizeof(struct segment))
        return -ENOEXEC;
    const struct segment *s = (const void *)(image + e->phoff);
    int runnable = 0, which = p - procs;
    for (unsigned i = 0; i < e->phnum; ++i) {
        if (s[i].type != LOAD && s[i].type != TLS)
            continue;
        if (s[i].filesz > s[i].memsz || s[i].offset > size || s[i].filesz > size - s[i].offset ||
            !belongs(which, &s[i]))
            return -ENOEXEC;
        if (s[i].type == TLS) {
            if (s[i].align > 16)
                return -ENOEXEC;
            p->tls_vaddr = s[i].vaddr;
            p->tls_filesz = s[i].filesz;
            p->tls_memsz = s[i].memsz;
        } else if (e->entry - s[i].vaddr < s[i].filesz) {
            runnable = 1;
        }
    }
    if (!runnable || (e->entry & 1))
        return -ENOEXEC;
    for (unsigned i = 0; i < e->phnum; ++i) {
        if (s[i].type != LOAD || !s[i].memsz)
            continue;
        uint8_t *at = (uint8_t *)(uintptr_t)s[i].vaddr;
        memcpy(at, image + s[i].offset, s[i].filesz);
        memset(at + s[i].filesz, 0, s[i].memsz - s[i].filesz);
        if (s[i].vaddr >= PSRAM_BASE) rv_sync_code(at, s[i].memsz);
    }
    p->fpu = !!(e->flags & FLOAT_ABI);
    *entry = e->entry;
    return 0;
}

static const char *base_name(const char *path)
{
    const char *name = path;
    for (; *path; ++path)
        if (*path == '/') name = path + 1;
    return name;
}

static struct stored *find_stored(const char *name)
{
    for (int i = 0; i < STORED; ++i)
        if (stored[i].image && !strcmp(stored[i].name, name)) return &stored[i];
    return 0;
}

/* A stored file, a path in the image filesystem, or a name in /proc/boot. */
static int find(const char *name, const uint8_t **image, unsigned *size)
{
    struct stored *f = find_stored(name);
    if (f) {
        *image = f->image;
        *size = f->size;
        return 0;
    }
    char path[CMDLINE_LEN + sizeof(PROGRAM_DIR)];
    struct ifs_entry e;
    ksnprintf(path, sizeof(path), "%s%s", *name == '/' ? "" : PROGRAM_DIR, name);
    if (ifs_lookup(path, &e) || !S_ISREG(e.mode))
        return -ENOENT;
    *image = e.data;
    *size = e.size;
    return 0;
}

/* The caller has checked that nothing runs or is being loaded in this place. */
static int start(int which, const uint8_t *image, unsigned size, const char *name, const char *cmdline, int stopped)
{
    struct process *p = &procs[which];
    uintptr_t entry = 0;
    memset(p, 0, sizeof(*p));
    int rc = load(p, image, size, &entry);
    if (rc) return rc;
    struct _thread_attr attr = {
        .__stackaddr = (void *)(areas[which].base + areas[which].size - STACK), .__stacksize = STACK };
    ksnprintf(p->name, sizeof(p->name), "%s", name);
    memcpy(p->cmdline, cmdline, strlen(cmdline) + 1);
    memcpy(p->stdio, "/dev/ser1", 10);
    p->io = 1;
    p->stop_signal = 5;
    uint64_t flags = lock();
    p->pid = next_pid++;
    p->used = 1;
    p->stopped = stopped;
    rc = rv_thread_create(p, (void *(*)(void *))entry, 0, &attr, 10, SCHED_RR, p->name);
    if (rc < 0) p->used = 0;
    else rc = p->pid;
    unlock(flags);
    return rc;
}

/* net.c calls this once. */
int program_start_net(const void *image, unsigned size)
{
    return start(NET, image, size, "io-net", "io-net", 0);
}

int program_start(const char *cmdline, int stopped)
{
    char name[CMDLINE_LEN];
    unsigned n = 0;
    if (strlen(cmdline) >= sizeof(name))
        return -EINVAL;
    while (cmdline[n] && cmdline[n] != ' ') {
        name[n] = cmdline[n];
        ++n;
    }
    name[n] = 0;
    if (!n)
        return -EINVAL;
    if (!rv_psram_bytes) {
        kprintf("Programs need PSRAM\n");
        return -ENODEV;
    }
    uint64_t flags = lock();
    int busy = procs[PROGRAM].used || loading;
    if (!busy) loading = 1;
    unlock(flags);
    if (busy) {
        kprintf("A program is running already\n");
        return -EBUSY;
    }

    const uint8_t *image;
    unsigned size;
    int rc = find(name, &image, &size);
    if (!rc) rc = start(PROGRAM, image, size, base_name(name), cmdline, stopped);
    if (rc > 0 && strlen(name) < sizeof(last)) memcpy(last, name, n + 1);
    loading = 0;
    if (rc > 0) SchedYield();
    return rc;
}

int program_running(void)
{
    uint64_t flags = lock();
    int pid = procs[PROGRAM].used ? procs[PROGRAM].pid : 0;
    unlock(flags);
    return pid;
}

/* The pid of the running program, if `which` is its name, its pid or
 * empty; else 0. */
int program_named(const char *which)
{
    const char *end;
    uint64_t flags = lock();
    int pid = procs[PROGRAM].used ? procs[PROGRAM].pid : 0;
    if (pid && *which && strcmp(which, procs[PROGRAM].name) &&
        (strtol_simple(which, &end) != pid || *end))
        pid = 0;
    unlock(flags);
    return pid;
}

void program_result(int *code, int *signal)
{
    *code = procs[PROGRAM].exit_code;
    *signal = procs[PROGRAM].exit_signal;
}

const char *program_last(void) { return last; }

/* The address of a function of the program that ran or was stored last,
 * from its file's symbol table. The programs in the image have none: they
 * are stripped. A file sent with gdb's "remote put" may have. */
int program_symbol(const char *name, unsigned *address)
{
    struct section { uint32_t name, type, flags, addr, offset, size, link, info, align, entsize; };
    struct symbol { uint32_t name, value, size; uint8_t info, other; uint16_t section; };
    const uint8_t *image;
    unsigned size;
    if (!*last || find(last, &image, &size))
        return -ENOENT;
    const struct elf *e = (const void *)image;
    if (size < sizeof(*e) || memcmp(image, "\177ELF\1\1", 6) || e->shentsize != sizeof(struct section) ||
        (e->shoff & 3) || ((uintptr_t)image & 3) || e->shoff > size ||
        e->shnum > (size - e->shoff) / sizeof(struct section))
        return -ENOENT;
    const struct section *sec = (const void *)(image + e->shoff);
    for (unsigned i = 0; i < e->shnum; ++i) {
        if (sec[i].type != 2 || sec[i].link >= e->shnum)            /* a symbol table, with its names */
            continue;
        const struct section *names = &sec[sec[i].link];
        if ((sec[i].offset & 3) || sec[i].offset > size || sec[i].size > size - sec[i].offset ||
            names->offset > size || names->size > size - names->offset || !names->size ||
            image[names->offset + names->size - 1])
            continue;
        const struct symbol *sym = (const void *)(image + sec[i].offset);
        for (unsigned k = 0; k < sec[i].size / sizeof(*sym); ++k)
            if ((sym[k].info & 15) == 2 && sym[k].name < names->size &&     /* a function */
                !strcmp((const char *)image + names->offset + sym[k].name, name)) {
                *address = sym[k].value & ~1u;
                return 0;
            }
    }
    return -ENOENT;
}

/* Until it ends. Ctrl-C on the console ends it. */
int program_wait(int pid)
{
    while (program_running() == pid) {
        if (rv_uart_poll()) {
            kprintf("^C\n");
            nsk_kill(pid);
        }
        delay(10);
    }
    int code, sig;
    program_result(&code, &sig);
    if (sig) kprintf("%s: ended by signal %d\n", procs[PROGRAM].name, sig);
    else if (code) kprintf("%s: exit status %d\n", procs[PROGRAM].name, code);
    return 0;
}

int program_store(const char *name, void *image, unsigned size)
{
    int rc = -ENOSPC;
    uint64_t flags = lock();
    struct stored *f = find_stored(name);
    for (int i = 0; i < STORED && !f; ++i)
        if (!stored[i].image) f = &stored[i];
    if (*name && strlen(name) < sizeof(f->name) && f && !loading) {
        kfree(f->image);
        *f = (struct stored){ .image = image, .size = size };
        memcpy(f->name, name, strlen(name) + 1);
        memcpy(last, name, strlen(name) + 1);
        rc = 0;
    }
    unlock(flags);
    return rc;
}

void program_list(void)
{
    for (int i = 0; i < STORED; ++i)
        if (stored[i].image) kprintf("%s (received, %u bytes)\n", stored[i].name, stored[i].size);
    struct ifs_entry e;
    uint32_t pos = 0;
    while (ifs_next(&pos, &e))
        if (S_ISREG(e.mode) && !strncmp(e.path, &PROGRAM_DIR[1], sizeof(PROGRAM_DIR) - 2) &&
            e.size > 4 && !memcmp(e.data, "\177ELF", 4))
            kprintf("%s (%u bytes)\n", e.path + sizeof(PROGRAM_DIR) - 2, e.size);
}
