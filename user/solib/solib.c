/* user/solib: load aarch64 ELF shared objects into this program. See solib.h.
 *
 * What a library file needs to become runnable here:
 *   - its PT_LOAD segments in one piece of memory that may be executed
 *     (mmap with PROT_EXEC), at whatever address the kernel hands out;
 *   - its relocations applied: addresses of its own (RELATIVE), of symbols
 *     (ABS64, GLOB_DAT, JUMP_SLOT; all bound now, there is no lazy binding),
 *     and of thread-local variables (TLSDESC, TPREL);
 *   - its constructors run.
 * Symbols are looked up by name and version in the loaded libraries, in the
 * order they were loaded, and then in the table the program provides.
 *
 * Thread-local storage is static: the program itself carries one block
 * (solib_tls_block, below) in its TLS segment, which the kernel copies for
 * every thread. Each library with a PT_TLS segment gets a part of it, so a
 * library variable is at the same offset from the thread pointer in every
 * thread, and a TLS descriptor only has to return that offset.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include "solib.h"

/* ---- ELF-64, as far as it is needed ----------------------------------------- */

typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type, e_machine;
    uint32_t e_version;
    uint64_t e_entry, e_phoff, e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
} Ehdr;
typedef struct {
    uint32_t p_type, p_flags;
    uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align;
} Phdr;
typedef struct { int64_t d_tag; uint64_t d_val; } Dyn;
typedef struct {
    uint32_t st_name;
    uint8_t  st_info, st_other;
    uint16_t st_shndx;
    uint64_t st_value, st_size;
} Sym;
typedef struct { uint64_t r_offset, r_info; int64_t r_addend; } Rela;
typedef struct { uint16_t vd_version, vd_flags, vd_ndx, vd_cnt; uint32_t vd_hash, vd_aux, vd_next; } Verdef;
typedef struct { uint32_t vda_name, vda_next; } Verdaux;
typedef struct { uint16_t vn_version, vn_cnt; uint32_t vn_file, vn_aux, vn_next; } Verneed;
typedef struct { uint32_t vna_hash; uint16_t vna_flags, vna_other; uint32_t vna_name, vna_next; } Vernaux;

#define ET_DYN          3
#define EM_AARCH64      183
#define PT_LOAD         1
#define PT_DYNAMIC      2
#define PT_TLS          7
#define PT_GNU_EH_FRAME 0x6474e550

#define DT_NEEDED       1
#define DT_PLTRELSZ     2
#define DT_HASH         4
#define DT_STRTAB       5
#define DT_SYMTAB       6
#define DT_RELA         7
#define DT_RELASZ       8
#define DT_INIT         12
#define DT_SONAME       14
#define DT_JMPREL       23
#define DT_INIT_ARRAY   25
#define DT_INIT_ARRAYSZ 27
#define DT_GNU_HASH     0x6ffffef5
#define DT_VERSYM       0x6ffffff0
#define DT_VERDEF       0x6ffffffc
#define DT_VERDEFNUM    0x6ffffffd
#define DT_VERNEED      0x6ffffffe
#define DT_VERNEEDNUM   0x6fffffff

#define STB_GLOBAL      1
#define STB_WEAK        2
#define STB_GNU_UNIQUE  10
#define STT_TLS         6
#define STT_GNU_IFUNC   10

#define R_AARCH64_ABS64      257
#define R_AARCH64_GLOB_DAT   1025
#define R_AARCH64_JUMP_SLOT  1026
#define R_AARCH64_RELATIVE   1027
#define R_AARCH64_TLS_TPREL  1030
#define R_AARCH64_TLSDESC    1031
#define R_AARCH64_IRELATIVE  1032

#define PAGE            4096UL
#define ALIGN_UP(x, a)  (((x) + (a) - 1) & ~((uint64_t)(a) - 1))

/* ---- thread-local storage ----------------------------------------------------- */

