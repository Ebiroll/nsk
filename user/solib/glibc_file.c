/* glibc on NSK: files, directories, descriptors, memory mappings. See glibc.h.
 *
 * Two kinds of path. What Linux keeps in /dev, /sys and /proc is not a file
 * here: every such request goes to rknpu_dev.c, which is where the NPU's
 * device server is to be reached. Everything else is a file of NSK's
 * (the image file system, the SD card) and goes to NSK's C library, with
 * the flags, the structures and errno translated.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include "glibc.h"

static void fill_stat(struct g_stat *g, const struct stat *st)
{
    memset(g, 0, sizeof(*g));
    g->st_dev = 1;
    g->st_ino = st->st_ino;
    g->st_mode = st->st_mode | (S_ISDIR(st->st_mode) ? 0755 : 0644);
    g->st_nlink = st->st_nlink > 0 ? (uint32_t)st->st_nlink : 1;
    g->st_size = st->st_size;
    g->st_blksize = 4096;
    g->st_blocks = (st->st_size + 511) / 512;
}

/* ---- open, read, write, close ------------------------------------------------------- */

int g_open(const char *path, int flags, int mode)
{
    (void)mode;
    if (rknpu_dev_path(path)) {
        int fd = rknpu_dev_open(path, flags);
        return fd < 0 ? (int)g_fail(-fd) : fd;
    }
    int nsk = flags & G_O_ACCMODE;
    if (flags & G_O_CREAT)  nsk |= O_CREAT;
    if (flags & G_O_EXCL)   nsk |= O_EXCL;
    if (flags & G_O_TRUNC)  nsk |= O_TRUNC;
    if (flags & G_O_APPEND) nsk |= O_APPEND;
    int fd = open(path, nsk);
    if (fd < 0)
        g_fail_nsk();
    glibc_trace("open(\"%s\", 0%o) = %d%s", path, flags, fd, fd < 0 ? " (failed)" : "");
    return fd;
}

int g_openat(int dirfd, const char *path, int flags, int mode)
{
    if (dirfd != G_AT_FDCWD && path[0] != '/') {
        STUB("directory %d, \"%s\": only absolute paths", dirfd, path);
        return (int)g_fail(G_ENOTSUP);
    }
    return g_open(path, flags, mode);
}

int g_close(int fd)
{
    if (rknpu_dev_fd(fd)) {
        int r = rknpu_dev_close(fd);
        return r < 0 ? (int)g_fail(-r) : 0;
    }
    return close(fd) ? (int)g_fail_nsk() : 0;
}

long g_read(int fd, void *buf, size_t n)
{
    if (rknpu_dev_fd(fd)) {
        long r = rknpu_dev_read(fd, buf, n);
        return r < 0 ? g_fail((int)-r) : r;
    }
    long r = read(fd, buf, n);
    return r < 0 ? g_fail_nsk() : r;
}

long g_write(int fd, const void *buf, size_t n)
{
    if (rknpu_dev_fd(fd)) {
        long r = rknpu_dev_write(fd, buf, n);
        return r < 0 ? g_fail((int)-r) : r;
    }
    long r = write(fd, buf, n);
    return r < 0 ? g_fail_nsk() : r;
}

struct g_iovec { void *base; size_t len; };

long g_writev(int fd, const struct g_iovec *iov, int count)
{
    long total = 0;
    for (int i = 0; i < count; i++) {
        if (!iov[i].len)
            continue;
        long r = g_write(fd, iov[i].base, iov[i].len);
        if (r < 0)
            return total ? total : -1;
        total += r;
        if ((size_t)r < iov[i].len)
            break;
    }
    return total;
}

long g_lseek64(int fd, long offset, int whence)
{
    if (rknpu_dev_fd(fd))
        return g_fail(29);                      /* ESPIPE */
    long r = lseek(fd, offset, whence);
    return r < 0 ? g_fail_nsk() : r;
}

/* ---- names --------------------------------------------------------------------------- */

int g_stat(const char *path, struct g_stat *out)
{
    struct stat st;
    if (rknpu_dev_path(path)) {
        int r = rknpu_dev_stat(path, out);
        return r < 0 ? (int)g_fail(-r) : 0;
    }
    int r = stat(path, &st);
    glibc_trace("stat(\"%s\") = %d", path, r);
    if (r)
        return (int)g_fail_nsk();
    fill_stat(out, &st);
    return 0;
}

