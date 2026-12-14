/*
 * devb-sdmmc: the SD card as a file server. One process holds the block
 * driver (sdhci.c) and the FAT filesystem (FatFs, third_party/fatfs), and
 * registers the card's first FAT partition as /sd. A card with no FAT
 * partition, as on the ROCK 5B with a Linux card, may have an ext2/3/4 one: that is served
 * read-only (ext4.c). In QNX these are
 * devb-sdmmc-bcm2711 and the fs-dos.so it loads, also in one process.
 *
 * Programs use it with open, read, write, close, opendir, readdir, unlink
 * and rename; each is a message (include/iomsg.h). A file is flushed to the
 * card when it is closed, or by fsync()/sync(). Nothing else is cached, so
 * with no file open for writing the card can lose power at any time.
 *
 * Started with I/O privilege, the controller's register base in arg0.
 */
#ifdef __USAGE
%C - the SD card as a file server, /sd (started by init)

runio %C <controller base> [clock]
FAT read and write; ext2/3/4 read only.
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <nsk.h>
#include "iomsg.h"
#include "sdhci.h"
#include "ext4.h"
#include "part.h"
#include "ff.h"
#include "diskio.h"
#include <time.h>

/* FatFs asks for the time of a file it writes: the real-time clock, in UTC.
 * While nobody has set the clock, a fixed day (FAT has no "unknown"). */
DWORD get_fattime(void)
{
    time_t now = time(0);
    struct tm tm;

    gmtime_r(&now, &tm);
    if (tm.tm_year < 100 || tm.tm_year > 207)
        return (DWORD)(2026 - 1980) << 25 | 1u << 21 | 1u << 16;
    return (DWORD)(tm.tm_year - 80) << 25 | (DWORD)(tm.tm_mon + 1) << 21 | (DWORD)tm.tm_mday << 16 |
           (DWORD)tm.tm_hour << 11 | (DWORD)tm.tm_min << 5 | (DWORD)(tm.tm_sec / 2);
}

/* The same code is devb-umass, a USB disk at /usb (umass.c is its block
 * driver): the Makefile gives it these two. */
#ifndef MOUNT
#define MOUNT           "/sd"
#endif
#ifndef FS_NAME
#define FS_NAME         "devb-sdmmc"
#endif
#define S_IFDIR         0040000         /* <dirent.h> has its own DIR; FatFs's is used here */
#define S_IFREG         0100000
#define MAX_OPEN        8
#ifndef READ_MAX
#define READ_MAX        4096            /* bytes per read message */
#endif
#ifndef WRITE_MAX
#define WRITE_MAX       IO_WRITE_MAX    /* bytes per write message; more than that: _IO_WRITE_BIG too */
#endif

/* ---- FatFs's view of the disk --------------------------------------------- */

DSTATUS disk_initialize(BYTE drive) { (void)drive; return 0; }  /* done in main */
DSTATUS disk_status(BYTE drive)     { (void)drive; return 0; }

DRESULT disk_read(BYTE drive, BYTE *buf, LBA_t sector, UINT count)
{
    (void)drive;
    return sd_read((uint32_t)sector, buf, count) ? RES_ERROR : RES_OK;
}

static FATFS fs;

DRESULT disk_write(BYTE drive, const BYTE *buf, LBA_t sector, UINT count)
{
    (void)drive;
    if (!sd_write((uint32_t)sector, buf, count))
        return RES_OK;
    /* FatFs keeps a sector it could not write, tries again before every
     * later read, and so fails those too: one refused write would make the
     * whole card unreadable. Drop it; the caller still gets the error. */
    static int said;
    if (!said++)
        printf(FS_NAME ": writing to the card failed; the change is lost\n");
    fs.wflag = 0;
    return RES_ERROR;
}

DRESULT disk_ioctl(BYTE drive, BYTE cmd, void *buf)
{
    (void)drive;
    switch (cmd) {
#ifdef DISK_SYNC
    case CTRL_SYNC:        return sd_sync() ? RES_ERROR : RES_OK;   /* the driver gathers writes */
#else
    case CTRL_SYNC:        return RES_OK;       /* every write is on the card when it returns */
#endif
    case GET_SECTOR_COUNT: *(LBA_t *)buf = (LBA_t)sd_sectors(); return RES_OK;
    case GET_SECTOR_SIZE:  *(WORD *)buf = 512; return RES_OK;
    case GET_BLOCK_SIZE:   *(DWORD *)buf = 1; return RES_OK;
    }
    return RES_PARERR;
}

/* ---- the server -------------------------------------------------------------- */