/* The block every thread has. It is initialised data, so that it is part of
 * the TLS image (.tdata) the kernel copies from: what solib_link() writes
 * into the image is what later threads start with. The first 64 bytes hold
 * a mark by which the image is found. */
#define SOLIB_TLS_SIZE  4096
#define TLS_HEAD        64
#define TLS_MARK        "solib TLS block\n"
__thread char solib_tls_block[SOLIB_TLS_SIZE] __attribute__((aligned(64))) = TLS_MARK;

/* The program's TLS image, from the linker (rknn.mk):
 *   --defsym=__solib_tdata=ADDR(.tdata) --defsym=__solib_tdata_size=SIZEOF(.tdata) */
extern char __solib_tdata[] __attribute__((weak));
extern char __solib_tdata_size[] __attribute__((weak));

static char   tls_master[SOLIB_TLS_SIZE];      /* the libraries' initial values */
static size_t tls_used = TLS_HEAD;

/* A TLS descriptor is two words in the library's GOT: a function and its
 * argument. Library code calls the function with x0 pointing at the pair and
 * expects the variable's offset from the thread pointer in x0, with every
 * other register unchanged. */
void solib_tlsdesc_static(void);
__asm__(".text\n"
        ".globl solib_tlsdesc_static\n"
        ".type solib_tlsdesc_static, %function\n"
        "solib_tlsdesc_static:\n"
        "    ldr x0, [x0, #8]\n"
        "    ret\n");

static char *tls_image_block(void)
{
    static char *found;
    uintptr_t size = (uintptr_t)__solib_tdata_size;
    if (found || !__solib_tdata || size < SOLIB_TLS_SIZE)
        return found;
    for (uintptr_t off = 0; off + SOLIB_TLS_SIZE <= size; off += 8)
        if (!memcmp(__solib_tdata + off, TLS_MARK, sizeof(TLS_MARK))) {
            found = __solib_tdata + off;
            break;
        }
    return found;
}

void solib_thread_attach(void)
{
    memcpy(solib_tls_block + TLS_HEAD, tls_master + TLS_HEAD, tls_used - TLS_HEAD);
}

size_t solib_tls_used(void)
{
    return tls_used - TLS_HEAD;
}

/* ---- the loaded libraries ------------------------------------------------------ */

struct priv {
    const Dyn  *dyn;
    const Sym  *symtab;
    const char *strtab;
    uint32_t    nsyms;
    const uint16_t *versym;
    const Verdef   *verdef;
    unsigned        verdefnum;
    const Verneed  *verneed;
    unsigned        verneednum;
    const Rela *rela, *jmprel;
    size_t      nrela, njmprel;
    uint64_t    init, init_array, init_arraysz;
    uint32_t   *bucket, *chain;     /* our own hash table over the defined symbols */
    uint32_t    nbucket;
    const void *eh_frame_hdr;
    struct { uint64_t l_addr; const char *l_name; const void *l_ld; void *l_next, *l_prev; } link_map;
    int         visiting;
};

static struct solib libs[SOLIB_MAX];
static struct priv  privs[SOLIB_MAX];
static int nlibs;
static char errbuf[160];
static void *(*fallback)(const char *name);

#define P(lib) ((struct priv *)(lib)->priv)

const char *solib_error(void) { return errbuf; }
void solib_set_fallback(void *(*lookup)(const char *name)) { fallback = lookup; }
struct solib *solib_by_index(int i) { return i >= 0 && i < nlibs ? &libs[i] : 0; }

struct solib *solib_by_addr(const void *addr)
{
    for (int i = 0; i < nlibs; i++)
        if ((const uint8_t *)addr >= libs[i].map && (const uint8_t *)addr < libs[i].map + libs[i].map_size)
            return &libs[i];
    return 0;
}

static uint32_t name_hash(const char *s)
{
    uint32_t h = 5381;
    while (*s)
        h = h * 33 + (uint8_t)*s++;
    return h;
}