int g_lstat(const char *path, struct g_stat *out) { return g_stat(path, out); }

int g_fstat64(int fd, struct g_stat *out)
{
    struct stat st = { 0 };
    if (rknpu_dev_fd(fd)) {
        memset(out, 0, sizeof(*out));
        out->st_mode = S_IFCHR | 0666;
        out->st_rdev = (226UL << 8) | (unsigned)(fd & 0xff);    /* a DRM node */
        return 0;
    }
    if (fd >= 0 && fd <= 2) {
        st.st_mode = S_IFCHR;
    } else if (fstat(fd, &st)) {
        /* a server without _IO_STAT: the size is what seeking tells */
        long here = lseek(fd, 0, SEEK_CUR), end = here < 0 ? -1 : lseek(fd, 0, SEEK_END);
        if (end < 0)
            return (int)g_fail(G_EBADF);
        lseek(fd, here, SEEK_SET);
        st.st_mode = S_IFREG;
        st.st_size = end;
    }
    fill_stat(out, &st);
    return 0;
}

/* glibc before 2.33 had stat() as an inline call of these, with a version */
int g___xstat(int ver, const char *path, struct g_stat *out) { (void)ver; return g_stat(path, out); }
int g___lxstat(int ver, const char *path, struct g_stat *out) { (void)ver; return g_stat(path, out); }
int g___fxstat(int ver, int fd, struct g_stat *out) { (void)ver; return g_fstat64(fd, out); }

int g_access(const char *path, int mode)
{
    if (rknpu_dev_path(path)) {
        struct g_stat st;
        int r = rknpu_dev_stat(path, &st);
        return r < 0 ? (int)g_fail(-r) : 0;
    }
    int r = access(path, mode);
    glibc_trace("access(\"%s\", %d) = %d", path, mode, r);
    return r ? (int)g_fail_nsk() : 0;
}

int g_mkdir(const char *path, unsigned mode)
{
    glibc_trace("mkdir(\"%s\")", path);
    return mkdir(path, (int)mode) ? (int)g_fail_nsk() : 0;
}

int g_remove(const char *path)
{
    glibc_trace("remove(\"%s\")", path);
    return remove(path) ? (int)g_fail_nsk() : 0;
}

int g_rename(const char *from, const char *to)
{
    glibc_trace("rename(\"%s\", \"%s\")", from, to);
    return rename(from, to) ? (int)g_fail_nsk() : 0;
}

int g_rmdir(const char *path) { return g_remove(path); }

int g_unlinkat(int dirfd, const char *path, int flags)
{
    (void)flags;
    if (dirfd != G_AT_FDCWD && path[0] != '/') {
        STUB("directory %d, \"%s\": only absolute paths", dirfd, path);
        return (int)g_fail(G_ENOTSUP);
    }
    return g_remove(path);
}

long g_readlink(const char *path, char *buf, size_t size)
{
    if (rknpu_dev_path(path)) {
        int r = rknpu_dev_readlink(path, buf, size);
        return r < 0 ? g_fail(-r) : r;
    }
    glibc_trace("readlink(\"%s\"): not a link", path);
    return g_fail(G_EINVAL);                    /* NSK's file systems have no links */
}

char *g_realpath(const char *path, char *resolved)
{
    struct g_stat st;
    if (path[0] != '/' || g_stat(path, &st))
        return 0;
    if (!resolved && !(resolved = malloc(4096)))
        return 0;
    snprintf(resolved, 4096, "%s", path);
    return resolved;
}

char *g_getcwd(char *buf, size_t size)
{
    if (!buf)
        buf = malloc(size = size ? size : 2);
    if (!buf || size < 2) {
        g_fail(G_ERANGE);
        return 0;
    }
    buf[0] = '/';                               /* NSK has no current directory */
    buf[1] = 0;
    return buf;
}

