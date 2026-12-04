#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <dirent.h>
#include <nsk.h>
#include "iomsg.h"

/*
 * File descriptors are connection ids, as in QNX, and read() and write()
 * are _IO_READ and _IO_WRITE messages to whatever server is behind them.
 * Descriptors 0, 1 and 2 stand for the serial port the start-up code
 * opened.
 */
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
    int r = ConnectDetach(fd);
    return r < 0 ? (int)fail(r) : 0;
}

/* ---- directories ------------------------------------------------------------ */

struct _dir { int fd; struct dirent ent; };
static struct _dir dirs[4];                     /* no malloc yet: a few at a time */

DIR *opendir(const char *path)
{
    for (int i = 0; i < 4; i++)
        if (!dirs[i].fd) {
            int fd = open(path, O_RDONLY);
            if (fd < 0)
                return 0;
            dirs[i].fd = fd;
            return &dirs[i];
        }
    errno = ENFILE;
    return 0;
}

struct dirent *readdir(DIR *d)
{
    struct _io_read hdr = { _IO_READ, sizeof(hdr), sizeof(d->ent), _IO_XTYPE_READDIR, 0 };
    long r = MsgSend(d->fd, &hdr, sizeof(hdr), &d->ent, sizeof(d->ent));
    if (r < 0)
        fail(r);
    return r > 0 ? &d->ent : 0;
}

int closedir(DIR *d)
{
    int r = close(d->fd);
    d->fd = 0;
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

long write(int fd, const void *buf, size_t n)
{
    struct { struct _io_write hdr; char data[IO_WRITE_MAX]; } msg;
    const char *p = buf;
    long done = 0;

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
    (void)prot; (void)offset;
    if (addr || !(flags & MAP_ANON) || fd != NOFD) {    /* no files, no fixed addresses */
        errno = EINVAL;
        return MAP_FAILED;
    }
    long r = __kercall(__KER_MMAP_ANON, (long)len, 0, 0, 0, 0);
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

int usleep(unsigned long usec)
{
    return nanosleep_ns(usec * 1000UL);
}

void exit(int status)
{
    ThreadDestroy(-1, -1, (void *)(long)status);
}
