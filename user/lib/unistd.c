#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <dirent.h>
#include <nsk.h>
#include "iomsg.h"
#include "nskinfo.h"

/*
 * File descriptors are connection ids, as in QNX, and read() and write()
 * are _IO_READ and _IO_WRITE messages to whatever server is behind them.
 * Descriptors 0, 1 and 2 stand for the serial port the start-up code
 * opened.
 */
static uint64_t big_no, big_yes;                /* _IO_WRITE_BIG, by fd below 64: the server refused it, or took it */

static int fd_coid(int fd)
{
    return fd >= 0 && fd <= 2 ? __stdio_fd : fd;
}

static long fail(long r)
{
    errno = r == -ESRCH ? EBADF : (int)-r;      /* no such connection: a bad descriptor */
    return -1;
}

/* open(): the path manager finds the server, then the server is told the
 * path with an _IO_CONNECT message and may refuse (ENOENT, ...). */
int open(const char *path, int flags, ...)
{
    struct { struct _io_connect c; char path[IO_PATH_MAX]; } msg;
    size_t len = strlen(path) + 1;
    if (len > IO_PATH_MAX)
        return (int)fail(-EINVAL);
    int coid = nsk_path_open(path);
    if (coid < 0)
        return (int)fail(coid);
    memset(&msg.c, 0, sizeof(msg.c));
    msg.c.type = _IO_CONNECT;
    msg.c.ioflag = (uint32_t)flags;
    msg.c.path_len = (uint16_t)len;
    memcpy(msg.path, path, len);
    long r = MsgSend(coid, &msg, sizeof(msg.c) + len, 0, 0);
    if (r < 0) {
        ConnectDetach(coid);
        return (int)fail(r == -ESRCH ? -ENOENT : r);
    }
    return coid;
}

/* unlink() and rename() are connect messages too, with a subtype, as in
 * QNX. Both names of a rename must belong to the same server. */
static int connect_op(int subtype, const char *path, const char *path2)
{
    struct { struct _io_connect c; char path[2 * IO_PATH_MAX]; } msg;
    size_t len = strlen(path) + 1, len2 = path2 ? strlen(path2) + 1 : 0;
    if (len > IO_PATH_MAX || len2 > IO_PATH_MAX)
        return (int)fail(-EINVAL);
    int coid = nsk_path_open(path);
    if (coid < 0)
        return (int)fail(coid == -ESRCH ? -ENOENT : coid);
    memset(&msg.c, 0, sizeof(msg.c));
    msg.c.type = _IO_CONNECT;
    msg.c.subtype = (uint16_t)subtype;
    msg.c.path_len = (uint16_t)len;
    memcpy(msg.path, path, len);
    if (path2)
        memcpy(msg.path + len, path2, len2);
    long r = MsgSend(coid, &msg, sizeof(msg.c) + len + len2, 0, 0);
    ConnectDetach(coid);
    return r < 0 ? (int)fail(r) : 0;
}

/* fsync(): have the server write out what it holds back. sync() does it
 * for the one writable filesystem there is, the SD card. */
int fsync(int fd)
{
    struct _io_close c = { _IO_SYNC, sizeof(c), 0 };
    long r = MsgSend(fd, &c, sizeof(c), 0, 0);
    return r < 0 ? (int)fail(r) : 0;
}

void sync(void)
{
    int fd = open("/sd", O_RDONLY);
    if (fd >= 0) {
        fsync(fd);
        close(fd);
    }
}

int unlink(const char *path)
{
    return connect_op(_IO_CONNECT_UNLINK, path, 0);
}

int mkdir(const char *path, int mode)
{
    (void)mode;
    return connect_op(_IO_CONNECT_MKDIR, path, 0);
}

int rename(const char *from, const char *to)
{
    return connect_op(_IO_CONNECT_RENAME, from, to);
}

int close(int fd)
{
    struct _io_close c = { _IO_CLOSE, sizeof(c), 0 };
    if (fd >= 0 && fd <= 2)
        return 0;                               /* stdio stays open */
    MsgSend(fd, &c, sizeof(c), 0, 0);           /* lets the server forget this open */
    if (fd < 64)
        big_no &= ~(1ull << fd), big_yes &= ~(1ull << fd);
    int r = ConnectDetach(fd);
    return r < 0 ? (int)fail(r) : 0;
}

