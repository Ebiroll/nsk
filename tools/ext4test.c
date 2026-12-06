/*
 * Host test for user/fs/ext4.c: compares what the reader sees in an ext2/3/4
 * image with the directory the image was made from.
 *
 *   mke2fs -t ext4 -d tree -b 4096 image.img 64M
 *   cc -O1 -o ext4test tools/ext4test.c && ./ext4test image.img tree [partition-offset-sectors | auto]
 *
 * For every file: the contents (read in odd-sized pieces) must be equal; for
 * every directory: the names must be the same set; symlinks must resolve to
 * what the host's stat() reaches.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "../user/fs/ext4.c"
#include "../user/fs/part.c"

static FILE *img;
static unsigned long reads;
static int rd(uint64_t sector, void *buf, unsigned count)
{
    reads++;
    if (fseeko(img, (off_t)(sector * 512), SEEK_SET) || fread(buf, 512, count, img) != count)
        return -1;
    return 0;
}

static int failures, files, dirs, links, bytes_total;
#define FAIL(...) do { failures++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } while (0)

static void compare_file(const char *host, const char *guest)
{
    struct ext4_ino in;
    int r = ext4_lookup(guest, &in);
    if (r) { FAIL("lookup %s: %d", guest, r); return; }
    struct stat st;
    if (stat(host, &st)) { FAIL("stat %s", host); return; }
    if (in.size != (uint64_t)st.st_size) { FAIL("%s: size %llu, expected %lld", guest, (unsigned long long)in.size, (long long)st.st_size); return; }
    int fd = open(host, O_RDONLY);
    static unsigned char a[70000], b[70000];
    uint64_t off = 0;
    unsigned sizes[] = { 1, 7, 511, 512, 513, 4095, 4096, 4097, 8192, 65536, 3000 };
    unsigned k = 0;
    while (off < in.size) {
        unsigned want = sizes[k++ % (sizeof(sizes) / sizeof(*sizes))];
        ssize_t h = pread(fd, a, want, (off_t)off);
        int g = ext4_read(&in, off, b, want);
        if (g != h) { FAIL("%s at %llu: read %d, expected %zd", guest, (unsigned long long)off, g, h); break; }
        if (memcmp(a, b, (size_t)h)) { FAIL("%s at %llu: contents differ", guest, (unsigned long long)off); break; }
        off += (uint64_t)h;
        if (!h) break;
    }
    close(fd);
    files++;
    bytes_total += (int)(in.size / 1024);
}

static int cmpstr(const void *x, const void *y) { return strcmp(*(char *const *)x, *(char *const *)y); }

static void walk(const char *host, const char *guest)
{
    struct ext4_ino dir;
    int r = ext4_lookup(guest, &dir);
    if (r || (dir.mode & EXT4_S_IFMT) != EXT4_S_IFDIR) { FAIL("dir %s: %d", guest, r); return; }
    char **want = 0, **got = 0;
    int nw = 0, ng = 0;
    DIR *d = opendir(host);
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        want = realloc(want, sizeof(char *) * (size_t)(nw + 1));
        want[nw++] = strdup(e->d_name);
    }
    closedir(d);
    uint64_t pos = 0;
    char name[300];
    struct ext4_ino ent;
    while ((r = ext4_readdir(&dir, &pos, name, sizeof(name), &ent)) > 0) {
        if (!strcmp(name, ".") || !strcmp(name, "..") || (!strcmp(guest, "/") && !strcmp(name, "lost+found")))
            continue;                                   /* lost+found: made by mke2fs */
        got = realloc(got, sizeof(char *) * (size_t)(ng + 1));
        got[ng++] = strdup(name);
    }
    if (r < 0) FAIL("readdir %s: %d", guest, r);
    qsort(want, (size_t)nw, sizeof(char *), cmpstr);
    qsort(got, (size_t)ng, sizeof(char *), cmpstr);
    if (nw != ng) FAIL("%s: %d entries, expected %d", guest, ng, nw);
    for (int i = 0; i < nw && i < ng; i++)
        if (strcmp(want[i], got[i])) { FAIL("%s: entry %s, expected %s", guest, got[i], want[i]); break; }
    dirs++;
    for (int i = 0; i < nw; i++) {
        char h[4096], g[4096];
        snprintf(h, sizeof(h), "%s/%s", host, want[i]);
        snprintf(g, sizeof(g), "%s/%s", strcmp(guest, "/") ? guest : "", want[i]);
        struct stat ls, st;
        lstat(h, &ls);
        if (S_ISLNK(ls.st_mode)) {
            links++;
            if (stat(h, &st)) continue;                 /* a dangling link: not tested */
            struct ext4_ino t;
            if (ext4_lookup(g, &t)) { FAIL("symlink %s does not resolve", g); continue; }
            if (S_ISREG(st.st_mode)) compare_file(h, g);
            continue;
        }
        if (S_ISDIR(ls.st_mode)) walk(h, g);
        else if (S_ISREG(ls.st_mode)) compare_file(h, g);
    }
    for (int i = 0; i < nw; i++) free(want[i]);
    for (int i = 0; i < ng; i++) free(got[i]);
    free(want); free(got);
}

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: %s image tree [start-sector]\n", argv[0]); return 2; }
    img = fopen(argv[1], "rb");
    uint64_t start = argc > 3 && strcmp(argv[3], "auto") ? strtoull(argv[3], 0, 0) : 0;
    if (!img) { perror(argv[1]); return 2; }
    if (argc > 3 && !strcmp(argv[3], "auto")) {         /* find it through the partition table */
        struct part pt[8];
        int np = part_scan(rd, pt, 8), found = 0;
        printf("%d partitions:", np);
        for (int i = 0; i < np; i++) {
            printf(" [start %llu, %llu sectors]", (unsigned long long)pt[i].start, (unsigned long long)pt[i].sectors);
            if (!found && !ext4_probe(rd, pt[i].start)) { start = pt[i].start; found = 1; }
        }
        printf("\n");
        if (!found) { printf("no ext4 partition found\n"); return 1; }
    }
    int r = ext4_probe(rd, start);
    if (r) { printf("probe: %d\n", r); return 1; }
    r = ext4_mount(rd, start);
    if (r) { printf("mount: %d\n", r); return 1; }
    printf("block size %u, %u groups, inode size %u, desc %u, extents %s, %llu MiB%s\n", bsize, ngroups, inode_size, desc_size,
           (incompat & INCOMPAT_EXTENTS) ? "yes" : "no", (unsigned long long)(ext4_total_bytes() >> 20),
           ext4_needs_recovery() ? ", needs recovery" : "");
    walk(argv[2], "/");
    struct ext4_ino x;
    if (ext4_lookup("/no/such/file", &x) != -ENOENT) FAIL("missing file did not give ENOENT");
    printf("%d files (%d MiB), %d directories, %d symlinks, %lu device reads: %s\n", files, bytes_total / 1024,
           dirs, links, reads, failures ? "FAILED" : "all equal");
    return failures != 0;
}