static int read_all(int fd, long off, void *buf, size_t n)
{
    if (lseek(fd, off, SEEK_SET) != off)
        return -1;
    for (size_t done = 0; done < n; ) {
        size_t want = n - done > 65536 ? 65536 : n - done;
        long r = read(fd, (char *)buf + done, want);
        if (r <= 0)
            return -1;
        done += (size_t)r;
    }
    return 0;
}

/* New code was written: clean it out of the data cache and drop what the
 * instruction cache held (the kernel lets EL0 do both for its own memory). */
static void sync_code(uint8_t *p, size_t n)
{
    for (uintptr_t a = (uintptr_t)p & ~15UL; a < (uintptr_t)p + n; a += 16)
        __asm__ volatile("dc cvau, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb ish" ::: "memory");
    for (uintptr_t a = (uintptr_t)p & ~15UL; a < (uintptr_t)p + n; a += 16)
        __asm__ volatile("ic ivau, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb ish\nisb" ::: "memory");
}

/* The number of symbols is not in the dynamic section: DT_HASH has it as
 * its chain count, with DT_GNU_HASH the last chain has to be walked. */
static uint32_t count_symbols(struct solib *lib, const uint32_t *hash, const uint32_t *gnu)
{
    (void)lib;
    if (hash)
        return hash[1];
    if (!gnu)
        return 0;
    uint32_t nbuckets = gnu[0], symoffset = gnu[1], bloom_size = gnu[2];
    const uint32_t *buckets = gnu + 4 + bloom_size * 2;         /* 64-bit bloom words */
    const uint32_t *chains = buckets + nbuckets;
    uint32_t last = 0;
    for (uint32_t i = 0; i < nbuckets; i++)
        if (buckets[i] > last)
            last = buckets[i];
    if (last < symoffset)
        return symoffset;
    while (!(chains[last - symoffset] & 1))
        last++;
    return last + 1;
}

static int sym_defined(const Sym *s)
{
    int bind = s->st_info >> 4;
    return s->st_shndx != 0 && (bind == STB_GLOBAL || bind == STB_WEAK || bind == STB_GNU_UNIQUE);
}

struct solib *solib_load(const char *path)
{
    Ehdr eh;
    Phdr ph[16];
    struct solib *lib = 0;
    uint8_t *map = MAP_FAILED;
    size_t span = 0;

    if (nlibs == SOLIB_MAX) {
        snprintf(errbuf, sizeof(errbuf), "%s: more than %d libraries", path, SOLIB_MAX);
        return 0;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        snprintf(errbuf, sizeof(errbuf), "%s: cannot open", path);
        return 0;
    }
    long fsize = lseek(fd, 0, SEEK_END);
    if (read_all(fd, 0, &eh, sizeof(eh)) || memcmp(eh.e_ident, "\177ELF", 4) || eh.e_ident[4] != 2 ||
        eh.e_ident[5] != 1 || eh.e_type != ET_DYN || eh.e_machine != EM_AARCH64 ||
        eh.e_phentsize != sizeof(Phdr) || eh.e_phnum == 0 || eh.e_phnum > 16 ||
        read_all(fd, (long)eh.e_phoff, ph, eh.e_phnum * sizeof(Phdr))) {
        snprintf(errbuf, sizeof(errbuf), "%s: not an aarch64 shared object", path);
        goto fail;
    }

    uint64_t lo = ~0UL, hi = 0;
    for (int i = 0; i < eh.e_phnum; i++)
        if (ph[i].p_type == PT_LOAD) {
            if (ph[i].p_filesz > ph[i].p_memsz || ph[i].p_offset + ph[i].p_filesz > (uint64_t)fsize) {
                snprintf(errbuf, sizeof(errbuf), "%s: segment %d outside the file", path, i);
                goto fail;
            }
            if (ph[i].p_vaddr < lo) lo = ph[i].p_vaddr & ~(PAGE - 1);
            if (ph[i].p_vaddr + ph[i].p_memsz > hi) hi = ph[i].p_vaddr + ph[i].p_memsz;
        }
    if (hi <= lo) {
        snprintf(errbuf, sizeof(errbuf), "%s: nothing to load", path);
        goto fail;
    }
    span = ALIGN_UP(hi - lo, PAGE);
    map = mmap(0, span, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_ANON | MAP_PRIVATE, NOFD, 0);
    if (map == MAP_FAILED) {
        snprintf(errbuf, sizeof(errbuf), "%s: no memory for %lu KiB", path, (unsigned long)(span >> 10));
        goto fail;
    }