/* What NSK's file systems do not have. */
int g_chdir(const char *path) { STUB("\"%s\": ENOSYS", path); return (int)g_fail(G_ENOSYS); }
int g_link(const char *a, const char *b) { STUB("\"%s\", \"%s\": ENOSYS", a, b); return (int)g_fail(G_ENOSYS); }
int g_symlink(const char *a, const char *b) { STUB("\"%s\", \"%s\": ENOSYS", a, b); return (int)g_fail(G_ENOSYS); }
int g_truncate(const char *path, long len) { STUB("\"%s\", %ld: ENOSYS", path, len); return (int)g_fail(G_ENOSYS); }
int g_chmod(const char *path, unsigned mode) { STUB("\"%s\", 0%o: nothing done", path, mode); return 0; }
int g_chown(const char *path, unsigned u, unsigned g) { STUB("\"%s\", %u, %u: nothing done", path, u, g); return 0; }
int g_fchmod(int fd, unsigned mode) { STUB("%d, 0%o: nothing done", fd, mode); return 0; }
int g_fchmodat(int d, const char *path, unsigned mode, int f) { (void)d; (void)f; STUB("\"%s\", 0%o: nothing done", path, mode); return 0; }
int g_utimensat(int d, const char *path, const void *t, int f) { (void)d; (void)t; (void)f; STUB("\"%s\": nothing done", path ? path : ""); return 0; }
int g___xmknod(int ver, const char *path, unsigned mode, void *dev) { (void)ver; (void)dev; STUB("\"%s\", 0%o: ENOSYS", path, mode); return (int)g_fail(G_ENOSYS); }
int g_statvfs(const char *path, void *buf) { (void)buf; STUB("\"%s\": ENOSYS", path); return (int)g_fail(G_ENOSYS); }
long g_sendfile(int out, int in, long *off, size_t n) { (void)off; STUB("%d <- %d, %lu bytes: ENOSYS", out, in, (unsigned long)n); return g_fail(G_ENOSYS); }

long g_fpathconf(int fd, int name)
{
    switch (name) {
    case 3: return 255;                         /* _PC_NAME_MAX */
    case 4: return 4096;                        /* _PC_PATH_MAX */
    }
    STUB("%d, name %d: -1", fd, name);
    return g_fail(G_EINVAL);
}

/* ---- directories ---------------------------------------------------------------------- */

struct g_dir {
    DIR    *nsk;                    /* NULL: one of the device layer's */
    int     index;
    char    path[96];
    struct g_dirent de;
};

struct g_dir *g_opendir(const char *path)
{
    struct g_dir *d = calloc(1, sizeof(*d));
    if (!d) {
        g_fail(G_ENOMEM);
        return 0;
    }
    snprintf(d->path, sizeof(d->path), "%s", path);
    if (rknpu_dev_path(path)) {
        struct g_stat st;
        int r = rknpu_dev_stat(path, &st);
        if (r < 0 || (st.st_mode & S_IFMT) != S_IFDIR) {
            free(d);
            g_fail(r < 0 ? -r : 20);            /* ENOTDIR */
            return 0;
        }
        return d;
    }
    d->nsk = opendir(path);
    glibc_trace("opendir(\"%s\")%s", path, d->nsk ? "" : " failed");
    if (!d->nsk) {
        free(d);
        g_fail_nsk();
        return 0;
    }
    return d;
}

struct g_dirent *g_readdir(struct g_dir *d)
{
    memset(&d->de, 0, sizeof(d->de));
    if (!d->nsk) {
        if (rknpu_dev_readdir(d->path, d->index, &d->de) < 0)
            return 0;
    } else {
        struct dirent *e = readdir(d->nsk);
        if (!e)
            return 0;
        d->de.d_ino = e->d_ino ? e->d_ino : 1;
        d->de.d_type = S_ISDIR(e->d_mode) ? G_DT_DIR : G_DT_REG;
        snprintf(d->de.d_name, sizeof(d->de.d_name), "%s", e->d_name);
    }
    d->de.d_off = ++d->index;
    d->de.d_reclen = sizeof(d->de);
    return &d->de;
}

int g_readdir_r(struct g_dir *d, struct g_dirent *entry, struct g_dirent **result)
{
    struct g_dirent *e = g_readdir(d);
    if (e)
        *entry = *e;
    *result = e ? entry : 0;
    return 0;
}

int g_closedir(struct g_dir *d)
{
    if (d->nsk)
        closedir(d->nsk);
    free(d);
    return 0;
}

int g_dirfd(struct g_dir *d) { STUB("\"%s\": ENOTSUP", d->path); return (int)g_fail(G_ENOTSUP); }
struct g_dir *g_fdopendir(int fd) { STUB("%d: ENOTSUP", fd); g_fail(G_ENOTSUP); return 0; }

/* ---- streams: NSK's FILE, opened here so that the path is looked at ------------------- */

