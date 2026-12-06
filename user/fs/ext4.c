/*
 * A read-only reader for ext2, ext3 and ext4, written from the kernel.org
 * ext4 disk layout documentation. It knows: 1 KiB to 64 KiB blocks, 32 and
 * 64-bit group descriptors, flex_bg, extent trees (and the old block maps),
 * directories with or without htree (read linearly), fast and slow symbolic
 * links, and sparse and uninitialized extents (they read as zeros).
 *
 * It does not replay the journal, check checksums, or write; a file system
 * that was not cleanly unmounted may show older data. It refuses inline
 * data, encryption, case folding, meta_bg and multi-mount protection.
 */
#include <errno.h>
#include <string.h>
#include "ext4.h"

#ifndef ENOTSUP
#define ENOTSUP 95
#endif
#ifndef ELOOP
#define ELOOP 40
#endif
#ifndef ENAMETOOLONG
#define ENAMETOOLONG 36
#endif

#define MAX_BLOCK       65536
#define INCOMPAT_FILETYPE   0x0002
#define INCOMPAT_RECOVER    0x0004
#define INCOMPAT_EXTENTS    0x0040
#define INCOMPAT_64BIT      0x0080
#define INCOMPAT_FLEX_BG    0x0200
#define INCOMPAT_LARGEDIR   0x4000
#define INCOMPAT_CSUM_SEED  0x2000
#define INCOMPAT_OK         (INCOMPAT_FILETYPE | INCOMPAT_RECOVER | INCOMPAT_EXTENTS | \
                             INCOMPAT_64BIT | INCOMPAT_FLEX_BG | INCOMPAT_LARGEDIR | INCOMPAT_CSUM_SEED)
#define FL_EXTENTS      0x00080000u
#define FL_INLINE       0x10000000u

static int (*rd_sectors)(uint64_t, void *, unsigned);
static uint64_t part_start;
static uint32_t bsize, bshift, inodes_per_group, blocks_per_group, inode_size, desc_size;
static uint32_t first_data_block, gdt_block, ngroups;
static uint64_t blocks_total;
static int incompat, recovery;

static uint8_t mbuf[MAX_BLOCK];         /* metadata: group descriptors, inodes, tree and indirect blocks */
static uint8_t dbuf[MAX_BLOCK];         /* a directory block or a partial data block */
static uint64_t mtag = ~0ull, dtag = ~0ull;

static inline uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static inline uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static int read_blocks(uint64_t blk, void *buf, uint32_t count)
{
    if (blk + count > blocks_total)
        return -EIO;
    return rd_sectors(part_start + (blk << bshift) / 512, buf, (count * bsize) / 512) ? -EIO : 0;
}

static const uint8_t *meta(uint64_t blk)
{
    if (blk != mtag) {
        mtag = ~0ull;
        if (read_blocks(blk, mbuf, 1))
            return 0;
        mtag = blk;
    }
    return mbuf;
}

static int dir_block(uint64_t blk)
{
    if (blk != dtag) {
        dtag = ~0ull;
        if (read_blocks(blk, dbuf, 1))
            return -EIO;
        dtag = blk;
    }
    return 0;
}

int ext4_probe(int (*rd)(uint64_t, void *, unsigned), uint64_t start)
{
    static uint8_t sb[1024];
    if (rd(start + 2, sb, 2))
        return -EIO;
    return le16(sb + 0x38) == 0xEF53 ? 0 : -EINVAL;
}

int ext4_mount(int (*rd)(uint64_t, void *, unsigned), uint64_t start)
{
    static uint8_t sb[1024];
    rd_sectors = rd;
    part_start = start;
    mtag = dtag = ~0ull;
    if (rd(start + 2, sb, 2))
        return -EIO;
    if (le16(sb + 0x38) != 0xEF53)
        return -EINVAL;
    uint32_t lbs = le32(sb + 0x18);
    if (lbs > 6)
        return -ENOTSUP;
    bshift = 10 + lbs;
    bsize = 1u << bshift;
    blocks_per_group = le32(sb + 0x20);
    inodes_per_group = le32(sb + 0x28);
    uint32_t rev = le32(sb + 0x4c);
    inode_size = rev ? le16(sb + 0x58) : 128;
    incompat = (int)le32(sb + 0x60);
    if (incompat & ~INCOMPAT_OK)
        return -ENOTSUP;                        /* inline data, encryption, meta_bg, mmp ... */
    recovery = (incompat & INCOMPAT_RECOVER) != 0;
    desc_size = (incompat & INCOMPAT_64BIT) ? le16(sb + 0xfe) : 32;
    if (desc_size < 32 || inode_size < 128 || !blocks_per_group || !inodes_per_group)
        return -EINVAL;
    first_data_block = le32(sb + 0x14);
    blocks_total = le32(sb + 0x04);
    if (incompat & INCOMPAT_64BIT)
        blocks_total |= (uint64_t)le32(sb + 0x150) << 32;
    ngroups = (uint32_t)((blocks_total - first_data_block + blocks_per_group - 1) / blocks_per_group);
    gdt_block = first_data_block + 1;
    return 0;
}

