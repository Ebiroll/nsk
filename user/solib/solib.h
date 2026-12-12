/* user/solib: a loader for aarch64 ELF shared objects inside an NSK program.
 *
 * An NSK program is a static executable. With this it can bring in shared
 * libraries built for another system (Linux: see glibc.h for the C library
 * they expect) from files, link them against each other and against a table
 * of functions the program provides, and call into them. See docs/RKNN.md.
 *
 * Not thread safe: load and link from one thread, before the libraries run.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define SOLIB_MAX        8
#define SOLIB_MAX_NEEDED 12

struct solib {
    char        name[40];           /* DT_SONAME, or the file's name */
    char        path[96];
    uint8_t    *map;                /* the memory all segments are in */
    size_t      map_size;
    uint8_t    *base;               /* what is added to the file's addresses */
    size_t      file_size;
    const void *phdr;               /* program headers, in the mapping */
    int         phnum;
    const char *needed[SOLIB_MAX_NEEDED];
    int         nneeded;

    /* thread-local storage: the library's image and where its block lies
     * in every thread, as an offset from the thread pointer */
    uint64_t    tls_vaddr, tls_filesz, tls_memsz, tls_align;
    long        tls_tpoff;

    /* what relocation did */
    unsigned    n_relative, n_abs64, n_glob_dat, n_jump_slot, n_tlsdesc, n_tprel, n_irelative;
    unsigned    n_unsupported;      /* relocation types the loader does not know */
    unsigned    n_from_shim;        /* symbols bound to the program's table */
    unsigned    n_from_libs;        /* symbols bound to a loaded library */
    unsigned    n_weak_undef;       /* weak references nobody defines: left 0, as on Linux */
    const char **unresolved;        /* names nobody defines; calls to them end the program */
    unsigned    n_unresolved;
    unsigned    n_init;             /* constructors run: DT_INIT + DT_INIT_ARRAY */
    int         linked, inited;
    void       *priv;
};

/* The program's own symbols: asked after all loaded libraries. */
void solib_set_fallback(void *(*lookup)(const char *name));

/* Load one file: map its segments, read its dynamic section. No relocation
 * yet. NULL on failure, see solib_error(). */
struct solib *solib_load(const char *path);

/* Load `name` from directory `dir` and, after it, every library it needs
 * that is not in `provided` (a NULL-terminated list of names the program's
 * table stands in for, like "libc.so.6"). Returns the first one. */
struct solib *solib_load_deps(const char *dir, const char *name, const char *const *provided);

/* Relocate everything loaded and not yet linked. Returns the number of
 * unresolved symbols and unsupported relocations, 0 when all is well. */
int solib_link(void);

/* Run the constructors of everything linked and not yet initialised, a
 * library's dependencies before the library. */
void solib_run_init(void);

void *solib_sym(struct solib *lib, const char *name);   /* lib NULL: all of them, then the program's table */
struct solib *solib_by_index(int i);                    /* in load order; NULL at the end */
struct solib *solib_by_addr(const void *addr);          /* whose mapping an address is in */
const char *solib_error(void);

/* Thread-local storage. Libraries get a part of one block the program
 * carries in its own TLS segment, so every thread has it. A thread created
 * after solib_link() starts with the libraries' initial values if the
 * program was linked with the two --defsym options in rknn.mk; a thread
 * can also ask for them itself, before it first runs library code. */
void solib_thread_attach(void);
size_t solib_tls_used(void);

/* What a Linux library asks the dynamic linker; glibc's layouts. */
struct solib_phdr_info {
    uint64_t    dlpi_addr;
    const char *dlpi_name;
    const void *dlpi_phdr;
    uint16_t    dlpi_phnum;
    unsigned long long dlpi_adds, dlpi_subs;
    size_t      dlpi_tls_modid;
    void       *dlpi_tls_data;
};
int solib_iterate_phdr(int (*cb)(struct solib_phdr_info *, size_t, void *), void *data);
struct solib_find_object {
    unsigned long long dlfo_flags;
    void       *dlfo_map_start, *dlfo_map_end;
    void       *dlfo_link_map;
    void       *dlfo_eh_frame;
    unsigned long long reserved[7];
};
int solib_find_object(void *pc, struct solib_find_object *result);