/* ---- directories ------------------------------------------------------------ */

/* A directory is what its server lists, plus the names that servers have
 * registered below it: /dev/ser1 shows up in /dev, and /dev and /sd in /.
 * QNX's path manager does this merge; here the C library does it, from the
 * kernel's name table. A directory can consist of registered names only
 * (/dev): then there is no server behind it and fd is -1. */
struct _dir { int used, fd, next; char path[64]; struct dirent ent; };
static struct _dir dirs[4];                     /* no malloc yet: a few at a time */

/* The part of a registered name directly below dir, or 0: "ser1" for
 * /dev/ser1 in /dev, "dev" for it in /. *leaf says if the name ends there. */
static const char *name_below(const char *dir, const char *name, size_t *len, int *leaf)
{
    size_t n = strlen(dir);
    if (strncmp(name, dir, n) || name[n] != '/' || !name[n + 1])
        return 0;
    const char *part = name + n + 1, *end = strchr(part, '/');
    *len = end ? (size_t)(end - part) : strlen(part);
    *leaf = !end;
    return part;
}

static int max_names(void)
{
    struct nsk_sys_info sys;
    return nsk_info(NSK_INFO_SYS, 0, &sys) ? 0 : sys.max_names;
}

DIR *opendir(const char *path)
{
    for (int i = 0; i < 4; i++)
        if (!dirs[i].used) {
            struct _dir *d = &dirs[i];
            size_t n = strlen(path);
            while (n && path[n - 1] == '/')
                n--;                            /* "/" becomes "", "/dev/" "/dev" */
            if (n >= sizeof(d->path)) {
                errno = EINVAL;
                return 0;
            }
            memcpy(d->path, path, n);
            d->path[n] = 0;
            d->next = 0;
            d->fd = open(path, O_RDONLY);
            if (d->fd < 0) {                    /* no server: registered names, then? */
                struct nsk_name_info nm;
                size_t len;
                int leaf, found = 0, max = max_names();
                for (int k = 0; k < max && !found; k++)
                    found = !nsk_info(NSK_INFO_NAME, k, &nm) &&
                            name_below(d->path, nm.path, &len, &leaf);
                if (!found)
                    return 0;                   /* errno is open's */
            }
            d->used = 1;
            return d;
        }
    errno = ENFILE;
    return 0;
}

struct dirent *readdir(DIR *d)
{
    if (d->fd >= 0 && d->next == 0) {
        struct _io_read hdr = { _IO_READ, sizeof(hdr), sizeof(d->ent), _IO_XTYPE_READDIR, 0 };
        long r = MsgSend(d->fd, &hdr, sizeof(hdr), &d->ent, sizeof(d->ent));
        if (r > 0)
            return &d->ent;
        if (r < 0) {
            fail(r);
            return 0;                           /* a file, or the server failed */
        }
    }
    int max = max_names();
    while (d->next < max) {
        struct nsk_name_info nm, other;
        size_t len, olen;
        int leaf, oleaf, k = d->next++, seen = 0;
        const char *part, *o;
        if (nsk_info(NSK_INFO_NAME, k, &nm) || !(part = name_below(d->path, nm.path, &len, &leaf)))
            continue;
        for (int j = 0; j < k && !seen; j++)    /* /dev only once in / */
            seen = !nsk_info(NSK_INFO_NAME, j, &other) &&
                   (o = name_below(d->path, other.path, &olen, &oleaf)) != 0 &&
                   olen == len && !memcmp(o, part, len);
        if (seen || len >= sizeof(d->ent.d_name))
            continue;
        memset(&d->ent, 0, sizeof(d->ent));
        memcpy(d->ent.d_name, part, len);
        d->ent.d_namelen = (uint16_t)len;
        d->ent.d_reclen = sizeof(d->ent);
        /* a name in /dev is a device; elsewhere it is where a filesystem sits */
        int dev = leaf && !strncmp(nm.path, "/dev/", 5);
        d->ent.d_mode = dev ? S_IFCHR | 0666 : S_IFDIR | 0755;
        return &d->ent;
    }
    return 0;
}

int closedir(DIR *d)
{
    int r = d->fd >= 0 ? close(d->fd) : 0;
    d->used = 0;
    return r;
}

