/*
 * I/O messages, shaped like QNX's <sys/iomsg.h>: what write() sends to a
 * resource manager. NSK has single-part messages for now, so the data
 * follows the header in the same buffer (QNX sends them as two parts).
 */
#pragma once
#include <stdint.h>

#define _IO_CONNECT     0x100
#define _IO_READ        0x101
#define _IO_WRITE       0x102
#define _IO_CLOSE       0x10b
#define _IO_SYNC        0x116       /* fsync(): same layout as _io_close */
#define _IO_STAT        0x104       /* fstat(): replies with a struct _io_stat_reply */
#define _IO_LSEEK       0x109       /* lseek(): struct _io_lseek; replies with the new offset (8 bytes) */
#define _IO_CONNECT_OPEN   0         /* _io_connect.subtype */
#define _IO_CONNECT_UNLINK 3
#define _IO_CONNECT_RENAME 4        /* a second path, the new name, follows the first */
#define _IO_CONNECT_MKDIR  5        /* QNX: _IO_CONNECT_MKNOD with S_IFDIR */
#define _IO_XTYPE_READDIR 2         /* _io_read.xtype: read directory entries */
#define IO_PATH_MAX     128
#define IO_WRITE_MAX    480         /* data bytes per message */

struct _io_write {
    uint16_t    type;               /* _IO_WRITE */
    uint16_t    combine_len;        /* sizeof(struct _io_write) */
    uint32_t    nbytes;
    uint32_t    xtype;
    uint32_t    zero;
};
/* The server replies with status = number of bytes written, no data. */

struct _io_read {
    uint16_t    type;               /* _IO_READ */
    uint16_t    combine_len;        /* sizeof(struct _io_read) */
    uint32_t    nbytes;             /* at most this many */
    uint32_t    xtype;
    uint32_t    zero;
};
/* The server replies with status = number of bytes read, and the bytes as
 * the reply data. It may hold the reply back until there is something. */

/* open(): after the path manager has found the server, the C library
 * sends it the path. The server keeps whatever it needs per open, keyed
 * by the coid in _msg_info, and replies with status 0 or -errno. (A cut
 * down version of QNX's _io_connect.) */
struct _io_connect {
    uint16_t    type;               /* _IO_CONNECT */
    uint16_t    subtype;
    uint32_t    ioflag;             /* O_RDONLY ... */
    uint16_t    path_len;           /* with the terminating 0 */
    uint16_t    zero;
    /* the full path, as given to open(), follows */
};

struct _io_close {
    uint16_t    type;               /* _IO_CLOSE */
    uint16_t    combine_len;
    uint32_t    zero;
};

/* One directory entry, the reply to _IO_READ with _IO_XTYPE_READDIR.
 * d_mode and d_size are NSK additions so that ls needs no stat(). */
struct dirent {
    uint32_t    d_ino;
    uint32_t    d_mode;
    uint32_t    d_size;
    uint16_t    d_reclen;
    uint16_t    d_namelen;
    char        d_name[64];
};

struct _io_lseek {
    uint16_t    type;               /* _IO_LSEEK */
    uint16_t    combine_len;
    uint16_t    whence;             /* SEEK_SET 0, SEEK_CUR 1, SEEK_END 2 */
    uint16_t    zero;
    int64_t     offset;
};

/* What a server tells about an open file: the reply to _IO_STAT. */
struct _io_stat_reply {
    uint32_t    mode;               /* S_IFREG, S_IFDIR, S_IFCHR | permissions */
    uint32_t    ino;
    uint64_t    size;
};