struct open_file {
    int  coid;                          /* 0: free */
    int  is_dir;
    FIL  file;
    DIR  dir;
};
static struct open_file files[MAX_OPEN];

static struct open_file *find(int coid)
{
    for (int i = 0; i < MAX_OPEN; i++)
        if (files[i].coid == coid)
            return &files[i];
    return 0;
}

static void release(struct open_file *o)
{
    if (o->is_dir)
        f_closedir(&o->dir);
    else
        f_close(&o->file);              /* writes what is still buffered */
    o->coid = 0;
}

static int fat_errno(FRESULT r)
{
    switch (r) {
    case FR_OK:             return 0;
    case FR_NO_FILE:
    case FR_NO_PATH:
    case FR_INVALID_NAME:   return ENOENT;
    case FR_EXIST:          return EEXIST;
    case FR_DENIED:
    case FR_WRITE_PROTECTED: return EPERM;
    case FR_TOO_MANY_OPEN_FILES: return ENFILE;
    case FR_DISK_ERR:
    case FR_INT_ERR:
    case FR_NOT_READY:      return EIO;
    default:                return EINVAL;
    }
}

/* "/sd/a/b" -> "/a/b"; 0 if the path is not ours. */
static const char *strip(const char *path)
{
    size_t n = strlen(MOUNT);
    if (strncmp(path, MOUNT, n) || (path[n] && path[n] != '/'))
        return 0;
    return path[n] ? path + n : "/";
}

static int do_open(struct open_file *o, const char *path, uint32_t flags)
{
    FILINFO st;
    FRESULT r;

    if (!strcmp(path, "/") || (f_stat(path, &st) == FR_OK && (st.fattrib & AM_DIR))) {
        if ((flags & 3) != O_RDONLY)
            return EISDIR;
        o->is_dir = 1;
        return fat_errno(f_opendir(&o->dir, path));
    }
    BYTE mode = (flags & 3) == O_RDONLY ? FA_READ : (flags & 3) == O_WRONLY ? FA_WRITE :
                FA_READ | FA_WRITE;
    if (flags & O_CREAT)
        mode |= flags & O_EXCL ? FA_CREATE_NEW : flags & O_TRUNC ? FA_CREATE_ALWAYS :
                flags & O_APPEND ? FA_OPEN_APPEND : FA_OPEN_ALWAYS;
    else if (flags & O_APPEND)
        mode |= FA_OPEN_APPEND & ~FA_OPEN_ALWAYS;   /* seek to the end, do not create */
    o->is_dir = 0;
    r = f_open(&o->file, path, mode);
    if (r == FR_OK && (flags & O_TRUNC) && !(flags & O_CREAT) && (mode & FA_WRITE))
        r = f_truncate(&o->file);
    if (r == FR_OK && (flags & O_APPEND))
        r = f_lseek(&o->file, f_size(&o->file));
    return fat_errno(r);
}

static int next_entry(struct open_file *o, struct dirent *d)
{
    FILINFO st;
    FRESULT r = f_readdir(&o->dir, &st);
    if (r != FR_OK) {
        printf(FS_NAME ": reading a directory failed (FatFs error %d)\n", (int)r);
        return 0;
    }
    if (!st.fname[0])
        return 0;
    size_t n = strlen(st.fname);
    if (n >= sizeof(d->d_name))
        n = sizeof(d->d_name) - 1;
    memset(d, 0, sizeof(*d));
    d->d_mode = st.fattrib & AM_DIR ? S_IFDIR | 0755 : S_IFREG | (st.fattrib & AM_RDO ? 0444 : 0644);
    d->d_size = (uint32_t)st.fsize;
    d->d_reclen = sizeof(*d);
    d->d_namelen = (uint16_t)n;
    memcpy(d->d_name, st.fname, n);
    return 1;
}

/* ---- the same card, when its partition is ext2/3/4: read-only ------------------ */

static int sd_rd(uint64_t sector, void *buf, unsigned count)
{
    return sd_read((uint32_t)sector, buf, count);
}

/* Looks for an ext2/3/4 file system: in the partitions, or on the whole disk. */
static int find_ext4(void)
{
    struct part pt[16];
    int n = part_scan(sd_rd, pt, 16);
    for (int i = 0; i < n; i++)
        if (!ext4_probe(sd_rd, pt[i].start) && !ext4_mount(sd_rd, pt[i].start))
            return 1;
    if (n <= 0 && !ext4_probe(sd_rd, 0) && !ext4_mount(sd_rd, 0))
        return 1;
    return 0;
}