    lib = &libs[nlibs];
    struct priv *pv = &privs[nlibs];
    memset(lib, 0, sizeof(*lib));
    memset(pv, 0, sizeof(*pv));
    lib->priv = pv;
    lib->map = map;
    lib->map_size = span;
    lib->base = map - lo;
    lib->file_size = (size_t)fsize;
    snprintf(lib->path, sizeof(lib->path), "%s", path);
    const char *slash = strrchr(path, '/');
    snprintf(lib->name, sizeof(lib->name), "%s", slash ? slash + 1 : path);

    for (int i = 0; i < eh.e_phnum; i++) {
        const Phdr *p = &ph[i];
        if (p->p_type == PT_LOAD) {
            if (p->p_filesz && read_all(fd, (long)p->p_offset, lib->base + p->p_vaddr, p->p_filesz)) {
                snprintf(errbuf, sizeof(errbuf), "%s: read error in segment %d", path, i);
                goto fail;
            }
            /* the program headers themselves, if this segment holds them */
            if (eh.e_phoff >= p->p_offset && eh.e_phoff + eh.e_phnum * sizeof(Phdr) <= p->p_offset + p->p_filesz)
                lib->phdr = lib->base + p->p_vaddr + (eh.e_phoff - p->p_offset);
        } else if (p->p_type == PT_DYNAMIC) {
            pv->dyn = (const Dyn *)(lib->base + p->p_vaddr);
        } else if (p->p_type == PT_TLS) {
            lib->tls_vaddr = p->p_vaddr;
            lib->tls_filesz = p->p_filesz;
            lib->tls_memsz = p->p_memsz;
            lib->tls_align = p->p_align ? p->p_align : 1;
        } else if (p->p_type == PT_GNU_EH_FRAME) {
            pv->eh_frame_hdr = lib->base + p->p_vaddr;
        }
    }
    close(fd);
    fd = -1;
    lib->phnum = eh.e_phnum;
    if (!lib->phdr) {                           /* not mapped: keep a copy */
        void *copy = malloc(eh.e_phnum * sizeof(Phdr));
        if (copy)
            memcpy(copy, ph, eh.e_phnum * sizeof(Phdr));
        lib->phdr = copy;
    }
    if (!pv->dyn) {
        snprintf(errbuf, sizeof(errbuf), "%s: no dynamic section", path);
        goto fail;
    }

