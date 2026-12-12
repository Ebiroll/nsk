/* user/solib/glibc_*.c: the C library a Linux/glibc aarch64 shared object
 * expects, on top of NSK's.
 *
 * A library built for Linux imports functions by their glibc names and uses
 * them with glibc's layouts and numbers: struct stat, struct dirent, the
 * pthread types, errno values, open() and mmap() flags. NSK's C library has
 * its own (QNX-like) ones. So every imported name is in one table
 * (glibc_tab.c) and stands for either the NSK function itself, where the two
 * agree (memcpy, malloc, sin, FILE * as an opaque pointer), or a function
 * g_<name> here that translates.
 *
 * Inside this directory "struct g_xxx" is glibc's layout of struct xxx.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>

/* the table: a function or object by its glibc name, NULL if not there */
void *glibc_lookup(const char *name);
int   glibc_table_size(void);

/* ---- what is said on stderr ---------------------------------------------------- */

/* 0: only stubs (once each) and device requests. 1: also every file the
 * libraries open or ask about, every getenv(). */
extern int glibc_verbose;

/* A function that is not really implemented says so the first time it is
 * called, with its arguments, and is remembered for glibc_stubs_called(). */
void glibc_stub_log(int *once, const char *func, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
#define STUB(...) do { static int once_; if (!once_) glibc_stub_log(&once_, __func__, __VA_ARGS__); } while (0)
int  glibc_stubs_called(const char **names, int max);
void glibc_trace(const char *fmt, ...) __attribute__((format(printf, 1, 2)));      /* with glibc_verbose */

/* ---- errno --------------------------------------------------------------------- */

/* __errno_location() is NSK's errno; what is stored there for a library to
 * read is Linux's number. */
int  g_errno_from_nsk(int e);
long g_fail(int linux_errno);           /* errno = it; returns -1 */
long g_fail_nsk(void);                  /* translate the errno NSK just set; returns -1 */

#define G_ENOENT    2
#define G_EIO       5
#define G_EBADF     9
#define G_ENOMEM    12
#define G_EACCES    13
#define G_ENODEV    19
#define G_EINVAL    22
#define G_ENOTTY    25
#define G_ERANGE    34
#define G_ENOSYS    38
#define G_EILSEQ    84
#define G_ENOTSUP   95

/* ---- environment --------------------------------------------------------------- */

int   glibc_setenv(const char *assignment);     /* "NAME=value", kept by pointer */

/* ---- files --------------------------------------------------------------------- */

struct g_timespec { long tv_sec, tv_nsec; };
struct g_stat {                         /* aarch64: 128 bytes */
    uint64_t    st_dev, st_ino;
    uint32_t    st_mode, st_nlink, st_uid, st_gid;
    uint64_t    st_rdev, __pad1;
    int64_t     st_size;
    int32_t     st_blksize, __pad2;
    int64_t     st_blocks;
    struct g_timespec st_atim, st_mtim, st_ctim;
    int32_t     __unused[2];
};
struct g_dirent {
    uint64_t    d_ino;
    int64_t     d_off;
    uint16_t    d_reclen;
    uint8_t     d_type;
    char        d_name[256];
};
#define G_DT_CHR    2
#define G_DT_DIR    4
#define G_DT_REG    8

#define G_O_ACCMODE     3
#define G_O_CREAT       0100
#define G_O_EXCL        0200
#define G_O_TRUNC       01000
#define G_O_APPEND      02000
#define G_PROT_EXEC     4
#define G_MAP_SHARED    1
#define G_MAP_FIXED     0x10
#define G_MAP_ANONYMOUS 0x20
#define G_AT_FDCWD      (-100)

struct g_pollfd { int fd; short events, revents; };

/* ---- the NPU and what else a Linux system has in /dev, /sys and /proc -------- */

/* rknpu_dev.c. Everything returns a Linux errno as a negative number on
 * failure. See the top of that file. */
extern int rknpu_dev_fake;              /* 1: pretend the device nodes are there (rknn_load --fake-dev) */
int   rknpu_dev_path(const char *path);                 /* is this path the device layer's? */
int   rknpu_dev_fd(int fd);                             /* is this descriptor? */
int   rknpu_dev_open(const char *path, int flags);
int   rknpu_dev_stat(const char *path, struct g_stat *st);
int   rknpu_dev_readdir(const char *path, int index, struct g_dirent *de);     /* 0, or -ENOENT at the end */
int   rknpu_dev_readlink(const char *path, char *buf, size_t size);
int   rknpu_dev_close(int fd);
long  rknpu_dev_read(int fd, void *buf, size_t n);
long  rknpu_dev_write(int fd, const void *buf, size_t n);
long  rknpu_dev_ioctl(int fd, unsigned long request, void *arg);
long  rknpu_dev_mmap(size_t len, int prot, int flags, int fd, long offset);    /* the address */
int   rknpu_dev_munmap(void *addr, size_t len);         /* 1 if it was the device layer's */
int   rknpu_dev_poll(struct g_pollfd *fds, int n, int timeout);
void  rknpu_dev_note_ioctl(int fd, unsigned long request, void *arg);          /* log one on a non-device fd */
int   rknpu_dev_requests(void);                         /* how many were made */
