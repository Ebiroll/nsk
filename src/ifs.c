/*
 * Read-only image filesystem in the QNX IFS on-disk layout: an image_header,
 * a list of image_dirent records, file data, and a checksum trailer.
 * Uncompressed, little-endian images only.
 *
 * As in QNX, where procnto serves the boot image itself, the reader lives
 * in the kernel. The image is linked into the kernel (src/ifs_blob.S); in
 * QNX it is the other way round, the IFS contains the kernel.
 *
 * Structures written from the published description of the format; no QNX
 * code is used.
 */
#include "kernel.h"

struct image_header {
    char     signature[7];          /* "imagefs" */
    uint8_t  flags;
    uint32_t image_size;            /* header to end of trailer */
    uint32_t hdr_dir_size;          /* header to end of the directory */
    uint32_t dir_offset;            /* header to first dirent */
    uint32_t boot_ino[4];
    uint32_t script_ino;
    uint32_t chain_paddr;
    uint32_t spare[10];
    uint32_t mountflags;
    char     mountpoint[];
};

struct image_attr {                 /* start of every dirent */
    uint16_t size;                  /* of the whole dirent, 0 ends the list */
    uint16_t extattr_offset;
    uint32_t ino;
    uint32_t mode;
    uint32_t gid;
    uint32_t uid;
    uint32_t mtime;
};

#define IMAGE_FLAGS_BIGENDIAN 0x01

extern const uint8_t __ifs_start[], __ifs_end[];
static const struct image_header *img;

const char *ifs_mountpoint(void) { return img ? img->mountpoint : ""; }
size_t ifs_size(void) { return img ? img->image_size : 0; }

int ifs_init(void)
{
    const struct image_header *h = (const struct image_header *)__ifs_start;
    size_t avail = (size_t)(__ifs_end - __ifs_start);

    if (avail < sizeof(*h) || strncmp(h->signature, "imagefs", 7))
        return -EINVAL;
    if ((h->flags & IMAGE_FLAGS_BIGENDIAN) || h->image_size > avail || (h->image_size & 3) ||
        h->dir_offset >= h->hdr_dir_size || h->hdr_dir_size > h->image_size)
        return -EINVAL;
    uint32_t sum = 0;
    for (size_t i = 0; i < h->image_size; i += 4)
        sum += *(const uint32_t *)(__ifs_start + i);
    if (sum)
        return -EFAULT;             /* checksum */
    img = h;
    return 0;
}

static void fill(const struct image_attr *a, struct ifs_entry *e)
{
    const uint8_t *body = (const uint8_t *)(a + 1);
    e->mode = a->mode;
    e->ino = a->ino;
    e->mtime = a->mtime;
    e->size = 0;
    e->data = 0;
    e->target = 0;
    if (S_ISREG(a->mode)) {
        uint32_t off = *(const uint32_t *)body;
        e->size = *(const uint32_t *)(body + 4);
        e->path = (const char *)body + 8;
        if (off <= img->image_size && e->size <= img->image_size - off)
            e->data = (const uint8_t *)img + off;
        else
            e->size = 0;
    } else if (S_ISLNK(a->mode)) {
        uint16_t sym_off = *(const uint16_t *)body;
        e->size = *(const uint16_t *)(body + 2);
        e->path = (const char *)body + 4;
        e->target = e->path + sym_off;
    } else {
        e->path = (const char *)body;
    }
}

/* Iterate: start with *pos = 0; returns 0 at the end of the directory. */
int ifs_next(uint32_t *pos, struct ifs_entry *e)
{
    if (!img)
        return 0;
    if (*pos == 0)
        *pos = img->dir_offset;
    if (*pos + sizeof(struct image_attr) > img->hdr_dir_size)
        return 0;
    const struct image_attr *a = (const struct image_attr *)((const uint8_t *)img + *pos);
    if (a->size < sizeof(*a) || *pos + a->size > img->hdr_dir_size)
        return 0;
    fill(a, e);
    *pos += a->size;
    return 1;
}

static int find(const char *path, size_t len, struct ifs_entry *e)
{
    uint32_t pos = 0;
    while (ifs_next(&pos, e))
        if (strlen(e->path) == len && !strncmp(e->path, path, len))
            return 0;
    return -ESRCH;
}

/* Look a path up, following symbolic links. A leading '/' is optional. */
int ifs_lookup(const char *path, struct ifs_entry *e)
{
    char buf[128];
    size_t len;

    while (*path == '/') path++;
    len = strlen(path);
    while (len && path[len - 1] == '/') len--;
    if (len >= sizeof(buf))
        return -EINVAL;
    memcpy(buf, path, len);

    for (int depth = 0; depth < 8; depth++) {
        int r = find(buf, len, e);
        if (r || !S_ISLNK(e->mode))
            return r;
        /* relative targets are relative to the link's directory */
        size_t dir = 0, tlen = e->size;
        const char *t = e->target;
        if (*t == '/') {
            while (*t == '/') { t++; tlen--; }
        } else {
            for (size_t i = 0; i < len; i++)
                if (buf[i] == '/') dir = i + 1;
        }
        if (dir + tlen >= sizeof(buf))
            return -EINVAL;
        memcpy(buf + dir, t, tlen);
        len = dir + tlen;
    }
    return -EINVAL;                 /* too many links */
}