    const uint32_t *hash = 0, *gnu = 0;
    uint64_t soname = 0, needed[SOLIB_MAX_NEEDED];
    for (const Dyn *d = pv->dyn; d->d_tag; d++) {
        void *ptr = lib->base + d->d_val;
        switch (d->d_tag) {
        case DT_NEEDED:     if (lib->nneeded < SOLIB_MAX_NEEDED) needed[lib->nneeded++] = d->d_val; break;
        case DT_SONAME:     soname = d->d_val; break;
        case DT_HASH:       hash = ptr; break;
        case DT_GNU_HASH:   gnu = ptr; break;
        case DT_STRTAB:     pv->strtab = ptr; break;
        case DT_SYMTAB:     pv->symtab = ptr; break;
        case DT_RELA:       pv->rela = ptr; break;
        case DT_RELASZ:     pv->nrela = d->d_val / sizeof(Rela); break;
        case DT_JMPREL:     pv->jmprel = ptr; break;
        case DT_PLTRELSZ:   pv->njmprel = d->d_val / sizeof(Rela); break;
        case DT_INIT:       pv->init = d->d_val; break;
        case DT_INIT_ARRAY: pv->init_array = d->d_val; break;
        case DT_INIT_ARRAYSZ: pv->init_arraysz = d->d_val; break;
        case DT_VERSYM:     pv->versym = ptr; break;
        case DT_VERDEF:     pv->verdef = ptr; break;
        case DT_VERDEFNUM:  pv->verdefnum = (unsigned)d->d_val; break;
        case DT_VERNEED:    pv->verneed = ptr; break;
        case DT_VERNEEDNUM: pv->verneednum = (unsigned)d->d_val; break;
        }
    }
    if (!pv->strtab || !pv->symtab) {
        snprintf(errbuf, sizeof(errbuf), "%s: no symbol table", path);
        goto fail;
    }
    if (soname)
        snprintf(lib->name, sizeof(lib->name), "%s", pv->strtab + soname);
    for (int i = 0; i < lib->nneeded; i++)
        lib->needed[i] = pv->strtab + needed[i];
    pv->nsyms = count_symbols(lib, hash, gnu);

    /* our own table of the symbols it defines: one way to look up, whichever
     * kind of hash section the file has */
    pv->nbucket = 64;
    while (pv->nbucket < pv->nsyms)
        pv->nbucket *= 2;
    pv->bucket = calloc(pv->nbucket, sizeof(uint32_t));
    pv->chain = calloc(pv->nsyms + 1, sizeof(uint32_t));
    if (!pv->bucket || !pv->chain) {
        snprintf(errbuf, sizeof(errbuf), "%s: no memory for %u symbols", path, pv->nsyms);
        goto fail;
    }
    for (uint32_t i = pv->nsyms; i-- > 1; ) {   /* downwards: a chain is in file order */
        const Sym *s = &pv->symtab[i];
        if (!sym_defined(s))
            continue;
        uint32_t b = name_hash(pv->strtab + s->st_name) & (pv->nbucket - 1);
        pv->chain[i] = pv->bucket[b];
        pv->bucket[b] = i;
    }

    pv->link_map.l_addr = (uint64_t)lib->base;
    pv->link_map.l_name = lib->path;
    pv->link_map.l_ld = pv->dyn;
    nlibs++;
    return lib;

fail:
    if (fd >= 0)
        close(fd);
    if (map != MAP_FAILED)
        munmap(map, span);
    return 0;
}

static struct solib *by_name(const char *name)
{
    for (int i = 0; i < nlibs; i++) {
        const char *slash = strrchr(libs[i].path, '/');
        if (!strcmp(libs[i].name, name) || !strcmp(slash ? slash + 1 : libs[i].path, name))
            return &libs[i];
    }
    return 0;
}

struct solib *solib_load_deps(const char *dir, const char *name, const char *const *provided)
{
    char path[96];
    struct solib *first = by_name(name);
    if (first)
        return first;
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    if (!(first = solib_load(path)))
        return 0;
    /* breadth first, as a dynamic linker does: that is the search order */
    for (int i = (int)(first - libs); i < nlibs; i++)
        for (int n = 0; n < libs[i].nneeded; n++) {
            const char *need = libs[i].needed[n];
            int skip = by_name(need) != 0;
            for (const char *const *p = provided; p && *p && !skip; p++)
                skip = !strcmp(*p, need);
            if (skip)
                continue;
            snprintf(path, sizeof(path), "%s/%s", dir, need);
            if (!solib_load(path))
                return 0;
        }
    return first;
}

/* ---- symbols ------------------------------------------------------------------- */

/* The name of version index v where a library defines symbols. */
static const char *verdef_name(const struct priv *pv, unsigned v)
{
    const Verdef *d = pv->verdef;
    for (unsigned i = 0; d && i < pv->verdefnum; i++) {
        if ((d->vd_ndx & 0x7fff) == v)
            return pv->strtab + ((const Verdaux *)((const char *)d + d->vd_aux))->vda_name;
        d = (const Verdef *)((const char *)d + d->vd_next);
    }
    return 0;
}