/* DMA memory for drivers: contiguous, uncached, physical address in *phys.
 * Needs I/O privilege. */
void *nsk_dma_alloc(size_t len, uint64_t *phys)
{
    long r = __kercall(__KER_MMAP_DMA, (long)len, (long)phys, 0, 0, 0);
    if (r < 0) {
        errno = (int)-r;
        return MAP_FAILED;
    }
    return (void *)r;
}

/* The same, but cached: fast to read and write (uncached memory is some ten
 * times slower), and the driver must call nsk_dma_sync() on a buffer before
 * the device reads what the driver wrote, and before the driver reads what
 * the device wrote. */
void *nsk_dma_alloc_cached(size_t len, uint64_t *phys)
{
    long r = __kercall(__KER_MMAP_DMA, (long)len, (long)phys, 1, 0, 0);
    if (r < 0) {
        errno = (int)-r;
        return MAP_FAILED;
    }
    return (void *)r;
}

/* Give back what nsk_dma_alloc() or nsk_dma_alloc_cached() returned, all of
 * it: only once the device no longer reads or writes it. (Memory that is
 * not given back stays lost when the program ends: the kernel cannot know
 * that the device has stopped.) */
int nsk_dma_free(void *p, size_t len)
{
    long r = __kercall(__KER_NSK_DMA_FREE, (long)p, (long)len, 0, 0, 0);
    if (r < 0) {
        errno = (int)-r;
        return -1;
    }
    return 0;
}

/* Write the cache's copy of [p, p+len) to memory and forget it. */
void nsk_dma_sync(const void *p, size_t len)
{
#ifdef __riscv
    ((int (*)(unsigned, const void *, size_t))0x2f8005f4)(1 << 4, p, len);     /* ESP32-S31 ROM */
#else
    uintptr_t a = (uintptr_t)p & ~63ul, end = (uintptr_t)p + len;
    for (; a < end; a += 64)
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
#endif
}

/* Big writes: one _IO_WRITE_BIG message of up to 64 KiB where the server
 * takes it (a file server), tried once for each fd. The buffer for header
 * and data is made at the first big write; while another thread uses it,
 * a write goes the small way. */
static struct { struct _io_write hdr; char data[IO_WRITE_BIG_MAX]; } *big_msg;
static char big_busy;

static long write_big(int fd, const char *p, size_t n)
{
    long done = 0;

    if (__atomic_test_and_set(&big_busy, __ATOMIC_ACQUIRE))
        return 0;
    if (!big_msg)
        big_msg = malloc(sizeof(*big_msg));
    while (big_msg && n >= 4096 && !(big_no >> fd & 1)) {
        size_t len = n < IO_WRITE_BIG_MAX ? n : IO_WRITE_BIG_MAX;
        memset(&big_msg->hdr, 0, sizeof(big_msg->hdr));
        big_msg->hdr.type = _IO_WRITE_BIG;
        big_msg->hdr.combine_len = sizeof(big_msg->hdr);
        big_msg->hdr.nbytes = (uint32_t)len;
        memcpy(big_msg->data, p, len);
        long r = MsgSend(fd_coid(fd), big_msg, sizeof(big_msg->hdr) + len, 0, 0);
        if (r < 0) {
            if (!(big_yes >> fd & 1))
                big_no |= 1ull << fd;           /* this server does not know it: the small way from now on */
            else if (!done)
                done = r;                       /* a real error */
            break;
        }
        big_yes |= 1ull << fd;
        p += r; n -= (size_t)r; done += r;
        if ((size_t)r < len)
            break;
    }
    __atomic_clear(&big_busy, __ATOMIC_RELEASE);
    return done;
}