FILE *g_fopen(const char *path, const char *mode)
{
    if (rknpu_dev_path(path)) {
        /* a Linux text file like /proc/cpuinfo: asked for, but a stream
         * cannot be made of what the device layer would hand out */
        int fd = rknpu_dev_open(path, mode[0] == 'r' ? 0 : 1);
        if (fd >= 0) {
            rknpu_dev_close(fd);
            fd = -G_ENOTSUP;
        }
        g_fail(-fd);
        return 0;
    }
    FILE *f = fopen(path, mode);
    glibc_trace("fopen(\"%s\", \"%s\")%s", path, mode, f ? "" : " failed");
    if (!f)
        g_fail_nsk();
    return f;
}

FILE *g_fdopen(int fd, const char *mode)
{
    STUB("%d, \"%s\": ENOSYS", fd, mode);
    g_fail(G_ENOSYS);
    return 0;
}

int g_setvbuf(FILE *f, char *buf, int mode, size_t size)
{
    (void)f; (void)buf; (void)mode; (void)size; /* NSK's streams write through as it is */
    return 0;
}

/* ---- ioctl, poll ----------------------------------------------------------------------- */

int g_ioctl(int fd, unsigned long request, void *arg)
{
    if (rknpu_dev_fd(fd)) {
        long r = rknpu_dev_ioctl(fd, request, arg);
        return r < 0 ? (int)g_fail((int)-r) : (int)r;
    }
    rknpu_dev_note_ioctl(fd, request, arg);
    return (int)g_fail(G_ENOTTY);
}

int g_poll(struct g_pollfd *fds, unsigned long n, int timeout)
{
    for (unsigned long i = 0; i < n; i++)
        if (rknpu_dev_fd(fds[i].fd)) {
            int r = rknpu_dev_poll(fds, (int)n, timeout);
            return r < 0 ? (int)g_fail(-r) : r;
        }
    STUB("%lu descriptors (first %d), timeout %d: all reported ready", n, n ? fds[0].fd : -1, timeout);
    for (unsigned long i = 0; i < n; i++)
        fds[i].revents = fds[i].events;
    return (int)n;
}

/* ---- memory ------------------------------------------------------------------------------ */

void *g_mmap(void *addr, size_t len, int prot, int flags, int fd, long offset)
{
    if (!(flags & G_MAP_ANONYMOUS) && rknpu_dev_fd(fd)) {
        long r = rknpu_dev_mmap(len, prot, flags, fd, offset);
        if (r < 0 && r > -4096) {
            g_fail((int)-r);
            return MAP_FAILED;
        }
        return (void *)r;
    }
    if (flags & G_MAP_FIXED) {
        STUB("MAP_FIXED at %p, %lu bytes: ENOMEM", addr, (unsigned long)len);
        g_fail(G_ENOMEM);
        return MAP_FAILED;
    }
    void *p = mmap(0, len, PROT_READ | PROT_WRITE | ((prot & G_PROT_EXEC) ? PROT_EXEC : 0),
                   MAP_ANON | MAP_PRIVATE, NOFD, 0);
    if (p == MAP_FAILED) {
        g_fail_nsk();
        return MAP_FAILED;
    }
    if (!(flags & G_MAP_ANONYMOUS)) {
        /* a file: NSK maps no files, so this is a private copy of its bytes */
        if ((flags & G_MAP_SHARED) && (prot & 2))
            STUB("a shared writable mapping of descriptor %d: changes do not reach the file", fd);
        long here = lseek(fd, 0, SEEK_CUR);
        size_t done = 0;
        if (here < 0 || lseek(fd, offset, SEEK_SET) != offset) {
            munmap(p, len);
            g_fail(G_ENODEV);
            return MAP_FAILED;
        }
        while (done < len) {
            long r = read(fd, (char *)p + done, len - done > 65536 ? 65536 : len - done);
            if (r <= 0)
                break;                          /* past the end: zeros */
            done += (size_t)r;
        }
        lseek(fd, here, SEEK_SET);
        glibc_trace("mmap(file %d, offset %ld, %lu bytes) = %p, a copy", fd, offset, (unsigned long)len, p);
    }
    return p;
}

int g_munmap(void *addr, size_t len)
{
    if (rknpu_dev_munmap(addr, len) == 1)
        return 0;
    return munmap(addr, len) ? (int)g_fail_nsk() : 0;
}