/* The version a reference asks for: "GLIBCXX_3.4.11" of symbol@GLIBCXX_3.4.11. */
static const char *verneed_name(const struct priv *pv, unsigned v)
{
    const Verneed *n = pv->verneed;
    for (unsigned i = 0; n && i < pv->verneednum; i++) {
        const Vernaux *a = (const Vernaux *)((const char *)n + n->vn_aux);
        for (unsigned j = 0; j < n->vn_cnt; j++) {
            if ((a->vna_other & 0x7fff) == v)
                return pv->strtab + a->vna_name;
            a = (const Vernaux *)((const char *)a + a->vna_next);
        }
        n = (const Verneed *)((const char *)n + n->vn_next);
    }
    return 0;
}

/* A definition of `name` in one library. With a version, that version of
 * it (or one from a library without versions); without, the default one. */
static const Sym *lookup_in(const struct solib *lib, const char *name, const char *version)
{
    const struct priv *pv = P(lib);
    const Sym *hidden = 0;
    for (uint32_t i = pv->bucket[name_hash(name) & (pv->nbucket - 1)]; i; i = pv->chain[i]) {
        const Sym *s = &pv->symtab[i];
        if (strcmp(pv->strtab + s->st_name, name))
            continue;
        if (!pv->versym)
            return s;
        unsigned v = pv->versym[i];
        if (version) {
            const char *have = (v & 0x7fff) >= 2 ? verdef_name(pv, v & 0x7fff) : 0;
            if (!have || !strcmp(have, version))
                return s;
        } else if (!(v & 0x8000)) {
            return s;
        } else if (!hidden) {
            hidden = s;
        }
    }
    return hidden;
}

static void *sym_addr(const struct solib *lib, const Sym *s)
{
    void *addr = lib->base + s->st_value;
    if ((s->st_info & 15) == STT_GNU_IFUNC)
        addr = ((void *(*)(void))addr)();
    return addr;
}

void *solib_sym(struct solib *lib, const char *name)
{
    for (int i = 0; i < nlibs; i++) {
        if (lib && lib != &libs[i])
            continue;
        const Sym *s = lookup_in(&libs[i], name, 0);
        if (s && (s->st_info & 15) != STT_TLS)
            return sym_addr(&libs[i], s);
    }
    return !lib && fallback ? fallback(name) : 0;
}

/* A call through a symbol nobody defined ends here. */
static void unresolved_call(void)
{
    fprintf(stderr, "solib: call to an unresolved symbol (see the list printed at load time)\n");
    abort();
}

struct binding {
    const struct solib *lib;        /* where it is defined; NULL: the program's table, or nowhere */
    const Sym  *sym;
    void       *addr;
    int         found;
};

static void bind(struct solib *lib, unsigned symidx, struct binding *b)
{
    struct priv *pv = P(lib);
    const Sym *ref = &pv->symtab[symidx];
    const char *name = pv->strtab + ref->st_name;
    const char *version = 0;

    memset(b, 0, sizeof(*b));
    if (!symidx) {                              /* the library itself */
        b->lib = lib;
        b->found = 1;
        return;
    }
    if (pv->versym && (pv->versym[symidx] & 0x7fff) >= 2) {
        unsigned v = pv->versym[symidx] & 0x7fff;
        if (!(version = verneed_name(pv, v)))
            version = verdef_name(pv, v);
    }
    for (int i = 0; i < nlibs; i++) {
        const Sym *s = lookup_in(&libs[i], name, version);
        if (!s)
            continue;
        b->lib = &libs[i];
        b->sym = s;
        b->addr = (s->st_info & 15) == STT_TLS ? 0 : sym_addr(&libs[i], s);
        b->found = 1;
        lib->n_from_libs++;
        return;
    }
    if (fallback && (b->addr = fallback(name)) != 0) {
        b->found = 1;
        lib->n_from_shim++;
        return;
    }
    if ((ref->st_info >> 4) == STB_WEAK) {
        lib->n_weak_undef++;
        return;
    }
    for (unsigned i = 0; i < lib->n_unresolved; i++)
        if (!strcmp(lib->unresolved[i], name))
            return;
    const char **list = realloc(lib->unresolved, (lib->n_unresolved + 1) * sizeof(*list));
    if (list) {
        lib->unresolved = list;
        list[lib->n_unresolved++] = name;
    }
}

