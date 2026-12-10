/*
 * utest: unit tests that run at EL0, inside a process. They cover what
 * only a process can check: the C library, that the kernel refuses bad
 * pointers and privileged calls from EL0, and threads, messages and sync
 * objects between threads of one process.
 *
 * To add a test: write a static function using CHECK(), call it from main.
 */
#ifdef __USAGE
%C - unit tests at EL0: C library, refused pointers, threads, sync objects

%C
#endif
#include <stdio.h>
#include <ctype.h>
#include <strings.h>
#include <time.h>
#include <sched.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <pthread.h>
#include <semaphore.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <dirent.h>
#include <glob.h>
#include <termios.h>
#include <sys/select.h>
#include <nsk.h>
#include "nskinfo.h"

static int passed, failed;

#define CHECK(cond) do { \
    if (cond) passed++; \
    else { failed++; printf("  utest FAILED at line %d: %s\n", __LINE__, #cond); } } while (0)

#define KERNEL_ADDR ((void *)0xFFFFFF8000200000UL)
#define NULL_PAGE   ((void *)16)

/* ---- C library --------------------------------------------------------------------- */

static int fmt(const char *want, const char *f, ...)
{
    char b[64];
    va_list ap;
    va_start(ap, f);
    int n = vsnprintf(b, sizeof(b), f, ap);
    va_end(ap);
    if (strcmp(b, want) || n != (int)strlen(want)) {
        printf("  utest: got [%s], want [%s]\n", b, want);
        return 0;
    }
    return 1;
}

static void t_printf(void)
{
    char b[8];
    CHECK(fmt("0", "%d", 0));
    CHECK(fmt("-2147483648", "%d", -2147483647 - 1));
    CHECK(fmt("   42|42   |00042", "%5d|%-5d|%05d", 42, 42, 42));
    CHECK(fmt("-0042", "%05d", -42));
    CHECK(fmt("ff|FF|10|3000000000", "%x|%X|%o|%u", 255, 255, 8, 3000000000u));
    CHECK(fmt("-5|123456789012345|7", "%ld|%lld|%zu", -5L, 123456789012345LL, (size_t)7));
    CHECK(fmt("ffffffffffffffff", "%lx", ~0UL));
    CHECK(fmt("ab|      ab|ab      |ab", "%s|%8s|%-8s|%.2s", "ab", "ab", "ab", "abcdef"));
    CHECK(fmt("x%|(null)", "%c%%|%s", 'x', (char *)0));
    CHECK(fmt("   7|7   |ab", "%*d|%-*d|%.*s", 4, 7, 4, 7, 2, "abcdef"));
    CHECK(fmt("0x1000", "%p", (void *)0x1000));
    CHECK(fmt("50% of 8", "%d%% of %d", 50, 8));
    CHECK(fmt("08:0A|007|-007|  007|", "%.2X:%.2X|%.3d|%.3d|%5.3u|%.0d", 8, 10, 7, -7, 7, 0));
    CHECK(fmt("  042", "%05.3d", 42));             /* a precision turns off the '0' flag */
    CHECK(snprintf(b, 4, "abcdef") == 6 && !strcmp(b, "abc"));
    CHECK(snprintf(0, 0, "hello") == 5);
    CHECK(strlen("hello") == 5 && strcmp("abc", "abd") < 0 && !memcmp("abc", "abd", 2));
}

static void t_sscanf(void)
{
    int a = 0, b = 0, n = 0;
    unsigned u = 0;
    unsigned char hh = 0;
    long long ll = 0;
    char s1[16] = "", s2[16] = "";
    CHECK(sscanf("12 -34", "%d %d", &a, &b) == 2 && a == 12 && b == -34);
    CHECK(sscanf("2.4.0", "%d.%d.%u", &a, &b, &u) == 3 && a == 2 && b == 4 && u == 0);
    CHECK(sscanf("candidate 1 UDP 2129249535 10.0.2.15 59844 typ host", "%s %d %s %u %s %d typ %s",
                 s1, &a, s2, &u, s2, &b, s1) == 7 && u == 2129249535u && b == 59844 && !strcmp(s1, "host") &&
          !strcmp(s2, "10.0.2.15"));
    CHECK(sscanf("ff 0x10 010 -9000000000", "%x %i %i %lld", &a, &b, &n, &ll) == 4 && a == 255 && b == 16 &&
          n == 8 && ll == -9000000000LL);
    CHECK(sscanf("300", "%hhu", &hh) == 1 && hh == 44);
    CHECK(sscanf("abcdef", "%3s%n", s1, &n) == 1 && !strcmp(s1, "abc") && n == 3);
    CHECK(sscanf("key=value;", "%[^=]=%[a-z]", s1, s2) == 2 && !strcmp(s1, "key") && !strcmp(s2, "value"));
    CHECK(sscanf("xy", "%c%c", s1, s1 + 1) == 2 && s1[0] == 'x' && s1[1] == 'y');
    CHECK(sscanf("12 abc", "%d %d", &a, &b) == 1);  /* stops at the first mismatch */
    CHECK(sscanf("", "%d", &a) == EOF && sscanf("   ", "%d", &a) == EOF);
    CHECK(sscanf("7", "%*d") == 0);
}

static void t_libc(void)
{
    uint64_t t0 = 0;
    errno = 0;
    CHECK(write(999, "x", 1) == -1 && errno == EBADF);
    CHECK(read(999, &t0, 1) == -1 && close(999) == -1 && errno == EBADF);
    errno = 0;
    CHECK(open("/dev/nothing", O_RDWR) == -1 && errno == ENOENT);
    int fd = open("/dev/ser1", O_RDWR);
    CHECK(fd > 2 && write(fd, "", 0) == 0 && close(fd) == 0 && close(fd) == -1);
    CHECK(getpid() > 0 && pthread_self() > 0 && pthread_self() == gettid());
    t0 = ClockTime();
    usleep(3000);
    uint64_t us = (ClockTime() - t0) / 1000;
    if (us < 1500 || us >= 100000)
        printf("  utest: usleep(3000) took %lu us\n", us);
    CHECK(us >= 1500 && us < 100000);            /* loose: a sleep counts from the last tick,
                                                   and an emulator adds jitter */
}

/* ---- files: open, read, readdir on the image filesystem ------------------------------ */

static void t_files(void)
{
    char buf[64] = "";
    int fd = open("/etc/motd", O_RDONLY);
    CHECK(fd > 2);
    CHECK(read(fd, buf, 7) == 7 && !memcmp(buf, "Welcome", 7));
    long n, total = 7;
    while ((n = read(fd, buf, 16)) > 0)                     /* the rest, in small pieces */
        total += n;
    CHECK(n == 0 && total > 40 && total < 200 && buf[(total - 7 - 1) % 16] == '\n');
    CHECK(read(fd, buf, sizeof(buf)) == 0);                 /* end of file stays end of file */
    CHECK(write(fd, "x", 1) == -1 && errno == EROFS);
    CHECK(close(fd) == 0 && read(fd, buf, 1) == -1);

    int link = open("/etc/issue", O_RDONLY);                /* a symbolic link to motd */
    CHECK(link > 2 && read(link, buf, 7) == 7 && !memcmp(buf, "Welcome", 7) && close(link) == 0);
    errno = 0;
    CHECK(open("/etc/nothing", O_RDONLY) == -1 && errno == ENOENT);

    DIR *d = opendir("/proc/boot");
    struct dirent *e;
    int files = 0, has_self = 0, sane = 1;
    CHECK(d != 0);
    while (d && (e = readdir(d)) != 0) {
        files++;
        has_self |= !strcmp(e->d_name, "utest") && S_ISREG(e->d_mode) && e->d_size > 1000;
        sane &= e->d_namelen == strlen(e->d_name) && !strchr(e->d_name, '/');
    }
    CHECK(files >= 8 && has_self && sane);
    CHECK(d && closedir(d) == 0);
    d = opendir("/");
    files = 0;
    int has_dev = 0;
    while (d && (e = readdir(d)) != 0) {
        files++;
        has_dev += !strcmp(e->d_name, "dev") && S_ISDIR(e->d_mode);
    }
    CHECK(files >= 3 && has_dev == 1);                      /* etc, proc; dev from the registered names */
    if (d) closedir(d);
    d = opendir("/dev");                                    /* registered names only, no server */
    int has_ser = 0;
    while (d && (e = readdir(d)) != 0)
        has_ser += !strcmp(e->d_name, "ser1") && S_ISCHR(e->d_mode);
    CHECK(d && has_ser == 1);
    if (d) closedir(d);
    CHECK(opendir("/nowhere") == 0);

    struct nsk_thread_info ti;
    struct nsk_sys_info si;
    CHECK(nsk_info(NSK_INFO_SYS, 0, &si) == 0 && si.pages_free > 0);
    CHECK(nsk_info(NSK_INFO_THREAD, 0, &ti) == 0 && !strcmp(ti.name, "idle"));
    CHECK(nsk_info(NSK_INFO_SYS, 0, KERNEL_ADDR) == -EFAULT);
}

/* ---- the kernel must refuse these -------------------------------------------------- */

static void *sleeper(void *arg)
{
    usleep(20000);
    return arg;
}

static void t_bad_pointers(void)
{
    int con = __stdio_fd;                       /* any valid connection will do */
    int chid = ChannelCreate(0);
    char buf[16];
    struct sigevent ev;
    struct sched_param sp;
    pthread_t t;
    SIGEV_PULSE_INIT(&ev, con, 10, 1, 0);

    CHECK(MsgSend(con, KERNEL_ADDR, 16, 0, 0) == -EFAULT);              /* send from kernel memory */
    CHECK(MsgSend(con, NULL_PAGE, 16, 0, 0) == -EFAULT);                /* send from nothing */
    CHECK(MsgSend(con, "x", 2, KERNEL_ADDR, 16) == -EFAULT);            /* reply into kernel memory */
    CHECK(MsgSend(con, "x", 2, (void *)t_bad_pointers, 8) == -EFAULT);  /* reply into our own code */
    CHECK(MsgSend(con, buf, 3 * 4096, 0, 0) == -EFAULT);                /* runs past the top of our stack */
    CHECK(MsgReceive(chid, KERNEL_ADDR, 16, 0) == -EFAULT);
    CHECK(MsgReceive(chid, (void *)t_bad_pointers, 8, 0) == -EFAULT);
    CHECK(pthread_setname_np(0, KERNEL_ADDR) == -EFAULT);
    CHECK(nsk_run(NULL_PAGE, 0, 0) == -EFAULT);
    CHECK(SchedGet(0, 0, KERNEL_ADDR) == -EFAULT);
    CHECK(SchedGet(0, 0, &sp) == SCHED_RR && sp.sched_priority == 10);
    CHECK(SyncMutexLock(KERNEL_ADDR) == -EFAULT);
    CHECK(SyncMutexLock((sync_t *)((char *)&sp + 1)) == -EFAULT);       /* misaligned */
    CHECK(SyncCondvarWait(NULL_PAGE, NULL_PAGE) == -EFAULT);
    CHECK(SyncSemWait(KERNEL_ADDR) == -EFAULT && SyncSemPost(KERNEL_ADDR) == -EFAULT);
    CHECK(pthread_create(&t, 0, sleeper, 0) == 0);
    CHECK(ThreadJoin(t, KERNEL_ADDR) == -EFAULT);                       /* status into kernel memory */
    CHECK(pthread_join(t, 0) == 0);

    CHECK(InterruptAttachEvent(250, &ev, 0) == -EPERM);                 /* we have no I/O privilege */
    errno = 0;
    CHECK(mmap_device_memory(0, 4096, PROT_READ, 0, 0x09000000) == MAP_FAILED && errno == EPERM);
    uint64_t phys = 0;
    CHECK(nsk_dma_alloc(4096, &phys) == MAP_FAILED && errno == EPERM && phys == 0);
    CHECK(nsk_run_io("/proc/boot/hello", 0, 0) == -EPERM);              /* nor can we hand it out */
    CHECK(ChannelDestroy(1) == -EPERM);                                 /* not our channel */
    CHECK(ThreadJoin(1, 0) == -ESRCH);                                  /* the idle thread is not ours */
    CHECK(__kercall(999, 0, 0, 0, 0, 0) == -ENOSYS);
}

/* ---- threads ------------------------------------------------------------------------ */

static char own_stack[16384] __attribute__((aligned(16)));

static void *big_frame(void *arg)
{
    volatile char buf[200 * 1024];              /* needs the 256 KiB stack it asked for */
    for (unsigned i = 0; i < sizeof(buf); i += 4096)
        buf[i] = (char)(i >> 12);
    long ok = 1;
    for (unsigned i = 0; i < sizeof(buf); i += 4096)
        ok &= buf[i] == (char)(i >> 12);
    return (void *)(ok + (long)arg);
}

static void *where_am_i(void *arg)
{
    (void)arg;
    char local;
    return (void *)(long)(&local >= own_stack && &local < own_stack + sizeof(own_stack) &&
                          __tls()->__stackaddr == (void *)own_stack);
}

static void t_thread_attrs(void)
{
    pthread_attr_t a = { 0 };
    pthread_t t;
    void *v = 0;

    a.__stacksize = 256 * 1024;
    CHECK(pthread_create(&t, &a, big_frame, (void *)41) == 0 && pthread_join(t, &v) == 0 &&
          (long)v == 42);

    a.__stacksize = sizeof(own_stack);
    a.__stackaddr = own_stack;
    CHECK(pthread_create(&t, &a, where_am_i, 0) == 0 && pthread_join(t, &v) == 0 && (long)v == 1);

    a.__stackaddr = 0;
    a.__stacksize = 64UL << 20;                 /* more than a stack slot holds */
    CHECK(pthread_create(&t, &a, where_am_i, 0) == EINVAL);
    a.__stacksize = 0;
    a.__param.sched_priority = 300;
    CHECK(pthread_create(&t, &a, where_am_i, 0) == EINVAL);
    a.__param.sched_priority = 0;
    a.__stackaddr = KERNEL_ADDR;                /* a stack we do not own */
    a.__stacksize = 8192;
    CHECK(pthread_create(&t, &a, where_am_i, 0) == EINVAL);

    CHECK(pthread_join(t, 0) == ESRCH);         /* already joined */
    CHECK(pthread_join(pthread_self(), 0) == EDEADLK);
}

/* ---- messages between threads of one process: a server at EL0 ------------------------ */

static int srv_chid;

static void *server(void *arg)
{
    (void)arg;
    char in[16];
    for (;;) {
        int rcvid = MsgReceive(srv_chid, in, sizeof(in), 0);
        if (rcvid == 0)                         /* a pulse: stop */
            return (void *)7;
        if (!strcmp(in, "ping"))
            MsgReply(rcvid, 4, "pong", 5);
        else
            MsgError(rcvid, EINVAL);
    }
}

static void t_messages(void)
{
    pthread_t t;
    char out[8] = "";
    void *v = 0;
    srv_chid = ChannelCreate(0);
    int coid = ConnectAttach(0, 0, srv_chid, 0, 0);
    CHECK(srv_chid > 0 && coid > 0);
    CHECK(pthread_create(&t, 0, server, 0) == 0);
    CHECK(MsgSend(coid, "ping", 5, out, sizeof(out)) == 4 && !strcmp(out, "pong"));
    CHECK(MsgSend(coid, "what", 5, out, sizeof(out)) == -EINVAL);
    CHECK(MsgSendPulse(coid, 10, 1, 0) == 0);
    CHECK(pthread_join(t, &v) == 0 && (long)v == 7);
}

/* ---- sync objects ---------------------------------------------------------------------- */

static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static sem_t sem;
static int counter, turn, inside, max_inside;

static void *adder(void *arg)
{
    (void)arg;
    for (int i = 0; i < 100; i++) {
        pthread_mutex_lock(&mtx);
        int v = counter;
        if (i % 25 == 0)
            usleep(1000);                       /* sleep while holding it: others must wait */
        counter = v + 1;
        pthread_mutex_unlock(&mtx);
    }
    return 0;
}

static void *ponger(void *arg)                  /* strict alternation with main */
{
    long rounds = (long)arg;
    pthread_mutex_lock(&mtx);
    for (long i = 0; i < rounds; i++) {
        while (turn != 1)
            pthread_cond_wait(&cond, &mtx);
        turn = 0;
        counter++;
        pthread_cond_signal(&cond);
    }
    pthread_mutex_unlock(&mtx);
    return 0;
}

static void *limited(void *arg)
{
    (void)arg;
    sem_wait(&sem);
    int now = __atomic_add_fetch(&inside, 1, __ATOMIC_SEQ_CST);
    pthread_mutex_lock(&mtx);
    if (now > max_inside)
        max_inside = now;
    pthread_mutex_unlock(&mtx);
    usleep(2000);
    __atomic_sub_fetch(&inside, 1, __ATOMIC_SEQ_CST);
    sem_post(&sem);
    return 0;
}

static void t_sync(void)
{
    pthread_t t[4];
    pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;

    CHECK(pthread_mutex_unlock(&m) == EPERM);
    CHECK(pthread_mutex_lock(&m) == 0 && pthread_mutex_lock(&m) == EDEADLK);
    CHECK(pthread_mutex_trylock(&m) != 0 && pthread_mutex_unlock(&m) == 0 && m.__owner == 0);

    counter = 0;
    for (int i = 0; i < 3; i++)
        pthread_create(&t[i], 0, adder, 0);
    for (int i = 0; i < 3; i++)
        pthread_join(t[i], 0);
    CHECK(counter == 300 && mtx.__owner == 0);

    counter = 0;
    pthread_create(&t[0], 0, ponger, (void *)20);
    pthread_mutex_lock(&mtx);
    for (int i = 0; i < 20; i++) {
        turn = 1;
        pthread_cond_signal(&cond);
        while (turn != 0)
            pthread_cond_wait(&cond, &mtx);
    }
    pthread_mutex_unlock(&mtx);
    pthread_join(t[0], 0);
    CHECK(counter == 20);

    sem_init(&sem, 0, 2);
    for (int i = 0; i < 4; i++)
        pthread_create(&t[i], 0, limited, 0);
    for (int i = 0; i < 4; i++)
        pthread_join(t[i], 0);
    CHECK(max_inside == 2 && inside == 0 && sem.__count == 2);
}

/* ---- malloc and mmap ------------------------------------------------------------------ */

static unsigned long pages_free(void)
{
    struct nsk_sys_info si;
    nsk_info(NSK_INFO_SYS, 0, &si);
    return si.pages_free;
}

static void *heap_worker(void *arg)
{
    unsigned seed = (unsigned)(long)arg, bad = 0;
    unsigned char *slot[16] = { 0 };
    size_t len[16] = { 0 };
    for (int round = 0; round < 300; round++) {
        seed = seed * 1103515245u + 12345u;
        int i = (seed >> 16) % 16;
        if (slot[i]) {                              /* check the pattern, then free */
            for (size_t k = 0; k < len[i]; k++)
                bad += slot[i][k] != (unsigned char)(i * 7 + (long)arg);
            free(slot[i]);
            slot[i] = 0;
        } else {
            len[i] = 1 + (seed >> 8) % 700;
            slot[i] = malloc(len[i]);
            if (!slot[i]) { bad++; continue; }
            memset(slot[i], (int)(i * 7 + (long)arg), len[i]);
        }
    }
    for (int i = 0; i < 16; i++)
        free(slot[i]);
    return (void *)(long)bad;
}

static void t_malloc(void)
{
    char *a = malloc(1), *b = malloc(100), *c = malloc(0);
    CHECK(a && b && c && a != b && b != c);
    CHECK(!((unsigned long)a & 15) && !((unsigned long)b & 15));
    memset(b, 0x5a, 100);
    free(a);
    char *a2 = malloc(1);
    CHECK(a2 == a);                                 /* the hole is reused */
    b = realloc(b, 5000);                           /* has to move, contents kept */
    int kept = b != 0;
    for (int i = 0; kept && i < 100; i++)
        kept = b[i] == 0x5a;
    CHECK(kept);
    char *same = realloc(b, 10);
    CHECK(same == b);                               /* shrinking stays in place */
    free(a2); free(same); free(c);
    free(0);                                        /* allowed */

    int *z = calloc(1000, sizeof(int));
    int zero = z != 0;
    for (int i = 0; zero && i < 1000; i++)
        zero = z[i] == 0;
    CHECK(zero);
    free(z);
    errno = 0;
    CHECK(calloc((size_t)1 << 62, 16) == 0 && errno == ENOMEM);        /* overflow */
    errno = 0;
    CHECK(malloc(1UL << 31) == 0 && errno == ENOMEM);                   /* more than there is */

    unsigned long before = pages_free();
    unsigned char *big = malloc(1 << 20);           /* its own mapping */
    CHECK(big != 0 && pages_free() <= before - 256);
    if (big) {
        big[0] = 1; big[(1 << 20) - 1] = 2;
        CHECK(big[0] == 1 && big[(1 << 20) - 1] == 2 && big[4096] == 0);
        free(big);
    }
    CHECK(pages_free() == before);                  /* and the kernel has it back */

    /* many allocations of mixed sizes: no overlap, everything usable */
    void *p[200];
    int distinct = 1;
    for (int i = 0; i < 200; i++) {
        p[i] = malloc((size_t)(i * 37 % 900) + 1);
        distinct &= p[i] != 0;
        if (p[i]) memset(p[i], i, (size_t)(i * 37 % 900) + 1);
    }
    for (int i = 0; distinct && i < 200; i++)
        distinct = *(unsigned char *)p[i] == (unsigned char)i;
    CHECK(distinct);
    for (int i = 0; i < 200; i += 2) free(p[i]);    /* every other one, then the rest */
    for (int i = 1; i < 200; i += 2) free(p[i]);
    before = pages_free();
    void *again = malloc(60000);                    /* fits in the merged free space */
    CHECK(again != 0 && pages_free() == before);
    free(again);

    pthread_t t[3];                                 /* the heap from three threads at once */
    long bad = 0;
    for (long i = 0; i < 3; i++)
        pthread_create(&t[i], 0, heap_worker, (void *)(i + 1));
    for (int i = 0; i < 3; i++) {
        void *v = 0;
        pthread_join(t[i], &v);
        bad += (long)v;
    }
    CHECK(bad == 0);

    /* mmap directly */
    char *m = mmap(0, 10000, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, NOFD, 0);
    CHECK(m != MAP_FAILED && !((unsigned long)m & 4095) && m[0] == 0 && m[9999] == 0);
    m[9999] = 7;
    CHECK(munmap(m + 1, 4096) == -1 && errno == EINVAL);                /* not page aligned */
    CHECK(munmap((void *)0x400000, 4096) == -1);                        /* not mmap memory */
    CHECK(munmap(m, 10000) == 0);
    errno = 0;
    CHECK(mmap(0, 0, PROT_READ, MAP_ANON, NOFD, 0) == MAP_FAILED && errno == EINVAL);
    CHECK(mmap(0, 4096, PROT_READ, 0, 3, 0) == MAP_FAILED);             /* files: not yet */
}

/* ---- the wider C library and POSIX calls (user/lib/posix.c) --------------- */

static int cmp_int(const void *a, const void *b)
{
    return *(const int *)a - *(const int *)b;
}

/* ---- timers ---- */

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static struct timespec in_ms(int ms)            /* a time on CLOCK_REALTIME, that far ahead */
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += (long)ms * 1000000L;
    ts.tv_sec += ts.tv_nsec / 1000000000L;
    ts.tv_nsec %= 1000000000L;
    return ts;
}

static pthread_mutex_t tm_mutex;
static pthread_cond_t tm_cond;
static sem_t tm_sem;
static int tm_chid;

static void *mutex_holder(void *arg)            /* holds tm_mutex for a while */
{
    pthread_mutex_lock(&tm_mutex);
    sem_post(&tm_sem);
    usleep((unsigned)(long)arg * 1000);
    pthread_mutex_unlock(&tm_mutex);
    return 0;
}

static void *slow_server(void *arg)             /* answers after 60 ms: too late for the first send */
{
    char in[8];
    (void)arg;
    for (int i = 0; i < 2; i++) {
        int rcvid = MsgReceive(tm_chid, in, sizeof(in), 0);
        usleep(60000);
        long r = MsgReply(rcvid, 5, "late", 5);
        if (i == 0)
            CHECK(r == -ESRCH);                 /* that sender has given up */
    }
    return 0;
}

static void t_timers(void)
{
    struct sigevent ev;
    struct _pulse pulse;
    struct itimerspec its, left;
    struct _timer_info ti;
    struct _itimer it;
    timer_t id, id2;
    pthread_t t;
    uint64_t t0, ns;
    char out[8];
    int chid = ChannelCreate(0);
    int coid = ConnectAttach(0, 0, chid, 0, 0);

    /* once, after a relative time */
    SIGEV_PULSE_INIT(&ev, coid, 10, 33, 77);
    CHECK(timer_create(CLOCK_MONOTONIC, &ev, &id) == 0 && id > 0);
    memset(&its, 0, sizeof(its));
    its.it_value.tv_nsec = 30000000;
    t0 = mono_ms();
    CHECK(timer_settime(id, 0, &its, 0) == 0);
    CHECK(timer_gettime(id, &left) == 0 && left.it_value.tv_sec == 0 &&
          left.it_value.tv_nsec > 0 && left.it_value.tv_nsec <= 30000000);
    CHECK(MsgReceive(chid, &pulse, sizeof(pulse), 0) == 0 && pulse.code == 33 && pulse.value.sival_int == 77);
    CHECK(mono_ms() - t0 >= 29 && mono_ms() - t0 < 200);
    CHECK(TimerInfo(0, id, 0, &ti) == id && !(ti.flags & _NTO_TI_ACTIVE) && (ti.flags & _NTO_TI_EXPIRED) &&
          ti.notify == SIGEV_PULSE && ti.clockid == CLOCK_MONOTONIC && ti.event.sigev_code == 33);

    /* every 10 ms */
    its.it_value.tv_nsec = its.it_interval.tv_nsec = 10000000;
    t0 = mono_ms();
    CHECK(timer_settime(id, 0, &its, 0) == 0);
    for (int i = 0; i < 5; i++)
        MsgReceive(chid, &pulse, sizeof(pulse), 0);
    CHECK(mono_ms() - t0 >= 49 && mono_ms() - t0 < 200);
    CHECK(timer_getoverrun(id) == 0);
    usleep(45000);                              /* nobody receives: the pulses queue up, none is lost */
    CHECK(timer_getoverrun(id) == 0);
    /* stopping it gives what was left, and the interval */
    memset(&its, 0, sizeof(its));
    CHECK(timer_settime(id, 0, &its, &left) == 0 && left.it_interval.tv_nsec == 10000000 &&
          left.it_value.tv_nsec > 0 && left.it_value.tv_nsec <= 10000000);
    CHECK(timer_gettime(id, &left) == 0 && left.it_value.tv_nsec == 0);
    ns = 0;                                     /* drain: "do not wait at all" */
    int n = 0;
    while (TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, 0, &ns, 0) == 0 &&
           MsgReceive(chid, &pulse, sizeof(pulse), 0) == 0)
        n++;
    CHECK(n >= 3 && n <= 6);

    /* a full pulse queue: the expiries that could not be delivered are overruns */
    its.it_value.tv_nsec = its.it_interval.tv_nsec = 1000000;
    timer_settime(id, 0, &its, 0);
    usleep(60000);
    memset(&its, 0, sizeof(its));
    timer_settime(id, 0, 0, 0);                 /* (no new time: nothing changes) */
    CHECK(TimerInfo(0, id, 0, &ti) == id && (ti.flags & _NTO_TI_ACTIVE) && ti.overruns >= 10);
    timer_settime(id, 0, &its, 0);
    while (TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, 0, &ns, 0) == 0 &&
           MsgReceive(chid, &pulse, sizeof(pulse), 0) == 0)
        ;

    /* at an absolute time of day; it moves with the clock, which only a privileged program may set */
    CHECK(timer_create(CLOCK_REALTIME, &ev, &id2) == 0 && id2 != id);
    memset(&its, 0, sizeof(its));
    its.it_value = in_ms(40);
    t0 = mono_ms();
    CHECK(timer_settime(id2, TIMER_ABSTIME, &its, 0) == 0);
    CHECK(TimerInfo(0, id2, 0, &ti) == id2 && (ti.flags & _NTO_TI_TOD_BASED) && (ti.flags & _NTO_TI_ABSOLUTE) &&
          ti.itime.nsec == (uint64_t)its.it_value.tv_sec * 1000000000UL + (uint64_t)its.it_value.tv_nsec);
    CHECK(MsgReceive(chid, &pulse, sizeof(pulse), 0) == 0 && mono_ms() - t0 >= 39 && mono_ms() - t0 < 200);
    /* a time already past fires at once */
    its.it_value = in_ms(-500);
    t0 = mono_ms();
    CHECK(timer_settime(id2, TIMER_ABSTIME, &its, 0) == 0 &&
          MsgReceive(chid, &pulse, sizeof(pulse), 0) == 0 && mono_ms() - t0 < 20);

    /* what is refused */
    CHECK(timer_delete(id2) == 0 && timer_delete(id2) == -1 && errno == EINVAL);
    CHECK(timer_settime(id2, 0, &its, 0) == -1 && timer_gettime(id2, &left) == -1);
    CHECK(timer_create(77, &ev, &id2) == -1 && errno == EINVAL);
    CHECK(timer_create(CLOCK_MONOTONIC, 0, &id2) == -1 && errno == ENOSYS);
    CHECK(TimerCreate(CLOCK_MONOTONIC, KERNEL_ADDR) == -EFAULT);
    CHECK(TimerSettime(id, 0, KERNEL_ADDR, 0) == -EFAULT && TimerInfo(0, id, 0, KERNEL_ADDR) == -EFAULT);
    ev.sigev_coid = 9999;
    CHECK(TimerCreate(CLOCK_MONOTONIC, &ev) == -ESRCH);
    SIGEV_NONE_INIT(&ev);                       /* a timer that is only read */
    it.nsec = 20000000; it.interval_nsec = 0;
    CHECK((id2 = TimerCreate(CLOCK_MONOTONIC, &ev)) > 0 && TimerSettime(id2, 0, &it, 0) == 0);
    usleep(30000);
    CHECK(TimerInfo(0, id2, 0, &ti) == id2 && (ti.flags & _NTO_TI_EXPIRED) && TimerDestroy(id2) == 0);
    CHECK(timer_delete(id) == 0);

    /* the alarm: set, read back, cancelled (letting it expire would end utest) */
    CHECK(alarm(100) == 0 && alarm(0) == 100);

    /* TimerTimeout: MsgReceive with nothing coming */
    ns = 30000000;
    t0 = mono_ms();
    CHECK(TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, 0, &ns, 0) == 0);
    CHECK(MsgReceive(chid, &pulse, sizeof(pulse), 0) == -ETIMEDOUT && mono_ms() - t0 >= 29 && mono_ms() - t0 < 200);
    /* it holds for one kernel call only: this one does not block, the next sleeps its full time */
    ns = 5000000;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_NANOSLEEP, 0, &ns, 0);
    sched_yield();
    t0 = mono_ms();
    usleep(30000);
    CHECK(mono_ms() - t0 >= 29);
    /* a sleep cut short; and a state that was not asked for is not timed out */
    t0 = mono_ms();                             /* (before: reading the clock is a kernel call too) */
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_NANOSLEEP, 0, &ns, 0);
    usleep(100000);
    CHECK(mono_ms() - t0 < 60);
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, 0, &ns, 0);
    t0 = mono_ms();
    usleep(30000);
    CHECK(mono_ms() - t0 >= 29);
    /* the event may only be "unblock"; unknown states and clocks are refused */
    SIGEV_UNBLOCK_INIT(&ev);
    CHECK(TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, &ev, &ns, 0) == 0 &&
          MsgReceive(chid, &pulse, sizeof(pulse), 0) == -ETIMEDOUT);
    SIGEV_PULSE_INIT(&ev, coid, 10, 1, 1);
    CHECK(TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, &ev, &ns, 0) == -EINVAL);
    CHECK(TimerTimeout(CLOCK_MONOTONIC, 1, 0, &ns, 0) == -EINVAL && TimerTimeout(9, 0, 0, &ns, 0) == -EINVAL);
    CHECK(TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, 0, KERNEL_ADDR, 0) == -EFAULT);

    /* MsgSend to a server that answers too late; its late reply must not answer the next send */
    tm_chid = ChannelCreate(0);
    int scoid = ConnectAttach(0, 0, tm_chid, 0, 0);
    pthread_create(&t, 0, slow_server, 0);
    ns = 20000000;
    t0 = mono_ms();
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, 0, &ns, 0);
    CHECK(MsgSend(scoid, "a", 2, out, sizeof(out)) == -ETIMEDOUT && mono_ms() - t0 < 50);
    strcpy(out, "");
    CHECK(MsgSend(scoid, "b", 2, out, sizeof(out)) == 5 && !strcmp(out, "late") && mono_ms() - t0 >= 110);
    pthread_join(t, 0);
    /* nobody receives at all: the send times out in the send queue */
    ns = 10000000;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, 0, &ns, 0);
    CHECK(MsgSend(scoid, "c", 2, out, sizeof(out)) == -ETIMEDOUT);

    /* joining a thread that takes longer */
    sem_init(&tm_sem, 0, 0);
    pthread_create(&t, 0, mutex_holder, (void *)60);
    sem_wait(&tm_sem);
    ns = 10000000;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_JOIN, 0, &ns, 0);
    CHECK(ThreadJoin(t, 0) == -ETIMEDOUT);

    /* a mutex someone else holds for 60 ms: not in 10, but in time for 500 */
    struct timespec abs = in_ms(10);
    CHECK(pthread_mutex_timedlock(&tm_mutex, &abs) == ETIMEDOUT);
    abs = in_ms(500);
    t0 = mono_ms();
    CHECK(pthread_mutex_timedlock(&tm_mutex, &abs) == 0 && mono_ms() - t0 < 200);
    CHECK(pthread_join(t, 0) == 0);
    /* a condition nobody signals: back after the time, holding the mutex */
    abs = in_ms(20);
    t0 = mono_ms();
    CHECK(pthread_cond_timedwait(&tm_cond, &tm_mutex, &abs) == ETIMEDOUT && mono_ms() - t0 >= 19);
    CHECK((tm_mutex.__owner & ~_NTO_SYNC_WAITING) == (unsigned)pthread_self());
    CHECK(pthread_mutex_unlock(&tm_mutex) == 0 && pthread_mutex_trylock(&tm_mutex) == 0);
    pthread_mutex_unlock(&tm_mutex);
    /* a condition that times out while another thread holds the mutex: it still returns holding it */
    pthread_mutex_lock(&tm_mutex);
    abs = in_ms(10);
    pthread_create(&t, 0, mutex_holder, (void *)40);    /* takes the mutex as soon as the wait lets go of it */
    t0 = mono_ms();
    CHECK(pthread_cond_timedwait(&tm_cond, &tm_mutex, &abs) == ETIMEDOUT && mono_ms() - t0 >= 39);
    CHECK((tm_mutex.__owner & ~_NTO_SYNC_WAITING) == (unsigned)pthread_self());
    pthread_mutex_unlock(&tm_mutex);
    pthread_join(t, 0);
    sem_wait(&tm_sem);
    /* a semaphore: empty, then with something in it */
    abs = in_ms(10);
    CHECK(sem_timedwait(&tm_sem, &abs) == ETIMEDOUT);
    sem_post(&tm_sem);
    abs = in_ms(10);
    CHECK(sem_timedwait(&tm_sem, &abs) == 0);
    usleep(20000);                              /* nothing of all that is left running */
    CHECK(mono_ms() > 0);
}

