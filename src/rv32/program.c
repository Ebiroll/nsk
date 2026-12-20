/*
 * Programs: ELF files that run as a process of their own. A process has
 * threads, channels, timers and memory, and they all go when it ends.
 * There is no memory protection: a program shares the address space and
 * the privilege of the kernel.
 *
 * Programs are linked for a fixed address at the start of PSRAM, so one
 * runs at a time and a debugger needs no load address.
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
enum { LOAD = 1, TLS = 7, EXECUTABLE = 2, RISCV = 243 };

#define STACK 0x10000u      /* of the main thread, at the end of the program area */
#define PROGRAM_DIR "/proc/boot/"

static struct process program;
static int loading, next_pid = 2;
static char last[NAME_LEN];             /* the program that ran or was stored last */

/* Files received over the debug port. */
#define STORED 8
static struct stored { char name[NAME_LEN]; void *image; unsigned size; } stored[STORED];

struct map { struct map *next; void *raw; uintptr_t va; size_t pages; };
static struct map *maps;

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
    return program.used && program.pid == pid ? &program : 0;
}

/* Returns how many threads are left. */
int proc_thread_gone(struct process *p, uint64_t stack, size_t size, int slot)
{
    if (--p->nthreads)
        return p->nthreads;
    while (maps) {
        struct map *m = maps;
        maps = m->next;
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
    *m = (struct map){ maps, raw, va, pages };
    maps = m;
    memset((void *)va, 0, pages * PAGE_SIZE);
    return (long)va;
}

/* Only a whole mapping can go. */
long proc_munmap(struct process *p, uint64_t va, size_t len)
{
    for (struct map **at = &maps; p && *at; at = &(*at)->next)
        if ((*at)->va == va && (*at)->pages == (len + PAGE_SIZE - 1) / PAGE_SIZE) {
            struct map *m = *at;
            *at = m->next;
            kfree(m->raw);
            return 0;
        }
    return -EINVAL;
}

/* ---- loading ---- */

static int load(struct process *p, const uint8_t *image, unsigned size, uintptr_t *entry)
{
    const struct elf *e = (const void *)image;
    if (size < sizeof(*e) || memcmp(image, "\177ELF\1\1", 6) || e->type != EXECUTABLE ||
        e->machine != RISCV || e->phentsize != sizeof(struct segment) || (e->phoff & 3) ||
        e->phoff > size || e->phnum > (size - e->phoff) / sizeof(struct segment))
        return -ENOEXEC;
    const struct segment *s = (const void *)(image + e->phoff);
    int runnable = 0;
    for (unsigned i = 0; i < e->phnum; ++i) {
        if (s[i].type != LOAD && s[i].type != TLS)
            continue;
        unsigned at = s[i].vaddr - PROGRAM_BASE;
        if (s[i].filesz > s[i].memsz || s[i].offset > size || s[i].filesz > size - s[i].offset ||
            at > PROGRAM_SIZE - STACK || s[i].memsz > PROGRAM_SIZE - STACK - at)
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
        rv_sync_code(at, s[i].memsz);
    }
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
    int busy = program.used || loading;
    if (!busy) loading = 1;
    unlock(flags);
    if (busy) {
        kprintf("A program is running already\n");
        return -EBUSY;
    }

    const uint8_t *image;
    unsigned size;
    uintptr_t entry = 0;
    struct process *p = &program;
    memset(p, 0, sizeof(*p));
    int rc = find(name, &image, &size);
    if (!rc) rc = load(p, image, size, &entry);
    if (!rc) {
        struct _thread_attr attr = {
            .__stackaddr = (void *)(PROGRAM_BASE + PROGRAM_SIZE - STACK), .__stacksize = STACK };
        ksnprintf(p->name, sizeof(p->name), "%s", base_name(name));
        memcpy(p->cmdline, cmdline, strlen(cmdline) + 1);
        memcpy(p->stdio, "/dev/ser1", 10);
        if (strlen(name) < sizeof(last)) memcpy(last, name, n + 1);
        p->io = 1;
        p->stop_signal = 5;
        flags = lock();
        p->pid = next_pid++;
        p->used = 1;
        p->stopped = stopped;
        rc = rv_thread_create(p, (void *(*)(void *))entry, 0, &attr, 10, SCHED_RR, p->name);
        if (rc < 0) p->used = 0;
        else rc = p->pid;
        unlock(flags);
    }
    loading = 0;
    if (rc > 0) SchedYield();
    return rc;
}

int program_running(void)
{
    uint64_t flags = lock();
    int pid = program.used ? program.pid : 0;
    unlock(flags);
    return pid;
}

void program_result(int *code, int *signal)
{
    *code = program.exit_code;
    *signal = program.exit_signal;
}

const char *program_last(void) { return last; }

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
    if (sig) kprintf("%s: ended by signal %d\n", program.name, sig);
    else if (code) kprintf("%s: exit status %d\n", program.name, code);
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