struct ext_file {
    int             coid;               /* 0: free */
    struct ext4_ino ino;
    uint64_t        pos;                /* the read position, or the directory position */
};
static struct ext_file efiles[MAX_OPEN];

static struct ext_file *efind(int coid)
{
    for (int i = 0; i < MAX_OPEN; i++)
        if (efiles[i].coid == coid)
            return &efiles[i];
    return 0;
}

static void serve_ext4(int chid)
{
    static union {
        uint16_t           type;
        struct _pulse      pulse;
        struct _io_connect connect;
        struct _io_read    rd;
        struct _io_lseek   seek;
        char               raw[sizeof(struct _io_connect) + 2 * IO_PATH_MAX + 32];
        char               wbuf[sizeof(struct _io_write) + IO_WRITE_MAX];
    } msg;
    static char data[READ_MAX];
    struct _msg_info info;

    for (;;) {
        int rcvid = MsgReceive(chid, &msg, sizeof(msg), &info);
        if (rcvid == 0) {
            struct ext_file *gone = msg.pulse.code == _PULSE_CODE_DISCONNECT &&
                                    msg.pulse.value.sival_int ? efind(msg.pulse.value.sival_int) : 0;
            if (gone)
                gone->coid = 0;
            continue;
        }
        if (rcvid < 0)
            continue;
        struct ext_file *o = efind(info.coid);

        switch (msg.type) {
        case _IO_CONNECT: {
            msg.raw[sizeof(msg.raw) - 1] = 0;
            const char *path = strip(msg.raw + sizeof(msg.connect));
            if (!path) {
                MsgError(rcvid, ENOENT);
            } else if (msg.connect.subtype != _IO_CONNECT_OPEN ||
                       (msg.connect.ioflag & 3) != O_RDONLY ||
                       (msg.connect.ioflag & (O_CREAT | O_TRUNC | O_APPEND))) {
                MsgError(rcvid, EROFS);         /* read-only */
            } else {
                if (o)
                    o->coid = 0;                /* a connection id is reused after a close */
                o = efind(0);
                struct ext4_ino ino;
                int e = o ? ext4_lookup(path, &ino) : -ENFILE;
                if (e < 0) {
                    MsgError(rcvid, -e);
                } else {
                    o->ino = ino;
                    o->pos = 0;
                    o->coid = info.coid;
                    MsgError(rcvid, 0);
                }
            }
            break;
        }
        case _IO_READ:
            if (!o) {
                MsgError(rcvid, EBADF);
            } else if ((o->ino.mode & EXT4_S_IFMT) == EXT4_S_IFDIR) {
                struct dirent d;
                struct ext4_ino ent;
                char name[sizeof(d.d_name)];
                int r;
                do                              /* skip . and .. */
                    r = ext4_readdir(&o->ino, &o->pos, name, sizeof(name), &ent);
                while (r > 0 && (!strcmp(name, ".") || !strcmp(name, "..")));
                if (r <= 0) {
                    MsgReply(rcvid, 0, 0, 0);
                } else {
                    unsigned type = ent.mode & EXT4_S_IFMT;
                    memset(&d, 0, sizeof(d));
                    d.d_ino = ent.ino;
                    d.d_mode = (type == EXT4_S_IFDIR ? S_IFDIR : S_IFREG) | (ent.mode & 0777);
                    d.d_size = (uint32_t)ent.size;
                    d.d_reclen = sizeof(d);
                    d.d_namelen = (uint16_t)strlen(name);
                    memcpy(d.d_name, name, d.d_namelen);
                    MsgReply(rcvid, sizeof(d), &d, sizeof(d));
                }
            } else if (msg.rd.xtype == _IO_XTYPE_READDIR) {
                MsgError(rcvid, ENOTDIR);
            } else {
                int r = ext4_read(&o->ino, o->pos, data, msg.rd.nbytes < READ_MAX ? msg.rd.nbytes : READ_MAX);
                if (r < 0) {
                    MsgError(rcvid, -r);
                } else {
                    o->pos += (uint64_t)r;
                    MsgReply(rcvid, r, data, r);
                }
            }
            break;
        case _IO_WRITE:
            MsgError(rcvid, o ? EROFS : EBADF);
            break;
        case _IO_LSEEK:
            if (!o || (o->ino.mode & EXT4_S_IFMT) == EXT4_S_IFDIR) {
                MsgError(rcvid, !o ? EBADF : EISDIR);
            } else {
                struct _io_lseek *ls = (struct _io_lseek *)&msg;
                int64_t pos = ls->whence == 0 ? ls->offset :
                              ls->whence == 1 ? (int64_t)o->pos + ls->offset :
                              ls->whence == 2 ? (int64_t)o->ino.size + ls->offset : -1;
                if (pos < 0) {
                    MsgError(rcvid, EINVAL);
                } else {
                    o->pos = (uint64_t)pos;
                    MsgReply(rcvid, 0, &o->pos, sizeof(o->pos));
                }
            }
            break;
        case _IO_STAT:
            if (!o) {
                MsgError(rcvid, EBADF);
            } else {
                int dir = (o->ino.mode & EXT4_S_IFMT) == EXT4_S_IFDIR;
                struct _io_stat_reply st = { (dir ? S_IFDIR : S_IFREG) | (o->ino.mode & 0777),
                                             o->ino.ino, dir ? 0 : o->ino.size };
                MsgReply(rcvid, 0, &st, sizeof(st));
            }
            break;
        case _IO_SYNC:
            MsgReply(rcvid, 0, 0, 0);
            break;
        case _IO_CLOSE:
            if (o)
                o->coid = 0;
            MsgReply(rcvid, 0, 0, 0);
            break;
        default:
            MsgError(rcvid, ENOSYS);
        }
    }
}