/* ---- glob, termios, select on something that is not a socket ---- */

static void t_devices(void)
{
    glob_t g;
    CHECK(glob("/proc/boot/sh*", 0, 0, &g) == 0 && g.gl_pathc >= 1 && !strcmp(g.gl_pathv[0], "/proc/boot/sh") &&
          g.gl_pathv[g.gl_pathc] == 0);
    globfree(&g);
    CHECK(glob("/proc/boot/?tes?", 0, 0, &g) == 0 && g.gl_pathc == 1 && !strcmp(g.gl_pathv[0], "/proc/boot/utest"));
    globfree(&g);
    CHECK(glob("/proc/boot/*", 0, 0, &g) == 0 && g.gl_pathc > 10);
    int sorted = 1;
    for (size_t i = 1; i < g.gl_pathc; i++)
        sorted &= strcmp(g.gl_pathv[i - 1], g.gl_pathv[i]) < 0;
    CHECK(sorted);
    globfree(&g);
    CHECK(glob("/proc/boot/no-such-*", 0, 0, &g) == GLOB_NOMATCH && g.gl_pathc == 0);
    CHECK(glob("/no-such-dir-at-all-here/x*", 0, 0, &g) != 0);

    struct termios t;
    memset(&t, 0xff, sizeof(t));
    cfmakeraw(&t);
    cfsetispeed(&t, B9600);
    cfsetospeed(&t, B115200);
    CHECK(!(t.c_lflag & (ICANON | ECHO)) && (t.c_cflag & CSIZE) == CS8 && t.c_cc[VMIN] == 1 &&
          cfgetispeed(&t) == 9600 && cfgetospeed(&t) == 115200);
    int fd = open("/proc/boot/sh", O_RDONLY | O_NOCTTY);
    CHECK(fd >= 0 && tcgetattr(fd, &t) == -1 && errno != 0);    /* a file has no terminal settings */
    fd_set r;                                                   /* and cannot be waited for */
    FD_ZERO(&r);
    FD_SET(fd, &r);
    struct timeval tv = { 0, 1000 };
    CHECK(select(fd + 1, &r, 0, 0, &tv) == -1);
    close(fd);
}

