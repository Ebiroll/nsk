/* File status. Only what the servers can tell: type, permissions, size. */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <sys/types.h>

#define S_IFMT   0170000
#define S_IFDIR  0040000
#define S_IFCHR  0020000
#define S_IFREG  0100000
#define S_IFLNK  0120000
#define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)
#define S_ISREG(m) (((m) & S_IFMT) == S_IFREG)
#define S_ISLNK(m) (((m) & S_IFMT) == S_IFLNK)
#define S_ISCHR(m) (((m) & S_IFMT) == S_IFCHR)

struct stat {
    mode_t      st_mode;
    uint32_t    st_ino;
    off_t       st_size;
    int         st_nlink;
};

int stat(const char *path, struct stat *st);
int fstat(int fd, struct stat *st);     /* an _IO_STAT message; ENOSYS from servers without it */
int mkdir(const char *path, int mode);
#ifdef __cplusplus
}
#endif
