/*
 * malloc for NSK programs.
 *
 * Memory comes from the kernel with mmap(MAP_ANON), in "arenas" of at
 * least 64 KiB. An arena is a row of blocks, each a 16-byte header followed
 * by its payload; allocation is first fit, splitting the block it finds.
 * free() only marks the block; neighbouring free blocks are merged the
 * next time an allocation walks past them. Requests of 128 KiB and more
 * get a mapping of their own, which free() hands straight back to the
 * kernel with munmap().
 *
 * One mutex protects everything, so the heap is safe to use from several
 * threads, if not fast. Payloads are 16-byte aligned. Small arenas are
 * kept until the process exits.
 *
 * aligned_alloc() takes a larger block and returns an aligned address
 * inside it, with a header of its own in front that says where the block
 * really starts (MAGIC_ALIGNED; size = bytes back to the real payload).
 */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <pthread.h>
#include <sys/mman.h>

#define ALIGN16(n)      (((n) + 15) & ~(size_t)15)
#define ARENA_MIN       (64 * 1024UL)
#define LARGE           (128 * 1024UL)
#define MAGIC_USED      0x4e534b75u         /* "NSKu" */
#define MAGIC_FREE      0x4e534b66u         /* "NSKf" */
#define MAGIC_LARGE     0x4e534b4cu         /* "NSKL" */
#define MAGIC_ALIGNED   0x4e534b41u         /* "NSKA" */

struct block {
    size_t   size;                          /* payload bytes; for large blocks, the mapping */
    uint32_t magic;
    uint32_t pad;
};

struct arena {
    struct arena *next;
    size_t        size;                     /* bytes of blocks after this header */
};

static struct arena *arenas;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static struct block *first_block(struct arena *a) { return (struct block *)(a + 1); }
static struct block *arena_end(struct arena *a) { return (struct block *)((char *)(a + 1) + a->size); }
static struct block *next_block(struct block *b) { return (struct block *)((char *)(b + 1) + b->size); }

static struct block *find(size_t size)
{
    for (struct arena *a = arenas; a; a = a->next)
        for (struct block *b = first_block(a); b < arena_end(a); b = next_block(b)) {
            if (b->magic != MAGIC_FREE)
                continue;
            while (next_block(b) < arena_end(a) && next_block(b)->magic == MAGIC_FREE)
                b->size += sizeof(struct block) + next_block(b)->size;     /* merge */
            if (b->size >= size)
                return b;
        }
    return 0;
}

static struct block *grow(size_t size)
{
    size_t bytes = size + sizeof(struct arena) + sizeof(struct block);
    if (bytes < ARENA_MIN)
        bytes = ARENA_MIN;
    bytes = (bytes + 4095) & ~4095UL;
    struct arena *a = mmap(0, bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, NOFD, 0);
    if (a == MAP_FAILED)
        return 0;
    a->size = bytes - sizeof(*a);
    a->next = arenas;
    arenas = a;
    struct block *b = first_block(a);
    b->size = a->size - sizeof(*b);
    b->magic = MAGIC_FREE;
    return b;
}

void *malloc(size_t size)
{
    size = ALIGN16(size ? size : 1);
    if (size >= LARGE) {
        size_t bytes = (size + sizeof(struct block) + 4095) & ~4095UL;
        struct block *b = bytes > size ? mmap(0, bytes, PROT_READ | PROT_WRITE,
                                              MAP_ANON | MAP_PRIVATE, NOFD, 0) : MAP_FAILED;
        if (b == MAP_FAILED) {
            errno = ENOMEM;
            return 0;
        }
        b->size = bytes;
        b->magic = MAGIC_LARGE;
        return b + 1;
    }

    pthread_mutex_lock(&lock);
    struct block *b = find(size);
    if (!b)
        b = grow(size);
    if (b) {
        if (b->size >= size + sizeof(struct block) + 32) {      /* split off the rest */
            struct block *rest = (struct block *)((char *)(b + 1) + size);
            rest->size = b->size - size - sizeof(*rest);
            rest->magic = MAGIC_FREE;
            b->size = size;
        }
        b->magic = MAGIC_USED;
    }
    pthread_mutex_unlock(&lock);
    if (!b)
        errno = ENOMEM;
    return b ? b + 1 : 0;
}

void free(void *ptr)
{
    if (!ptr)
        return;
    struct block *b = (struct block *)ptr - 1;
    if (b->magic == MAGIC_ALIGNED) {        /* inside a larger block: free that */
        ptr = (char *)ptr - b->size;
        b->magic = 0;
        b = (struct block *)ptr - 1;
    }
    if (b->magic == MAGIC_LARGE) {
        munmap(b, b->size);
    } else if (b->magic == MAGIC_USED) {
        pthread_mutex_lock(&lock);
        b->magic = MAGIC_FREE;
        pthread_mutex_unlock(&lock);
    } else {                                /* freed twice, or never ours, or overwritten */
        printf("free(%p): not an allocated block%s\n", ptr,
               b->magic == MAGIC_FREE ? " (freed twice?)" : "");
        abort();
    }
}

void *calloc(size_t count, size_t size)
{
    size_t bytes = count * size;
    if (size && bytes / size != count) {
        errno = ENOMEM;
        return 0;
    }
    void *p = malloc(bytes);
    if (p)
        memset(p, 0, bytes);                /* reused blocks are not zero */
    return p;
}

void *realloc(void *ptr, size_t size)
{
    if (!ptr)
        return malloc(size);
    if (!size) {
        free(ptr);
        return 0;
    }
    struct block *b = (struct block *)ptr - 1;
    size_t have;
    if (b->magic == MAGIC_ALIGNED) {        /* what is left of the real block after ptr */
        struct block *real = (struct block *)((char *)ptr - b->size) - 1;
        have = (real->magic == MAGIC_LARGE ? real->size - sizeof(*real) : real->size) - b->size;
    } else {
        have = b->magic == MAGIC_LARGE ? b->size - sizeof(*b) : b->size;
    }
    if (size <= have && b->magic == MAGIC_USED)
        return ptr;                         /* fits where it is */
    void *p = malloc(size);
    if (p) {
        memcpy(p, ptr, size < have ? size : have);
        free(ptr);
    }
    return p;
}

void *aligned_alloc(size_t align, size_t size)
{
    if (!align || (align & (align - 1))) {
        errno = EINVAL;
        return 0;
    }
    if (align <= 16)
        return malloc(size);
    size_t bytes = size + align + sizeof(struct block);
    char *real = bytes > size ? malloc(bytes) : 0;
    if (!real) {
        errno = ENOMEM;
        return 0;
    }
    char *p = (char *)(((uintptr_t)real + sizeof(struct block) + align - 1) & ~(uintptr_t)(align - 1));
    struct block *b = (struct block *)p - 1;
    b->size = (size_t)(p - real);
    b->magic = MAGIC_ALIGNED;
    return p;
}

int posix_memalign(void **ptr, size_t align, size_t size)
{
    if (align < sizeof(void *) || (align & (align - 1)))
        return EINVAL;
    void *p = aligned_alloc(align, size);
    if (!p)
        return ENOMEM;
    *ptr = p;
    return 0;
}

void abort(void)
{
    printf("abort() in pid %d\n", __tls()->__pid);
    _Exit(134);                             /* no atexit() functions, no destructors */
}
