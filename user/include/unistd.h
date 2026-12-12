#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <sys/types.h>
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#define F_OK 0
#define R_OK 4
#define W_OK 2
#define X_OK 1
/* What of POSIX's options is here, for code that asks: clock_gettime() and
 * the timers, CLOCK_MONOTONIC, threads. */
#define _POSIX_TIMERS           200809L
#define _POSIX_MONOTONIC_CLOCK  200809L
#define _POSIX_THREADS          200809L
#define STDIN_FILENO  0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2
off_t lseek(int fd, off_t offset, int whence);      /* an _IO_LSEEK message; ESPIPE on devices */
int access(const char *path, int mode);             /* existence only: there are no users */
int isatty(int fd);
unsigned sleep(unsigned seconds);
unsigned alarm(unsigned seconds);   /* ends the process when it expires (no signals): see time.c */
void _exit(int status) __attribute__((noreturn));
int fsync(int fd);
void sync(void);
int unlink(const char *path);
int mkdir(const char *path, int mode);            /* <sys/stat.h> in POSIX; errno EEXIST if it is there */
int rename(const char *from, const char *to);     /* <stdio.h> in ISO C; here for brevity */
#include <stddef.h>

long write(int fd, const void *buf, size_t n);      /* an _IO_WRITE message */
long read(int fd, void *buf, size_t n);             /* an _IO_READ message; may block */
int  close(int fd);
int  getpid(void);
/* sysconf(): the page size and the number of CPUs; -1 and EINVAL for the rest. */
#define _SC_PAGESIZE          1
#define _SC_PAGE_SIZE         _SC_PAGESIZE
#define _SC_NPROCESSORS_CONF  2
#define _SC_NPROCESSORS_ONLN  3
long sysconf(int name);
int  usleep(unsigned long usec);
#ifdef __cplusplus
}
#endif