/* Where a TLS symbol is, as an offset from the thread pointer. */
static long tls_offset(const struct binding *b, int64_t addend)
{
    return b->lib->tls_tpoff + (long)(b->sym ? b->sym->st_value : 0) + addend;
}

static void relocate(struct solib *lib, const Rela *r, size_t n)
{
    for (size_t i = 0; i < n; i++, r++) {
        uint64_t *where = (uint64_t *)(lib->base + r->r_offset);
        unsigned type = (unsigned)(r->r_info & 0xffffffff), symidx = (unsigned)(r->r_info >> 32);
        struct binding b;

        if (type == R_AARCH64_RELATIVE) {
            *where = (uint64_t)lib->base + (uint64_t)r->r_addend;
            lib->n_relative++;
            continue;
        }
        if (type == R_AARCH64_IRELATIVE) {
            *where = (uint64_t)((void *(*)(void))(lib->base + r->r_addend))();
            lib->n_irelative++;
            continue;
        }
        if (type != R_AARCH64_ABS64 && type != R_AARCH64_GLOB_DAT && type != R_AARCH64_JUMP_SLOT &&
            type != R_AARCH64_TLSDESC && type != R_AARCH64_TLS_TPREL) {
            if (lib->n_unsupported++ < 4)
                fprintf(stderr, "solib: %s: relocation type %u at 0x%lx is not supported\n",
                        lib->name, type, (unsigned long)r->r_offset);
            continue;
        }
        bind(lib, symidx, &b);
        switch (type) {
        case R_AARCH64_ABS64:
        case R_AARCH64_GLOB_DAT:
        case R_AARCH64_JUMP_SLOT:
            if (type == R_AARCH64_ABS64) lib->n_abs64++;
            else if (type == R_AARCH64_GLOB_DAT) lib->n_glob_dat++;
            else lib->n_jump_slot++;
            if (b.found)
                *where = (uint64_t)b.addr + (uint64_t)r->r_addend;
            else if (type == R_AARCH64_JUMP_SLOT && (P(lib)->symtab[symidx].st_info >> 4) != STB_WEAK)
                *where = (uint64_t)unresolved_call;
            else
                *where = 0;                     /* a weak reference, or data nobody has */
            break;
        case R_AARCH64_TLSDESC:
        case R_AARCH64_TLS_TPREL:
            if (type == R_AARCH64_TLSDESC) lib->n_tlsdesc++; else lib->n_tprel++;
            if (!b.found || !b.lib || !b.lib->tls_memsz) {
                fprintf(stderr, "solib: %s: thread-local symbol %s has no definition\n", lib->name,
                        P(lib)->strtab + P(lib)->symtab[symidx].st_name);
                lib->n_unsupported++;
                break;
            }
            if (type == R_AARCH64_TLSDESC) {
                where[0] = (uint64_t)solib_tlsdesc_static;
                where[1] = (uint64_t)tls_offset(&b, r->r_addend);
            } else {
                where[0] = (uint64_t)tls_offset(&b, r->r_addend);
            }
            break;
        }
    }
}

