#pragma once
#include <sys/types.h>
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#define F_OK 0
#define R_OK 4
#define W_OK 2
#define X_OK 1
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
int  usleep(unsigned long usec);
