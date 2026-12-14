/*
 * I/O messages, shaped like QNX's <sys/iomsg.h>: what write() sends to a
 * resource manager. NSK has single-part messages for now, so the data
 * follows the header in the same buffer (QNX sends them as two parts).
 */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <stdint.h>

#define _IO_CONNECT     0x100
#define _IO_READ        0x101
#define _IO_WRITE       0x102
#define _IO_CLOSE       0x10b
#define _IO_SYNC        0x116       /* fsync(): same layout as _io_close */
#define _IO_STAT        0x104       /* fstat(): replies with a struct _io_stat_reply */
#define _IO_LSEEK       0x109       /* lseek(): struct _io_lseek; replies with the new offset (8 bytes) */
#define _IO_NOTIFY      0x105       /* select(): struct _io_notify; replies with what is ready */
#define _IO_DEVCTL      0x106       /* devctl(): struct _io_devctl, then the data */
#define _IO_MSG         0x113       /* a manager's own messages: struct _io_msg, mgrid says whose */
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

/* _IO_WRITE_BIG (an NSK addition): the same message with up to
 * IO_WRITE_BIG_MAX bytes of data, for file servers, where 480 bytes at a
 * time would mean a disk command for each sector. A server that does not
 * know it answers with an error, and write() then goes back to _IO_WRITE. */
#define _IO_WRITE_BIG       0x1f2
#define IO_WRITE_BIG_MAX    65536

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

/* devctl(): a command for the device behind a descriptor, with data going
 * in, out or both, as the command's number says (user/include/devctl.h).
 * The data follows the header; the reply is a struct _io_devctl_reply and
 * then the data coming back. As QNX's, in one part. */
struct _io_devctl {
    uint16_t    type;               /* _IO_DEVCTL */
    uint16_t    combine_len;
    int32_t     dcmd;
    uint32_t    nbytes;             /* of data, each way */
    int32_t     zero;
};
struct _io_devctl_reply {
    uint32_t    zero;
    int32_t     ret_val;            /* what devctl() stores in *dev_info_ptr */
    uint32_t    nbytes;
    int32_t     zero2;
};
#define IO_DEVCTL_MAX   4096        /* data bytes per devctl */

struct _io_msg {
    uint16_t    type;               /* _IO_MSG */
    uint16_t    combine_len;
    uint16_t    mgrid;              /* _IOMGR_SPI ... */
    uint16_t    subtype;
};
#define _IOMGR_SPI      0x0c        /* user/include/hw/spi-master.h */

/* select() on a device (not a socket: those go to io-net in one message).
 * Much less than QNX's ionotify(): the server replies with the conditions
 * of `flags` that hold, as its status; if none does it replies 0 at once
 * (nowait), or holds the reply until one does. A time limit is the
 * client's TimerTimeout(): the server then finds nobody to reply to. */
struct _io_notify {
    uint16_t    type;               /* _IO_NOTIFY */
    uint16_t    combine_len;
    uint32_t    flags;              /* _NOTIFY_COND_INPUT */
    uint32_t    nowait;
    uint32_t    zero;
};
#define _NOTIFY_COND_INPUT  0x10000000u     /* there is something to read */
#ifdef __cplusplus
}
#endif