int solib_link(void)
{
    int bad = 0;
    uintptr_t tp;
    __asm__("mrs %0, tpidr_el0" : "=r"(tp));

    /* first every library's place in the TLS block: a relocation in one may
     * name a variable of another */
    for (int i = 0; i < nlibs; i++) {
        struct solib *lib = &libs[i];
        if (lib->linked || !lib->tls_memsz)
            continue;
        size_t off = ALIGN_UP(tls_used, lib->tls_align);
        if (lib->tls_align > 64 || off + lib->tls_memsz > SOLIB_TLS_SIZE) {
            snprintf(errbuf, sizeof(errbuf), "%s: %lu bytes of TLS (alignment %lu) do not fit the block",
                     lib->name, (unsigned long)lib->tls_memsz, (unsigned long)lib->tls_align);
            fprintf(stderr, "solib: %s\n", errbuf);
            lib->n_unsupported++;
            continue;
        }
        memcpy(tls_master + off, lib->base + lib->tls_vaddr, lib->tls_filesz);
        tls_used = off + lib->tls_memsz;
        lib->tls_tpoff = (long)((uintptr_t)solib_tls_block + off - tp);
    }
    solib_thread_attach();                      /* this thread */
    char *image = tls_image_block();            /* and the ones to come */
    if (image)
        memcpy(image + TLS_HEAD, tls_master + TLS_HEAD, tls_used - TLS_HEAD);

    for (int i = 0; i < nlibs; i++) {
        struct solib *lib = &libs[i];
        if (lib->linked)
            continue;
        relocate(lib, P(lib)->rela, P(lib)->nrela);
        relocate(lib, P(lib)->jmprel, P(lib)->njmprel);
        sync_code(lib->map, lib->map_size);
        lib->linked = 1;
        bad += (int)(lib->n_unresolved + lib->n_unsupported);
    }
    return bad;
}

/* ---- constructors -------------------------------------------------------------- */

static void run_init(struct solib *lib)
{
    struct priv *pv = P(lib);
    static char *argv[] = { "solib", 0 }, *envp[] = { 0 };
    typedef void (*init_fn)(int, char **, char **);

    if (lib->inited || !lib->linked || pv->visiting)
        return;
    pv->visiting = 1;
    for (int n = 0; n < lib->nneeded; n++) {
        struct solib *dep = by_name(lib->needed[n]);
        if (dep)
            run_init(dep);
    }
    pv->visiting = 0;
    lib->inited = 1;
    if (pv->init) {
        ((init_fn)(lib->base + pv->init))(1, argv, envp);
        lib->n_init++;
    }
    const uint64_t *arr = (const uint64_t *)(lib->base + pv->init_array);
    for (size_t i = 0; i < pv->init_arraysz / 8; i++) {
        if (arr[i] == 0 || arr[i] == ~0UL)
            continue;
        ((init_fn)arr[i])(1, argv, envp);
        lib->n_init++;
    }
}

void solib_run_init(void)
{
    for (int i = 0; i < nlibs; i++)
        run_init(&libs[i]);
}

/* ---- for the unwinder ---------------------------------------------------------- */

int solib_iterate_phdr(int (*cb)(struct solib_phdr_info *, size_t, void *), void *data)
{
    int r = 0;
    for (int i = 0; i < nlibs && !r; i++) {
        struct solib_phdr_info info = { 0 };
        info.dlpi_addr = (uint64_t)libs[i].base;
        info.dlpi_name = libs[i].path;
        info.dlpi_phdr = libs[i].phdr;
        info.dlpi_phnum = (uint16_t)libs[i].phnum;
        info.dlpi_adds = (unsigned long long)nlibs;
        r = cb(&info, sizeof(info), data);
    }
    return r;
}

int solib_find_object(void *pc, struct solib_find_object *result)
{
    struct solib *lib = solib_by_addr(pc);
    if (!lib)
        return -1;
    memset(result, 0, sizeof(*result));
    result->dlfo_map_start = lib->map;
    result->dlfo_map_end = lib->map + lib->map_size;
    result->dlfo_link_map = &P(lib)->link_map;
    result->dlfo_eh_frame = (void *)P(lib)->eh_frame_hdr;
    return 0;
}