long write(int fd, const void *buf, size_t n)
{
    struct { struct _io_write hdr; char data[IO_WRITE_MAX]; } msg;
    const char *p = buf;
    long done = 0;

    if (n >= 4096 && fd > 2 && fd < 64 && !(big_no >> fd & 1)) {
        long r = write_big(fd, p, n);
        if (r < 0)
            return fail(r);
        p += r; n -= (size_t)r; done += r;
        if (!n || (r && n >= 4096))             /* all of it, or the server took less: the caller sees a short write */
            return done;
    }
    do {                                        /* at least one message, even for n == 0 */
        size_t len = n < IO_WRITE_MAX ? n : IO_WRITE_MAX;
        memset(&msg.hdr, 0, sizeof(msg.hdr));
        msg.hdr.type = _IO_WRITE;
        msg.hdr.combine_len = sizeof(msg.hdr);
        msg.hdr.nbytes = (uint32_t)len;
        memcpy(msg.data, p, len);
        long r = MsgSend(fd_coid(fd), &msg, sizeof(msg.hdr) + len, 0, 0);
        if (r < 0)
            return done ? done : fail(r);
        p += r; n -= (size_t)r; done += r;
        if ((size_t)r < len)
            break;
    } while (n);
    return done;
}

long read(int fd, void *buf, size_t n)
{
    struct _io_read hdr = { _IO_READ, sizeof(hdr), (uint32_t)n, 0, 0 };
    long r = MsgSend(fd_coid(fd), &hdr, sizeof(hdr), buf, n);
    return r < 0 ? fail(r) : r;
}

void *mmap_device_memory(void *addr, size_t len, int prot, int flags, uint64_t physical)
{
    (void)addr; (void)prot; (void)flags;
    long r = __kercall(__KER_MMAP_DEVICE, (long)physical, (long)len, 0, 0, 0);
    if (r < 0) {
        errno = (int)-r;
        return MAP_FAILED;
    }
    return (void *)r;
}

void *mmap(void *addr, size_t len, int prot, int flags, int fd, long offset)
{
    (void)offset;
    if (addr || !(flags & MAP_ANON) || fd != NOFD) {    /* no files, no fixed addresses */
        errno = EINVAL;
        return MAP_FAILED;
    }
    long r = __kercall(__KER_MMAP_ANON, (long)len, (prot & PROT_EXEC) ? 1 : 0, 0, 0, 0);
    if (r < 0) {
        errno = (int)-r;
        return MAP_FAILED;
    }
    return (void *)r;
}

int munmap(void *addr, size_t len)
{
    long r = __kercall(__KER_MUNMAP, (long)addr, (long)len, 0, 0, 0);
    return r < 0 ? (int)fail(r) : 0;
}

int getpid(void)
{
    return __tls()->__pid;
}

long sysconf(int name)
{
    struct nsk_sys_info si;
    switch (name) {
    case _SC_PAGESIZE:
        return 4096;
    case _SC_NPROCESSORS_CONF:
    case _SC_NPROCESSORS_ONLN:
        if (nsk_info(NSK_INFO_SYS, 0, &si) < 0)
            return 1;
        return __builtin_popcount(si.online_cpus);
    }
    errno = EINVAL;
    return -1;
}

int usleep(unsigned long usec)
{
    return nanosleep_ns(usec * 1000UL);
}

/* exit() is in atexit.c. */

/* devctl(): one _IO_DEVCTL message; the data travels with the header. */
#include <stdlib.h>
#include "devctl.h"
int devctl(int fd, int dcmd, void *data, size_t n, int *info)
{
    struct both { struct _io_devctl h; uint8_t data[512]; } small, *m = &small;
    _Static_assert(sizeof(struct _io_devctl) == sizeof(struct _io_devctl_reply), "one buffer serves both ways");
    if (n > IO_DEVCTL_MAX)
        return EINVAL;
    if (n > sizeof(small.data) && !(m = malloc(sizeof(m->h) + n)))
        return ENOMEM;
    m->h = (struct _io_devctl){ _IO_DEVCTL, sizeof(m->h), dcmd, (uint32_t)n, 0 };
    if (n && ((unsigned)dcmd & _POSIX_DEVDIR_TO))
        memcpy(m->data, data, n);
    long r = MsgSend(fd, m, sizeof(m->h) + (((unsigned)dcmd & _POSIX_DEVDIR_TO) ? n : 0), m, sizeof(m->h) + n);
    if (r >= 0) {
        struct _io_devctl_reply *rep = (void *)m;
        if (info)
            *info = rep->ret_val;
        if (n && ((unsigned)dcmd & _POSIX_DEVDIR_FROM))
            memcpy(data, m->data, rep->nbytes < n ? rep->nbytes : n);
    }
    if (m != &small)
        free(m);
    return r < 0 ? (r == -ESRCH ? EBADF : (int)-r) : EOK;
}