uint64_t ext4_total_bytes(void)  { return blocks_total << bshift; }
int ext4_needs_recovery(void)    { return recovery; }

/* ---- inodes ----------------------------------------------------------------- */

static int iget(uint32_t ino, struct ext4_ino *out)
{
    if (!ino || ino > inodes_per_group * ngroups)
        return -EINVAL;
    uint32_t g = (ino - 1) / inodes_per_group, idx = (ino - 1) % inodes_per_group;
    uint64_t goff = (uint64_t)g * desc_size;
    const uint8_t *gd = meta(gdt_block + (goff >> bshift));
    if (!gd)
        return -EIO;
    gd += goff & (bsize - 1);
    uint64_t table = le32(gd + 8);
    if (desc_size >= 64)
        table |= (uint64_t)le32(gd + 0x28) << 32;
    uint64_t ioff = (uint64_t)idx * inode_size;
    const uint8_t *p = meta(table + (ioff >> bshift));
    if (!p)
        return -EIO;
    p += ioff & (bsize - 1);
    out->ino = ino;
    out->mode = le16(p);
    out->flags = le32(p + 0x20);
    out->size = le32(p + 4);
    if ((out->mode & EXT4_S_IFMT) == EXT4_S_IFREG)
        out->size |= (uint64_t)le32(p + 0x6c) << 32;
    memcpy(out->iblock, p + 0x28, 60);
    if (out->flags & FL_INLINE)
        return -ENOTSUP;
    return 0;
}

/* ---- logical block -> physical block ----------------------------------------- */

/* Finds where logical block `lblk` of the file is. Sets *run to how many
 * following blocks are contiguous (at least 1). Returns the physical block,
 * 0 for a hole or an uninitialized extent (reads as zeros), or -errno. */
static int64_t bmap(const struct ext4_ino *in, uint64_t lblk, uint32_t *run)
{
    *run = 1;
    if (in->flags & FL_EXTENTS) {
        const uint8_t *node = in->iblock;
        for (int depth_guard = 0; depth_guard < 8; depth_guard++) {
            if (le16(node) != 0xF30A)
                return -EIO;
            unsigned entries = le16(node + 2), depth = le16(node + 6);
            const uint8_t *e = node + 12;
            if (depth) {
                const uint8_t *best = 0;
                for (unsigned i = 0; i < entries; i++, e += 12)
                    if (le32(e) <= lblk)
                        best = e;
                if (!best)
                    return 0;
                uint64_t child = le32(best + 4) | (uint64_t)le16(best + 8) << 32;
                node = meta(child);
                if (!node)
                    return -EIO;
                continue;
            }
            for (unsigned i = 0; i < entries; i++, e += 12) {
                uint32_t first = le32(e);
                uint32_t len = le16(e + 4);
                int uninit = len > 32768;
                if (uninit)
                    len -= 32768;
                if (lblk >= first && lblk < (uint64_t)first + len) {
                    *run = (uint32_t)((uint64_t)first + len - lblk);
                    if (uninit)
                        return 0;
                    uint64_t start = le32(e + 8) | (uint64_t)le16(e + 6) << 32;
                    return (int64_t)(start + (lblk - first));
                }
            }
            return 0;
        }
        return -EIO;
    }
    /* the old block map: 12 direct, then single, double, triple indirect */
    uint32_t per = bsize / 4;
    uint32_t p;
    if (lblk < 12)
        return le32(in->iblock + 4 * lblk);
    lblk -= 12;
    int levels = lblk < per ? 1 : lblk < per + (uint64_t)per * per ? 2 : 3;
    if (levels == 2)
        lblk -= per;
    else if (levels == 3)
        lblk -= per + (uint64_t)per * per;
    p = le32(in->iblock + 4 * (12 + levels - 1));
    for (int lv = levels; lv > 0 && p; lv--) {
        uint64_t span = 1;
        for (int k = 1; k < lv; k++)
            span *= per;
        const uint8_t *tbl = meta(p);
        if (!tbl)
            return -EIO;
        uint64_t idx = lblk / span;
        if (idx >= per)
            return -EIO;
        lblk %= span;
        p = le32(tbl + 4 * idx);
    }
    return p;
}

/* ---- file data ----------------------------------------------------------------- */

int ext4_read(const struct ext4_ino *in, uint64_t off, void *vbuf, size_t n)
{
    uint8_t *buf = vbuf;
    if (off >= in->size)
        return 0;
    if (n > in->size - off)
        n = (size_t)(in->size - off);
    size_t done = 0;
    while (done < n) {
        uint64_t pos = off + done, lblk = pos >> bshift;
        uint32_t within = (uint32_t)(pos & (bsize - 1)), run;
        int64_t pblk = bmap(in, lblk, &run);
        if (pblk < 0)
            return (int)pblk;
        size_t left = n - done;
        if (!pblk) {                                    /* a hole */
            size_t chunk = (size_t)run * bsize - within;
            if (chunk > left)
                chunk = left;
            memset(buf + done, 0, chunk);
            done += chunk;
        } else if (!within && left >= bsize) {          /* whole blocks straight into the buffer */
            uint32_t blocks = (uint32_t)(left >> bshift);
            if (blocks > run)
                blocks = run;
            int e = read_blocks((uint64_t)pblk, buf + done, blocks);
            if (e)
                return e;
            done += (size_t)blocks << bshift;
        } else {                                        /* part of one block */
            int e = dir_block((uint64_t)pblk);
            if (e)
                return e;
            size_t chunk = bsize - within;
            if (chunk > left)
                chunk = left;
            memcpy(buf + done, dbuf + within, chunk);
            done += chunk;
        }
    }
    return (int)done;
}