static void t_posix(void)
{
    char buf[64], *save, *end;
    int v[8] = { 5, 3, 9, 1, 7, 2, 8, 4 }, key = 7;
    struct stat st;
    struct timespec t0, t1, nap = { 0, 5000000 };

    /* strings and characters */
    CHECK(!strcmp(strcpy(buf, "abc"), "abc") && !strcmp(strcat(buf, "def"), "abcdef"));
    CHECK(strncpy(buf, "xy", 5) == buf && buf[2] == 0 && buf[4] == 0 && buf[5] == 'f');
    CHECK(strrchr("a/b/c", '/')[1] == 'c' && !strrchr("abc", 'x') && strnlen("hello", 3) == 3);
    strcpy(buf, "hello");
    CHECK(memchr(buf, 'l', 5) == buf + 2 && !memchr(buf, 'z', 5));
    CHECK(strspn("aabbc", "ab") == 4 && strcspn("hello world", " ") == 5 && *strpbrk("key=val", "=:") == '=');
    strcpy(buf, "one two  three");
    CHECK(!strcmp(strtok_r(buf, " ", &save), "one") && !strcmp(strtok_r(0, " ", &save), "two") &&
          !strcmp(strtok_r(0, " ", &save), "three") && !strtok_r(0, " ", &save));
    char *copy = strdup("duplicate");
    CHECK(copy && !strcmp(copy, "duplicate"));
    free(copy);
    CHECK(!strcasecmp("Hello", "hELLO") && strncasecmp("abcX", "ABCy", 3) == 0 && strcasecmp("a", "b") < 0);
    CHECK(isdigit('7') && !isdigit('a') && isalpha('q') && isspace('\n') && isxdigit('F') && !isxdigit('g'));
    CHECK(toupper('a') == 'A' && tolower('Z') == 'z' && toupper('1') == '1' && ispunct('!') && !isprint(7));
    CHECK(!strcmp(strerror(ENOENT), "No such file or directory") && !strcmp(strerror(9999), "Error 9999"));

    /* numbers, sorting */
    CHECK(strtoul("ff", &end, 16) == 255 && !*end && strtoul("0x10", 0, 0) == 16 && strtoll("-42", 0, 10) == -42);
    CHECK(strtoull("18446744073709551615", 0, 10) == 0xffffffffffffffffULL && atol("123456789012") == 123456789012L);
    CHECK(abs(-5) == 5 && labs(-5000000000L) == 5000000000L && !getenv("HOME"));
    qsort(v, 8, sizeof(v[0]), cmp_int);
    CHECK(v[0] == 1 && v[3] == 4 && v[7] == 9);
    int *hit = bsearch(&key, v, 8, sizeof(v[0]), cmp_int);
    key = 6;
    CHECK(hit && *hit == 7 && !bsearch(&key, v, 8, sizeof(v[0]), cmp_int));
    srand(42);
    int r1 = rand(), r2 = rand();
    srand(42);
    CHECK(r1 >= 0 && r1 != r2 && rand() == r1);
    CHECK(sprintf(buf, "%d-%s", 7, "x") == 3 && !strcmp(buf, "7-x"));

    /* files: position, status, streams (the read-only image filesystem) */
    int fd = open("/etc/motd", O_RDONLY);
    CHECK(fd > 2 && !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > 20);
    CHECK(lseek(fd, 0, SEEK_END) == st.st_size && lseek(fd, 8, SEEK_SET) == 8 && lseek(fd, 2, SEEK_CUR) == 10);
    CHECK(read(fd, buf, 3) == 3 && lseek(fd, 0, SEEK_CUR) == 13 && lseek(fd, -1, SEEK_SET) == -1 && errno == EINVAL);
    close(fd);
    CHECK(!stat("/etc", &st) && S_ISDIR(st.st_mode) && stat("/nothing", &st) == -1 && errno == ENOENT);
    CHECK(!access("/etc/motd", R_OK) && access("/etc/nothing", F_OK) == -1);
    CHECK(lseek(1, 0, SEEK_CUR) == -1 && errno == ESPIPE && isatty(1) && !fstat(1, &st) && S_ISCHR(st.st_mode));
    FILE *f = fopen("/etc/motd", "r");
    CHECK(f && fgets(buf, sizeof(buf), f) && !strncmp(buf, "Welcome to NSK", 14) && buf[strlen(buf) - 1] == '\n');
    long after_line = f ? ftell(f) : -1;
    CHECK(after_line == (long)strlen(buf) && fgetc(f) == 'T' && ungetc('T', f) == 'T' && fgetc(f) == 'T');
    CHECK(!fseek(f, 0, SEEK_SET) && fread(buf, 1, 7, f) == 7 && !memcmp(buf, "Welcome", 7) && ftell(f) == 7);
    CHECK(!fseek(f, 0, SEEK_END) && fgetc(f) == EOF && feof(f) && !ferror(f));
    CHECK(!fclose(f) && !fopen("/etc/nothing", "r") && errno == ENOENT && !fopen("/etc/motd", "w") && errno == EROFS);
    CHECK(fprintf(stdout, "  utest: fprintf to stdout, %s\n", "ok") > 20 && fputs("", stderr) == 0 && fileno(stdin) == 0);

    /* time */
    clock_gettime(CLOCK_MONOTONIC, &t0);
    CHECK(!nanosleep(&nap, 0));
    clock_gettime(CLOCK_MONOTONIC, &t1);
    long ms = (long)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000);
    CHECK(ms >= 4 && ms < 200 && time(0) >= t0.tv_sec && clock() > 0 && !sched_yield());
    nap.tv_nsec = 2000000000L;
    CHECK(nanosleep(&nap, 0) == -1 && errno == EINVAL);

    /* calendar time: known dates both ways, leap years, fields out of range, text */
    {
        struct tm tm, *g;
        char text[64];
        time_t t = 1798761599;                              /* 2026-12-31 23:59:59, a Thursday */
        g = gmtime_r(&t, &tm);
        CHECK(g == &tm && tm.tm_year == 126 && tm.tm_mon == 11 && tm.tm_mday == 31 && tm.tm_hour == 23 &&
              tm.tm_min == 59 && tm.tm_sec == 59 && tm.tm_wday == 4 && tm.tm_yday == 364 && timegm(&tm) == t);
        t = 951782400;                                      /* 2000-02-29: a leap day in a century year */
        gmtime_r(&t, &tm);
        CHECK(tm.tm_year == 100 && tm.tm_mon == 1 && tm.tm_mday == 29 && tm.tm_wday == 2 && tm.tm_yday == 59);
        t = 0;
        CHECK(gmtime(&t)->tm_year == 70 && gmtime(&t)->tm_wday == 4 && !strcmp(ctime(&t), "Thu Jan  1 00:00:00 1970\n"));
        t = -1;                                             /* before 1970 */
        gmtime_r(&t, &tm);
        CHECK(tm.tm_year == 69 && tm.tm_mon == 11 && tm.tm_mday == 31 && tm.tm_hour == 23 && tm.tm_sec == 59 && tm.tm_wday == 3);
        t = 4107542400;                                     /* 2100-03-01: 2100 is no leap year */
        gmtime_r(&t, &tm);
        CHECK(tm.tm_year == 200 && tm.tm_mon == 2 && tm.tm_mday == 1 && tm.tm_yday == 59);
        memset(&tm, 0, sizeof(tm));                         /* month 14 of 2025, day 0, 25 hours: carried */
        tm.tm_year = 125; tm.tm_mon = 13; tm.tm_mday = 0; tm.tm_hour = 25;
        t = mktime(&tm);
        CHECK(t == 1769907600 && tm.tm_year == 126 && tm.tm_mon == 1 && tm.tm_mday == 1 && tm.tm_hour == 1 && tm.tm_wday == 0);  /* 2026-02-01 01:00, a Sunday */
        for (t = -86400L * 800; t < 86400L * 366 * 140; t += 86400L * 13 + 3601) {     /* there and back, 1967 to 2110 */
            struct tm r;
            gmtime_r(&t, &r);
            if (timegm(&r) != t || r.tm_mday < 1 || r.tm_mday > 31 || r.tm_mon < 0 || r.tm_mon > 11)
                break;
        }
        CHECK(t >= 86400L * 366 * 140);
        t = 1798761599;
        gmtime_r(&t, &tm);
        CHECK(strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S %Z %a %b %j %y %e%%", &tm) == 42 &&
              !strcmp(text, "2026-12-31 23:59:59 UTC Thu Dec 365 26 31%"));
        CHECK(strftime(text, sizeof(text), "%F %T %s %u %I%p", &tm) == 37 && !strcmp(text, "2026-12-31 23:59:59 1798761599 4 11PM"));
        CHECK(strftime(text, 8, "%Y-%m-%d", &tm) == 0 && strftime(text, 11, "%Y-%m-%d", &tm) == 10);
        /* the clocks: real time does not run backwards against the other, and a process without I/O privilege cannot set it */
        struct timespec r0, r1, m0, m1;
        clock_gettime(CLOCK_REALTIME, &r0);
        clock_gettime(CLOCK_MONOTONIC, &m0);
        usleep(2000);
        clock_gettime(CLOCK_REALTIME, &r1);
        clock_gettime(CLOCK_MONOTONIC, &m1);
        long dr = (long)((r1.tv_sec - r0.tv_sec) * 1000000 + (r1.tv_nsec - r0.tv_nsec) / 1000);
        long dm = (long)((m1.tv_sec - m0.tv_sec) * 1000000 + (m1.tv_nsec - m0.tv_nsec) / 1000);
        /* (not "at least 2 ms": under QEMU a sleep can measure shorter, as nettest's own check shows) */
        CHECK(dr > 0 && dr < 500000 && dm > 0 && dr - dm < 20000 && dm - dr < 20000 && time(0) - r1.tv_sec <= 1);
        r1.tv_nsec = 1000000000L;
        CHECK(clock_settime(CLOCK_REALTIME, &r1) == -1 && errno == EINVAL &&
              clock_settime(CLOCK_MONOTONIC, &r0) == -1 && errno == EINVAL);
    }

    pthread_mutex_t m;
    CHECK(!pthread_mutex_init(&m, 0) && !pthread_mutex_lock(&m) && !pthread_mutex_unlock(&m) &&
          !pthread_mutex_destroy(&m) && pthread_equal(pthread_self(), pthread_self()));
}

int main(void)
{
    int note = (int)__nsk_arg[1];
    MsgSendPulse(note, 10, 1, 0);
    t_printf();
    t_sscanf();
    t_libc();
    t_files();
    t_bad_pointers();
    t_thread_attrs();
    t_messages();
    t_sync();
    t_malloc();
    t_posix();
    t_timers();
    t_devices();
    printf("utest: %d checks passed, %d failed\n", passed, failed);
    MsgSendPulse(note, 10, failed ? 3 : 2, passed);
    return failed;
}
