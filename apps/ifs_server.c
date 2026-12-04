/*
 * The image filesystem as a server: what open(), read(), readdir() and
 * close() on files talk to. It is registered as "/" with the path manager,
 * so it gets every path no other server claims.
 *
 * It runs as a kernel thread because the image is part of the kernel (in
 * QNX, procnto serves /proc/boot the same way), but it is an ordinary
 * message server: per-open state is kept by the client's connection id.
 * Read only.
 */
#include "kernel.h"
#include "iomsg.h"

#define MAX_OPEN 16

static struct open_file {
    int             coid;           /* 0: free */
    struct ifs_entry e;
    uint32_t        offset;         /* files: read position */
    uint32_t        dirpos;         /* directories: iteration position */
} opens[MAX_OPEN];

static struct open_file *find(int coid)
{
    for (int i = 0; i < MAX_OPEN; i++)
        if (opens[i].coid == coid)
            return &opens[i];
    return 0;
}

/* The next entry directly inside directory o->e.path, or 0 at the end. */
static int next_child(struct open_file *o, struct dirent *d)
{
    const char *dir = o->e.path;
    size_t dlen = strlen(dir);
    struct ifs_entry e;

    while (ifs_next(&o->dirpos, &e)) {
        const char *name = e.path;
        if (dlen) {
            if (strncmp(name, dir, dlen) || name[dlen] != '/')
                continue;
            name += dlen + 1;
        }
        if (!*name)
            continue;                       /* the directory itself */
        size_t n = strlen(name);
        int nested = 0;
        for (size_t i = 0; i < n; i++)
            nested |= name[i] == '/';
        if (nested || n >= sizeof(d->d_name))
            continue;
        memset(d, 0, sizeof(*d));
        d->d_ino = e.ino;
        d->d_mode = e.mode;
        d->d_size = e.size;
        d->d_reclen = sizeof(*d);
        d->d_namelen = (uint16_t)n;
        memcpy(d->d_name, name, n);
        return 1;
    }
    return 0;
}

void *ifs_server(void *arg)
{
    (void)arg;
    int chid = ChannelCreate(0);
    static union {
        uint16_t           type;
        struct _io_connect connect;
        struct _io_read    rd;
        struct _io_lseek   seek;
        char               raw[sizeof(struct _io_connect) + IO_PATH_MAX];
    } msg;
    struct _msg_info info;

    if (chid < 0 || nsk_path_attach("/", chid) < 0) {
        kprintf("ifs-server: cannot register /\n");
        return 0;
    }
    for (;;) {
        int rcvid = MsgReceive(chid, &msg, sizeof(msg), &info);
        if (rcvid == 0) {                   /* a client ended without closing its files */
            struct _pulse *p = (struct _pulse *)&msg;
            struct open_file *gone = p->code == _PULSE_CODE_DISCONNECT ?
                                     find(p->value.sival_int) : 0;
            if (gone && p->value.sival_int)
                gone->coid = 0;
            continue;
        }
        if (rcvid < 0)
            continue;
        struct open_file *o = find(info.coid);

        switch (msg.type) {
        case _IO_CONNECT: {
            struct ifs_entry e;
            msg.raw[sizeof(msg.raw) - 1] = 0;
            int missing = ifs_lookup(msg.raw + sizeof(msg.connect), &e) != 0;
            if (msg.connect.subtype != _IO_CONNECT_OPEN || (msg.connect.ioflag & 0x100) ||
                (!missing && (msg.connect.ioflag & 0x603))) {
                MsgError(rcvid, EROFS);     /* unlink, rename, mkdir, create; an existing file for writing */
                break;
            }
            if (missing) {
                MsgError(rcvid, ENOENT);
                break;
            }
            if (!o)                         /* a connection id is reused after a close */
                o = find(0);
            if (!o) {
                MsgError(rcvid, ENFILE);
                break;
            }
            o->coid = info.coid;
            o->e = e;
            o->offset = o->dirpos = 0;
            MsgReply(rcvid, 0, 0, 0);
            break;
        }
        case _IO_READ:
            if (!o) {
                MsgError(rcvid, EBADF);
            } else if (S_ISDIR(o->e.mode)) {
                struct dirent d;
                if (next_child(o, &d))
                    MsgReply(rcvid, sizeof(d), &d, sizeof(d));
                else
                    MsgReply(rcvid, 0, 0, 0);
            } else if (msg.rd.xtype == _IO_XTYPE_READDIR) {
                MsgError(rcvid, EINVAL);    /* not a directory */
            } else {
                uint32_t left = o->e.size - o->offset;
                uint32_t n = msg.rd.nbytes < left ? msg.rd.nbytes : left;
                MsgReply(rcvid, n, o->e.data + o->offset, n);   /* straight from the image */
                o->offset += n;
            }
            break;
        case _IO_LSEEK:
            if (!o || S_ISDIR(o->e.mode)) {
                MsgError(rcvid, !o ? EBADF : EISDIR);
            } else {
                struct _io_lseek *ls = (struct _io_lseek *)&msg;
                int64_t pos = ls->whence == 0 ? ls->offset : ls->whence == 1 ? o->offset + ls->offset :
                              ls->whence == 2 ? (int64_t)o->e.size + ls->offset : -1;
                if (pos < 0 || pos > (int64_t)o->e.size) {
                    MsgError(rcvid, EINVAL);    /* a read-only file cannot grow */
                } else {
                    uint64_t now = o->offset = (uint32_t)pos;
                    MsgReply(rcvid, 0, &now, sizeof(now));
                }
            }
            break;
        case _IO_STAT:
            if (!o) {
                MsgError(rcvid, EBADF);
            } else {
                struct _io_stat_reply st = { o->e.mode, o->e.ino, o->e.size };
                MsgReply(rcvid, 0, &st, sizeof(st));
            }
            break;
        case _IO_CLOSE:
            if (o)
                o->coid = 0;
            MsgReply(rcvid, 0, 0, 0);
            break;
        case _IO_WRITE:
            MsgError(rcvid, EROFS);
            break;
        default:
            MsgError(rcvid, ENOSYS);
        }
    }
}