/* ---- directories ------------------------------------------------------------------- */

/* Next entry at or after byte `*pos`. Returns 1, 0 at the end, or -errno. */
static int dir_next(const struct ext4_ino *dir, uint64_t *pos, uint32_t *ino, const uint8_t **name,
                    unsigned *len)
{
    while (*pos < dir->size) {
        uint64_t lblk = *pos >> bshift;
        uint32_t within = (uint32_t)(*pos & (bsize - 1)), run;
        int64_t pblk = bmap(dir, lblk, &run);
        if (pblk < 0)
            return (int)pblk;
        if (!pblk) {                                    /* a hole in a directory: skip the block */
            *pos = (lblk + 1) << bshift;
            continue;
        }
        int e = dir_block((uint64_t)pblk);
        if (e)
            return e;
        const uint8_t *d = dbuf + within;
        unsigned rec = le16(d + 4);
        if (rec == 0 && bsize == 65536)
            rec = 65536;
        if (rec < 8 || (rec & 3) || within + rec > bsize)
            return -EIO;
        *pos += rec;
        uint32_t i = le32(d);
        if (!i)
            continue;
        *ino = i;
        *name = d + 8;
        *len = d[6];
        if (8 + *len > rec)
            return -EIO;
        return 1;
    }
    return 0;
}

int ext4_readdir(const struct ext4_ino *dir, uint64_t *pos, char *name, size_t name_max,
                 struct ext4_ino *ent)
{
    uint32_t ino;
    const uint8_t *nm;
    unsigned len;
    int r = dir_next(dir, pos, &ino, &nm, &len);
    if (r <= 0)
        return r;
    if (len >= name_max)
        len = (unsigned)name_max - 1;
    memcpy(name, nm, len);                              /* before iget reuses no dbuf, but be safe */
    name[len] = 0;
    r = iget(ino, ent);
    if (r) {                                            /* an unreadable inode: still list the name */
        memset(ent, 0, sizeof(*ent));
        ent->ino = ino;
        ent->mode = EXT4_S_IFREG;
    }
    return 1;
}

static int dir_lookup(const struct ext4_ino *dir, const char *name, unsigned len, struct ext4_ino *out)
{
    uint64_t pos = 0;
    uint32_t ino;
    const uint8_t *nm;
    unsigned nl;
    int r;
    while ((r = dir_next(dir, &pos, &ino, &nm, &nl)) > 0)
        if (nl == len && !memcmp(nm, name, len))
            return iget(ino, out);
    return r < 0 ? r : -ENOENT;
}

/* ---- paths ------------------------------------------------------------------------------- */

#define PBUF 600

int ext4_lookup(const char *path, struct ext4_ino *out)
{
    static char buf[PBUF], next[PBUF];
    struct ext4_ino cur, ent;
    int r = iget(2, &cur), links = 0;
    if (r)
        return r;
    if (strlen(path) >= PBUF)
        return -ENAMETOOLONG;
    strcpy(buf, path);
    char *p = buf;
    for (;;) {
        while (*p == '/')
            p++;
        if (!*p) {
            *out = cur;
            return 0;
        }
        char *comp = p;
        while (*p && *p != '/')
            p++;
        unsigned len = (unsigned)(p - comp);
        if ((cur.mode & EXT4_S_IFMT) != EXT4_S_IFDIR)
            return -ENOTDIR;
        if (len == 1 && comp[0] == '.')
            continue;
        if ((r = dir_lookup(&cur, comp, len, &ent)) != 0)
            return r;
        if ((ent.mode & EXT4_S_IFMT) == EXT4_S_IFLNK) {
            if (++links > 8)
                return -ELOOP;
            char target[256];
            size_t tl = ent.size < sizeof(target) - 1 ? (size_t)ent.size : sizeof(target) - 1;
            if (ent.size < 60 && !(ent.flags & FL_EXTENTS))
                memcpy(target, ent.iblock, tl);             /* a fast symlink: in the inode */
            else if ((r = ext4_read(&ent, 0, target, tl)) < 0)
                return r;
            target[tl] = 0;
            if (strlen(target) + strlen(p) + 2 > PBUF)
                return -ENAMETOOLONG;
            strcpy(next, target);
            strcat(next, "/");
            strcat(next, p);
            strcpy(buf, next);
            p = buf;
            if (target[0] == '/') {
                if ((r = iget(2, &cur)) != 0)
                    return r;
            }
            continue;
        }
        cur = ent;
    }
}
