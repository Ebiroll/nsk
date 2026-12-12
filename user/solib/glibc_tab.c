/* The table: every C library symbol the loaded libraries may import, by its
 * glibc name. See glibc.h.
 *
 *   D(name)        NSK's function of that name does (same arguments, same
 *                  layouts, same results)
 *   A(name, nsk)   NSK's function `nsk` does
 *   G(name)        g_<name> in glibc_*.c translates
 *   GA(name, g)    g_<g> does
 *   V(name, addr)  an object
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <math.h>
#include <fenv.h>
#include <time.h>
#include <sys/time.h>
#include <unistd.h>
#include "glibc.h"

int __cxa_atexit(void (*fn)(void *), void *arg, void *dso);
int __cxa_thread_atexit_impl(void (*fn)(void *), void *arg, void *dso);
extern char g___libc_single_threaded;

#define SYMBOLS \
    /* memory and strings */ \
    D(abort) D(aligned_alloc) D(calloc) D(free) D(malloc) D(realloc) \
    D(memchr) D(memcmp) D(memcpy) D(memmove) D(memset) \
    D(strchr) D(strcmp) D(strcpy) D(strlen) D(strncmp) D(strncpy) D(strrchr) D(strspn) D(strstr) \
    D(strdup) A(__strdup, strdup) D(strcasecmp) D(strncasecmp) \
    D(strtof) D(strtol) D(strtoll) D(strtoul) D(strtold) G(strtold_l) G(__strtod_l) G(__strtof_l) \
    D(rand) D(srand) D(isspace) D(tolower) D(toupper) G(strerror) \
    /* math: musl's; glibc's __x_finite are x without the errno setting */ \
    D(cos) D(cosf) D(erf) D(erff) D(log1pf) D(lrint) D(lrintf) D(sin) D(sinf) D(tanhf) \
    D(fegetround) D(fesetround) G(frexpl) \
    A(__exp_finite, exp) A(__expf_finite, expf) A(__fmodf_finite, fmodf) A(__log2_finite, log2) \
    A(__log2f_finite, log2f) A(__log_finite, log) A(__logf_finite, logf) A(__pow_finite, pow) \
    A(__powf_finite, powf) \
    /* stdio: a FILE * is NSK's, the libraries only pass it around */ \
    V(stdin, &stdin) V(stdout, &stdout) V(stderr, &stderr) \
    D(fclose) D(fflush) D(fgets) D(fileno) D(fputc) D(fputs) D(fread) D(fseek) D(ftell) D(fwrite) \
    D(getc) D(putc) D(puts) D(ungetc) G(vfprintf) G(vsnprintf) G(vsprintf) G(printf) G(fprintf) \
    G(snprintf) G(sprintf) A(__isoc99_sscanf, sscanf) A(fseeko64, fseek) A(ftello64, ftell) \
    G(fopen) GA(fopen64, fopen) G(fdopen) G(setvbuf) G(getwc) G(putwc) G(ungetwc) \
    /* files */ \
    G(open) G(openat) G(close) G(read) G(write) G(writev) G(lseek64) GA(lseek, lseek64) G(access) \
    G(stat) G(lstat) G(fstat64) GA(fstat, fstat64) G(__xstat) G(__lxstat) G(__fxstat) G(__xmknod) \
    G(opendir) G(fdopendir) G(readdir) G(readdir_r) G(closedir) G(dirfd) \
    G(mkdir) G(remove) G(rename) G(rmdir) G(unlinkat) G(link) G(symlink) G(readlink) G(realpath) \
    G(truncate) G(chmod) G(chown) G(fchmod) G(fchmodat) G(utimensat) G(chdir) G(getcwd) G(statvfs) \
    G(sendfile) G(fpathconf) G(ioctl) G(mmap) GA(mmap64, mmap) G(munmap) G(poll) \
    /* threads */ \
    G(pthread_create) G(pthread_join) G(pthread_detach) G(pthread_self) G(pthread_once) \
    G(pthread_mutex_init) G(pthread_mutex_destroy) G(pthread_mutex_lock) G(pthread_mutex_trylock) \
    G(pthread_mutex_unlock) G(pthread_cond_init) G(pthread_cond_destroy) G(pthread_cond_wait) \
    G(pthread_cond_timedwait) G(pthread_cond_signal) G(pthread_cond_broadcast) \
    G(pthread_rwlock_rdlock) G(pthread_rwlock_wrlock) G(pthread_rwlock_unlock) \
    G(pthread_key_create) GA(__pthread_key_create, pthread_key_create) G(pthread_key_delete) \
    G(pthread_getspecific) G(pthread_setspecific) \
    /* locales: "C" only; wide characters */ \
    G(setlocale) G(localeconv) G(nl_langinfo) G(__nl_langinfo_l) G(__newlocale) GA(newlocale, __newlocale) \
    G(__duplocale) G(__freelocale) GA(freelocale, __freelocale) G(__uselocale) GA(uselocale, __uselocale) \
    G(__ctype_get_mb_cur_max) G(__strcoll_l) G(__strxfrm_l) G(__strftime_l) G(__wcscoll_l) \
    G(__wcsxfrm_l) G(__wcsftime_l) G(__wctype_l) G(__iswctype_l) G(__towlower_l) G(__towupper_l) \
    G(btowc) G(wctob) G(mbrtowc) G(wcrtomb) G(mbsrtowcs) G(mbsnrtowcs) G(wcsnrtombs) \
    G(wcslen) G(wcscmp) G(wmemchr) G(wmemcmp) G(wmemcpy) G(wmemmove) G(wmemset) \
    G(iconv_open) G(iconv) G(iconv_close) G(gettext) G(dgettext) G(bindtextdomain) G(bind_textdomain_codeset) \
    /* the process, time, the system */ \
    D(exit) D(__cxa_atexit) D(__cxa_thread_atexit_impl) G(__cxa_finalize) G(__assert_fail) \
    G(__errno_location) G(getenv) GA(secure_getenv, getenv) G(__getauxval) GA(getauxval, __getauxval) \
    G(get_nprocs) G(sysconf) G(getpagesize) G(geteuid) G(syscall) G(system) G(arc4random) G(getentropy) \
    D(time) D(gettimeofday) D(usleep) D(nanosleep) G(clock_gettime) G(localtime_r) \
    V(__libc_single_threaded, &g___libc_single_threaded) \
    /* the dynamic linker */ \
    G(dlopen) G(dlsym) G(dlerror) G(dlclose) G(dl_iterate_phdr) G(_dl_find_object)

#define D(name)
#define A(name, nsk)
#define V(name, addr)
#define G(name)       void g_##name(void);
#define GA(name, g)
SYMBOLS
#undef D
#undef A
#undef V
#undef G
#undef GA

static const struct { const char *name; void *addr; } table[] = {
#define D(name)       { #name, (void *)name },
#define A(name, nsk)  { #name, (void *)nsk },
#define V(name, addr) { #name, (void *)(addr) },
#define G(name)       { #name, (void *)g_##name },
#define GA(name, g)   { #name, (void *)g_##g },
    SYMBOLS
};

int glibc_table_size(void)
{
    return (int)(sizeof(table) / sizeof(table[0]));
}

void *glibc_lookup(const char *name)
{
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++)
        if (!strcmp(table[i].name, name))
            return table[i].addr;
    return 0;
}