/* The controller's input clock, from the board server's line of text
 * ("... emmc2 100000000 Hz"), or 0 if there is no such server. */
static uint32_t board_clock(void)
{
    char line[128];
    int fd = open("/dev/board", O_RDONLY);
    if (fd < 0)
        return 0;
    long n = read(fd, line, sizeof(line) - 1);
    close(fd);
    line[n > 0 ? n : 0] = 0;
    char *p = strstr(line, "emmc2 ");
    return p ? (uint32_t)strtol(p + 6, 0, 10) : 0;
}

int main(void)
{
    static const char *const kinds[] = { "?", "FAT12", "FAT16", "FAT32", "exFAT" };
    static union {
        uint16_t           type;
        struct _pulse      pulse;
        struct _io_connect connect;
        struct _io_read    rd;
        struct _io_write   wr;
        struct _io_lseek   seek;
        char               raw[sizeof(struct _io_connect) + 2 * IO_PATH_MAX + 32];
        char               wbuf[sizeof(struct _io_write) + WRITE_MAX];
    } msg;
    static char data[READ_MAX];
    struct _msg_info info;

    pthread_setname_np(0, FS_NAME);
    /* the controller's clock: from the Pi 4's board server, or arg1 (Pi 5) */
    uint32_t clock = board_clock();
    if (!clock)
        clock = (uint32_t)__nsk_arg[1];
    int step = sd_init((uint64_t)__nsk_arg[0], clock);
    if (step) {
        if (step == -1)
            return 1;                           /* not privileged, or no controller */
        printf(FS_NAME ": no disk (step %d)\n", -step);
        return 2;
    }
    FRESULT r = f_mount(&fs, "", 1);
    int ext = 0;
    if (r != FR_OK && !(ext = find_ext4())) {
        printf(FS_NAME ": card of %lu MB, but no FAT or ext2/3/4 partition on it (%d)\n",
               (unsigned long)(sd_sectors() / 2048), (int)r);
        return 3;
    }
    int chid = ChannelCreate(0);
    if (chid < 0 || nsk_path_attach(MOUNT, chid) < 0)
        return 4;
    if (ext) {
        printf(FS_NAME ": ext2/3/4 file system of %lu MiB mounted at " MOUNT ", read-only%s\n",
               (unsigned long)(ext4_total_bytes() >> 20),
               ext4_needs_recovery() ? " (its journal is not replayed: files may be out of date)" : "");
        serve_ext4(chid);
        return 0;
    }
    printf(FS_NAME ": card of %lu MB, %s partition of %lu MB mounted at " MOUNT "\n",
           (unsigned long)(sd_sectors() / 2048), kinds[fs.fs_type <= 4 ? fs.fs_type : 0],
           (unsigned long)((uint64_t)(fs.n_fatent - 2) * fs.csize / 2048));

    for (;;) {
        int rcvid = MsgReceive(chid, &msg, sizeof(msg), &info);
        if (rcvid == 0) {                       /* a client ended without closing its files */
            struct open_file *gone = msg.pulse.code == _PULSE_CODE_DISCONNECT &&
                                     msg.pulse.value.sival_int ? find(msg.pulse.value.sival_int) : 0;
            if (gone)
                release(gone);
            continue;
        }
        if (rcvid < 0)
            continue;
        struct open_file *o = find(info.coid);

        switch (msg.type) {
        case _IO_CONNECT: {
            msg.raw[sizeof(msg.raw) - 1] = 0;
            char *first = msg.raw + sizeof(msg.connect);
            const char *path = strip(first);
            if (!path) {
                MsgError(rcvid, ENOENT);
            } else if (msg.connect.subtype == _IO_CONNECT_UNLINK) {
                MsgError(rcvid, fat_errno(f_unlink(path)));
            } else if (msg.connect.subtype == _IO_CONNECT_MKDIR) {
                MsgError(rcvid, fat_errno(f_mkdir(path)));
            } else if (msg.connect.subtype == _IO_CONNECT_RENAME) {
                const char *to = strip(first + msg.connect.path_len);   /* the new name follows */
                FILINFO st;
                if (!to || msg.connect.path_len >= IO_PATH_MAX + 1) {
                    MsgError(rcvid, EINVAL);
                    break;
                }
                if (f_stat(to, &st) == FR_OK && !(st.fattrib & AM_DIR))
                    f_unlink(to);               /* rename() replaces an existing file */
                MsgError(rcvid, fat_errno(f_rename(path, to)));
            } else {
                if (o)                          /* a connection id is reused after a close */
                    release(o);
                o = find(0);
                int e = o ? do_open(o, path, msg.connect.ioflag) : ENFILE;
                if (!e)
                    o->coid = info.coid;
                MsgError(rcvid, e);             /* status 0: opened */
            }
            break;
        }
        case _IO_READ:
            if (!o) {
                MsgError(rcvid, EBADF);
            } else if (o->is_dir) {
                struct dirent d;
                if (next_entry(o, &d))
                    MsgReply(rcvid, sizeof(d), &d, sizeof(d));
                else
                    MsgReply(rcvid, 0, 0, 0);
            } else if (msg.rd.xtype == _IO_XTYPE_READDIR) {
                MsgError(rcvid, ENOTDIR);
            } else {
                UINT got = 0;
                r = f_read(&o->file, data, msg.rd.nbytes < READ_MAX ? msg.rd.nbytes : READ_MAX, &got);
                if (r != FR_OK)
                    MsgError(rcvid, fat_errno(r));
                else
                    MsgReply(rcvid, got, data, got);
            }
            break;
#if WRITE_MAX > IO_WRITE_MAX
        case _IO_WRITE_BIG:
#endif
        case _IO_WRITE:
            if (!o || o->is_dir || msg.wr.nbytes > (msg.type == _IO_WRITE ? IO_WRITE_MAX : WRITE_MAX)) {
                MsgError(rcvid, !o ? EBADF : o->is_dir ? EISDIR : EINVAL);
            } else {
                UINT put = 0;
                r = f_write(&o->file, msg.wbuf + sizeof(msg.wr), msg.wr.nbytes, &put);
                if (r != FR_OK)
                    MsgError(rcvid, fat_errno(r));
                else if (!put && msg.wr.nbytes)
                    MsgError(rcvid, ENOSPC);
                else
                    MsgReply(rcvid, put, 0, 0);
            }
            break;
        case _IO_LSEEK:
            if (!o || o->is_dir) {
                MsgError(rcvid, !o ? EBADF : EISDIR);
            } else {
                struct _io_lseek *ls = (struct _io_lseek *)&msg;
                int64_t pos = ls->whence == 0 ? ls->offset :
                              ls->whence == 1 ? (int64_t)f_tell(&o->file) + ls->offset :
                              ls->whence == 2 ? (int64_t)f_size(&o->file) + ls->offset : -1;
                if (pos < 0 || (ls->whence > 2) || (r = f_lseek(&o->file, (FSIZE_t)pos)) != FR_OK) {
                    MsgError(rcvid, EINVAL);
                } else {
                    uint64_t now = f_tell(&o->file);
                    MsgReply(rcvid, 0, &now, sizeof(now));
                }
            }
            break;
        case _IO_STAT:
            if (!o) {
                MsgError(rcvid, EBADF);
            } else {
                struct _io_stat_reply st = { o->is_dir ? S_IFDIR | 0755 : S_IFREG | 0644, 0,
                                             o->is_dir ? 0 : f_size(&o->file) };
                MsgReply(rcvid, 0, &st, sizeof(st));
            }
            break;
        case _IO_SYNC:                          /* everything, whichever file it came on */
            for (int i = 0; i < MAX_OPEN; i++)
                if (files[i].coid && !files[i].is_dir)
                    f_sync(&files[i].file);
            MsgReply(rcvid, 0, 0, 0);
            break;
        case _IO_CLOSE:
            if (o)
                release(o);
            MsgReply(rcvid, 0, 0, 0);
            break;
        default:
            MsgError(rcvid, ENOSYS);
        }
    }
}
