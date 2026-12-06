/* A read-only ext2/3/4 reader: see ext4.c. Errors are returned as -errno. */
#pragma once
#include <stdint.h>
#include <stddef.h>

struct ext4_ino {
    uint32_t ino;
    uint16_t mode;                      /* type and permission bits, as in stat */
    uint32_t flags;
    uint64_t size;
    uint8_t  iblock[60];                /* the extent tree root or the block map */
};

#define EXT4_S_IFMT   0170000
#define EXT4_S_IFDIR  0040000
#define EXT4_S_IFREG  0100000
#define EXT4_S_IFLNK  0120000

/* `rd` reads `count` 512-byte sectors starting at `sector` (absolute, on the disk).
 * `start` is the first sector of the partition. 0, or -errno (-EINVAL: not ext2/3/4,
 * -ENOTSUP: it uses a feature this reader does not have). */
int ext4_mount(int (*rd)(uint64_t sector, void *buf, unsigned count), uint64_t start);
int ext4_probe(int (*rd)(uint64_t sector, void *buf, unsigned count), uint64_t start);

uint64_t ext4_total_bytes(void);
int ext4_needs_recovery(void);          /* the journal was not replayed: files may be stale */

int ext4_lookup(const char *path, struct ext4_ino *out);        /* follows symlinks */
int ext4_read(const struct ext4_ino *in, uint64_t off, void *buf, size_t n);   /* bytes, or -errno */
/* Directory entries in order. `*pos` starts at 0. Returns 1 and the entry,
 * 0 at the end, or -errno. */
int ext4_readdir(const struct ext4_ino *dir, uint64_t *pos, char *name, size_t name_max,
                 struct ext4_ino *ent);
