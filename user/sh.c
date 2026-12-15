/*
 * sh: the NSK shell, a process at EL0. It talks to whatever terminal it
 * was started on (the serial port, or a telnet connection) through
 * descriptors 0 and 1, reads files through the image filesystem server,
 * and asks the kernel about threads with nsk_info(). Programs it starts
 * inherit its terminal.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <fbdraw.h>
#include <nsk.h>
#include <dirent.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/stat.h>
#include "nskinfo.h"
#include "sockmsg.h"
#include "usbdi.h"
#include <hw/i2c.h>
#include <rpi_i2c.h>
#include <hw/io-spi.h>
#include <wpa_ctrl.h>
#include <time.h>

static void cat(const char *path)
{
    char buf[256];
    long n;
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        printf("cat: %s: %s\n", path, errno == ENOENT ? "not found" : "cannot open");
        return;
    }
    while ((n = read(fd, buf, sizeof(buf))) > 0)
        write(1, buf, (size_t)n);
    if (n < 0)
        printf("cat: %s: not a file\n", path);
    close(fd);
}

static void ls(const char *path)
{
    if (!*path)
        path = "/";
    DIR *d = opendir(path);
    struct dirent *e;
    int n = 0;
    if (!d) {
        printf("ls: %s: not found\n", path);
        return;
    }
    while ((e = readdir(d)) != 0) {
        n++;
        if (S_ISDIR(e->d_mode))
            printf("  d%03o %8s  %s/\n", e->d_mode & 0777, "-", e->d_name);
        else if (S_ISCHR(e->d_mode))
            printf("  c%03o %8s  %s\n", e->d_mode & 0777, "-", e->d_name);
        else if (S_ISLNK(e->d_mode))
            printf("  l%03o %8s  %s@\n", e->d_mode & 0777, "-", e->d_name);
        else
            printf("  -%03o %8u  %s\n", e->d_mode & 0777, e->d_size, e->d_name);
    }
    if (!n && errno == EINVAL)
        printf("ls: %s is a file\n", path);
    closedir(d);
}

static void ps(void)
{
    struct nsk_sys_info sys;
    struct nsk_thread_info t;
    struct nsk_name_info nm;
    nsk_info(NSK_INFO_SYS, 0, &sys);
    printf("  tid pid name             prio pol  state      stack fp  cpu(ms)\n");
    for (int i = 0; i < sys.max_threads; i++) {
        if (nsk_info(NSK_INFO_THREAD, i, &t))
            continue;
        char pid[8] = "  -";
        if (t.pid)
            snprintf(pid, sizeof(pid), "%3d", t.pid);
        printf("  %3d %s %-16s %3d%c %-4s %-9s %5uK %-2s %8lu\n", t.tid, pid, t.name, t.prio,
               t.prio != t.base_prio ? '*' : ' ', t.policy == SCHED_FIFO ? "FIFO" : "RR",
               nsk_state_name(t.state), t.stack_kb, t.has_fp ? "fp" : "-", t.cpu_ms);
    }
    for (int i = 0; i < sys.max_names; i++) {
        if (nsk_info(NSK_INFO_NAME, i, &nm))
            continue;
        if (nm.pid)
            printf("  name %-12s channel %d, pid %d\n", nm.path, nm.chid, nm.pid);
        else
            printf("  name %-12s channel %d, a kernel thread\n", nm.path, nm.chid);
    }
    printf("  switches: %lu thread, %lu with FP save/restore; heap %lu of %lu KiB free; "
           "%lu pages free\n", sys.thread_switches, sys.fp_switches, sys.heap_free_kb,
           sys.heap_kb, sys.pages_free);
}

/* ---- top: a live view of the threads, in the manner of htop ------------------
 * Redrawn every second with ANSI escapes until Enter is pressed. The CPU
 * figures are what each thread used since the last redraw; a CPU's bar is
 * what that CPU's idle thread did not use. It is part of the shell rather than a
 * program of its own because the terminal gives its input to one reader at
 * a time, and that is the shell. */

static volatile int top_quit;

static void *top_wait(void *arg)
{
    char line[16];
    (void)arg;
    read(0, line, sizeof(line));                /* any line: Enter is enough */
    top_quit = 1;
    return 0;
}

static void bar(const char *label, unsigned long used, unsigned long total, const char *text)
{
    char cells[41];
    unsigned long n = total ? used * 40 / total : 0;
    for (unsigned long i = 0; i < 40; i++)
        cells[i] = i < n ? '|' : ' ';
    cells[40] = 0;
    /* green up to half, yellow to 80 %, red above */
    printf("  %s [\033[%dm%s\033[0m] %s\033[K\n", label,
           used * 10 >= total * 8 ? 31 : used * 2 >= total ? 33 : 32, cells, text);
}

static void top(void)
{
    static struct nsk_thread_info now[128];
    static uint64_t before[128];                 /* cpu_ms at the last redraw, by thread slot */
    static int before_tid[128];
    struct nsk_sys_info sys;
    pthread_attr_t attr = { 0 };
    pthread_t waiter;
    char text[64];
    uint64_t t_last = 0, sw_last = 0;

    nsk_info(NSK_INFO_SYS, 0, &sys);
    int slots = sys.max_threads < 128 ? sys.max_threads : 128;
    memset(before_tid, 0, sizeof(before_tid));
    top_quit = 0;
    attr.__flags = PTHREAD_CREATE_DETACHED;
    if (pthread_create(&waiter, &attr, top_wait, 0))
        return;
    printf("\033[2J\033[?25l");                 /* clear, hide the cursor */

    for (int round = 0; !top_quit; round++) {
        uint64_t t = ClockTime() / 1000000;     /* ms */
        unsigned long span = round ? (unsigned long)(t - t_last) : 0;
        unsigned long pct[128], order[128], idle[8] = { 0 };     /* idle: per CPU, by its idle thread */
        int n = 0;

        nsk_info(NSK_INFO_SYS, 0, &sys);
        for (int i = 0; i < slots; i++) {
            if (nsk_info(NSK_INFO_THREAD, i, &now[n]))
                continue;
            uint64_t used = before_tid[i] == now[n].tid ? now[n].cpu_ms - before[i] : 0;
            before[i] = now[n].cpu_ms;
            before_tid[i] = now[n].tid;
            pct[n] = span ? (unsigned long)(used * 1000 / span) : 0;    /* tenths of a per cent */
            if (pct[n] > 1000)
                pct[n] = 1000;
            if (!strcmp(now[n].name, "idle") && !now[n].pid && now[n].cpu < 8)
                idle[now[n].cpu] = pct[n];              /* each CPU has its own, pinned to it */
            order[n] = (unsigned long)n;
            n++;
        }
        for (int i = 1; i < n; i++)             /* busiest first; equal ones stay in slot order */
            for (int j = i; j > 0 && pct[order[j]] > pct[order[j - 1]]; j--) {
                unsigned long tmp = order[j];
                order[j] = order[j - 1];
                order[j - 1] = tmp;
            }

        unsigned long used_pg = (unsigned long)(sys.pages_total - sys.pages_free);
        unsigned long heap_used = (unsigned long)(sys.heap_kb - sys.heap_free_kb);
        printf("\033[H  \033[1mNSK top\033[0m   up %lu:%02lu:%02lu   %d threads   %lu switches/s\033[K\n\033[K\n",
               (unsigned long)(t / 3600000), (unsigned long)(t / 60000 % 60), (unsigned long)(t / 1000 % 60),
               n, span ? (unsigned long)((sys.thread_switches - sw_last) * 1000 / span) : 0);
        for (int c = 0; c < 8; c++) {           /* a bar per CPU: what its idle thread did not use */
            char label[8];
            if (!(sys.online_cpus & (1u << c)))
                continue;
            unsigned long busy = span ? 1000 - idle[c] : 0;
            snprintf(label, sizeof(label), "CPU%d", c);
            snprintf(text, sizeof(text), "%lu.%lu%%", busy / 10, busy % 10);
            bar(label, busy, 1000, text);
        }
        snprintf(text, sizeof(text), "%lu of %lu MiB for processes", used_pg / 256,
                 (unsigned long)sys.pages_total / 256);
        bar("Mem ", used_pg, (unsigned long)sys.pages_total, text);
        snprintf(text, sizeof(text), "%lu of %lu KiB kernel heap", heap_used, (unsigned long)sys.heap_kb);
        bar("Heap", heap_used, (unsigned long)sys.heap_kb, text);
        printf("\033[K\n\033[7m  PID  TID  PRI POL  STATE     ON  CPU%%    TIME   STACK  NAME            \033[0m\033[K\n");
        for (int k = 0, shown = 0; k < n && shown < 16; k++) {
            struct nsk_thread_info *th = &now[order[k]];
            if (!strcmp(th->name, "idle") && !th->pid)
                continue;                           /* the idle threads are the bars above */
            shown++;
            char pid[8] = "  -";
            if (th->pid)
                snprintf(pid, sizeof(pid), "%3d", th->pid);
            /* ON: the CPU it runs on or last ran on; '=' if it is pinned to one CPU */
            int pinned = th->runmask && !(th->runmask & (th->runmask - 1)) &&
                         th->runmask != sys.online_cpus;
            printf("  %s %4d  %3d%c %-4s %-9s %d%c %s%3lu.%lu\033[0m %4lu:%02lu %5uK  %s\033[K\n", pid, th->tid,
                   th->prio, th->prio != th->base_prio ? '*' : ' ', th->policy == SCHED_FIFO ? "FIFO" : "RR",
                   nsk_state_name(th->state), th->cpu, pinned ? '=' : ' ', pct[order[k]] >= 500 ? "\033[31m" : pct[order[k]] >= 50 ? "\033[33m" : "",
                   pct[order[k]] / 10, pct[order[k]] % 10, (unsigned long)(th->cpu_ms / 60000),
                   (unsigned long)(th->cpu_ms / 1000 % 60), th->stack_kb, th->name);
        }
        printf("\033[K\n  Enter: quit   (* = inherited priority; ON = CPU, with = if pinned to it)\033[K\n\033[J");

        t_last = t;
        sw_last = sys.thread_switches;
        for (int i = 0; i < 10 && !top_quit; i++)
            usleep(100000);
    }
    printf("\033[?25h\n");                      /* the cursor back */
}

static void *spinner(void *arg)
{
    uint64_t end = ClockTime() + (uint64_t)(long)arg * 1000000ULL;
    while (ClockTime() < end)
        ;
    return 0;
}

/* ---- files on a writable filesystem (the SD card, /sd) ---------------------- */

static uint32_t crc32_add(uint32_t crc, const void *data, size_t n)    /* as zlib and cksum -o 3 */
{
    const uint8_t *p = data;
    crc = ~crc;
    while (n--) {
        crc ^= *p++;
        for (int i = 0; i < 8; i++)
            crc = crc >> 1 ^ (crc & 1 ? 0xedb88320u : 0);
    }
    return ~crc;
}

/* Copy everything from descriptor `in` to a new file. Prints the result
 * with `what` in front; returns 0 if all of it was written. */
static int copy_to_file(const char *what, int in, const char *path)
{
    static char buf[4096];
    uint32_t crc = 0;
    unsigned long total = 0;
    long n = 0;
    uint64_t t0 = ClockTime();
    int out = open(path, O_WRONLY | O_CREAT | O_TRUNC);
    if (out < 0) {
        printf("%s: cannot create %s (error %d)\n", what, path, errno);
        return -1;
    }
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        if (write(out, buf, (size_t)n) != n) {
            printf("%s: write to %s failed after %lu bytes (error %d)\n", what, path, total, errno);
            n = -1;
            break;
        }
        crc = crc32_add(crc, buf, (size_t)n);
        total += (unsigned long)n;
    }
    int bad = close(out) < 0 || n < 0;
    uint64_t ms = (ClockTime() - t0) / 1000000;
    if (!bad)
        printf("%s: %lu bytes, crc32 %08x, %lu ms, to %s\n", what, total, crc, ms, path);
    return bad ? -1 : 0;
}

/* sum <file>: size and CRC-32, to compare with the sender's. */
static void sum(const char *path)
{
    static char buf[4096];
    uint32_t crc = 0;
    unsigned long total = 0;
    long n;
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        printf("sum: %s: not found\n", path);
        return;
    }
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        crc = crc32_add(crc, buf, (size_t)n);
        total += (unsigned long)n;
    }
    close(fd);
    printf("sum: %lu bytes, crc32 %08x, %s\n", total, crc, path);
}

/* recv <port> <file>: take one TCP connection and store what it sends.
 * From the other machine: nc <this address> <port> < file */
static void recv_file(char *arg)
{
    char *path;
    long port = strtol(arg, &path, 10);
    struct sockaddr_in any = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    while (*path == ' ') path++;
    if (port < 1 || port > 65535 || !*path) {
        printf("usage: recv <port> <file>\n");
        return;
    }
    int l = socket(AF_INET, SOCK_STREAM, 0);
    if (l < 0 || bind(l, (struct sockaddr *)&any, sizeof(any)) < 0 || listen(l, 1) < 0) {
        printf("recv: cannot listen on port %ld (error %d)\n", port, errno);
        if (l >= 0)
            close(l);
        return;
    }
    printf("recv: listening on port %ld\n", port);
    int c = accept(l, 0, 0);
    close(l);
    if (c < 0) {
        printf("recv: accept failed (error %d)\n", errno);
        return;
    }
    copy_to_file("recv", c, path);
    close(c);
}

/* sendfile <port> <file>: the other way round. On the other machine:
 * nc <this address> <port> > file */
static void send_file(char *arg)
{
    static char buf[1024];
    char *path;
    long port = strtol(arg, &path, 10), n;
    unsigned long total = 0;
    struct sockaddr_in any = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    while (*path == ' ') path++;
    int fd = *path ? open(path, O_RDONLY) : -1;
    if (port < 1 || port > 65535 || fd < 0) {
        printf(*path ? "sendfile: %s: not found\n" : "usage: sendfile <port> <file>\n", path);
        return;
    }
    int l = socket(AF_INET, SOCK_STREAM, 0);
    if (l < 0 || bind(l, (struct sockaddr *)&any, sizeof(any)) < 0 || listen(l, 1) < 0) {
        printf("sendfile: cannot listen on port %ld (error %d)\n", port, errno);
    } else {
        printf("sendfile: listening on port %ld\n", port);
        int c = accept(l, 0, 0);
        while (c >= 0 && (n = read(fd, buf, sizeof(buf))) > 0 && send(c, buf, (size_t)n, 0) == n)
            total += (unsigned long)n;
        if (c >= 0)
            close(c);
        printf("sendfile: %lu bytes of %s sent\n", total, path);
    }
    if (l >= 0)
        close(l);
    close(fd);
}

/* ---- nc and relay ---------------------------------------------------------- */

/* "a.b.c.d:port" or "L:port" as the relay program takes it: see user/relay.c. */
static long endpoint(const char *text)
{
    char host[32];
    const char *colon = strchr(text, ':');
    size_t n = colon ? (size_t)(colon - text) : 0;
    long port = colon ? strtol(colon + 1, 0, 10) : 0;
    if (!colon || n >= sizeof(host) || port < 1 || port > 65535)
        return 0;
    memcpy(host, text, n);
    host[n] = 0;
    if (!strcmp(host, "L") || !strcmp(host, "l"))
        return (1L << 48) | port;
    in_addr_t ip = inet_addr(host);
    if (ip == (in_addr_t)-1 || !ip)
        return 0;
    return ((long)ntohl(ip) << 16) | port;
}

static volatile int nc_done;

static void *nc_reader(void *arg)
{
    char buf[512];
    int s = (int)(long)arg;
    long n;
    while ((n = recv(s, buf, sizeof(buf), 0)) > 0)
        write(1, buf, (size_t)n);
    if (!nc_done)
        printf("nc: the other side closed the connection (Enter to return)\n");
    nc_done = 1;
    return 0;
}

/* nc <address> <port>, or nc -l <port>: a TCP connection on the terminal.
 * What is typed goes out line by line; what arrives is shown. An empty
 * line on its own does not end it: close with the line "." or from the
 * other side. */
static void nc(char *arg)
{
    struct sockaddr_in a = { sizeof(a), AF_INET, 0, { INADDR_ANY }, { 0 } };
    pthread_attr_t attr = { 0 };
    pthread_t t;
    char line[256], *rest = strchr(arg, ' ');
    int listening = !strncmp(arg, "-l", 2), s, c;
    long port = rest ? strtol(rest + 1, 0, 10) : 0, n;

    if (!rest || port < 1 || port > 65535) {
        printf("usage: nc <address> <port>   or   nc -l <port>\n");
        return;
    }
    *rest = 0;
    a.sin_port = htons((uint16_t)port);
    s = socket(AF_INET, SOCK_STREAM, 0);
    if (listening) {
        if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(s, 1) < 0) {
            printf("nc: cannot listen on port %ld (error %d)\n", port, errno);
            if (s >= 0)
                close(s);
            return;
        }
        printf("nc: listening on port %ld\n", port);
        c = accept(s, 0, 0);
        close(s);
        s = c;
    } else {
        a.sin_addr.s_addr = inet_addr(arg);
        if (s < 0 || connect(s, (struct sockaddr *)&a, sizeof(a)) < 0) {
            printf("nc: cannot connect to %s port %ld (error %d)\n", arg, port, errno);
            if (s >= 0)
                close(s);
            return;
        }
    }
    if (s < 0)
        return;
    printf("nc: connected; a line with only \".\" closes\n");
    nc_done = 0;
    attr.__flags = PTHREAD_CREATE_DETACHED;
    pthread_create(&t, &attr, nc_reader, (void *)(long)s);
    while (!nc_done && (n = read(0, line, sizeof(line))) > 0) {
        if (nc_done || (n <= 3 && line[0] == '.' && (line[1] == '\n' || line[1] == '\r')))
            break;
        if (send(s, line, (size_t)n, 0) < 0)
            break;
    }
    nc_done = 1;
    close(s);                                       /* also ends the reader's recv() */
    usleep(50000);
}

static void cp(char *arg)
{
    char *to = strchr(arg, ' ');
    if (!to) {
        printf("usage: cp <from> <to>\n");
        return;
    }
    *to++ = 0;
    while (*to == ' ') to++;
    int in = open(arg, O_RDONLY);
    if (in < 0) {
        printf("cp: %s: not found\n", arg);
        return;
    }
    copy_to_file("cp", in, to);
    close(in);
}

static void mv(char *arg)
{
    char *to = strchr(arg, ' ');
    if (!to) {
        printf("usage: mv <from> <to>\n");
        return;
    }
    *to++ = 0;
    while (*to == ' ') to++;
    if (rename(arg, to) < 0)
        printf("mv: %s to %s failed (error %d)\n", arg, to, errno);
}

/* dmesg [file]: the system log (everything that went to the console since
 * boot, kernel crash reports included), here or into a file. */
static void dmesg(const char *path)
{
    char buf[256], full[96];
    uint64_t pos = 0;
    long n;
    if (*path && !strchr(path, '/')) {              /* a bare name: with the other logs */
        mkdir("/sd/log", 0755);
        snprintf(full, sizeof(full), "/sd/log/%s", path);
        path = full;
    }
    int out = *path ? open(path, O_WRONLY | O_CREAT | O_TRUNC) : 1;
    if (out < 0) {
        printf("dmesg: cannot create %s (error %d)\n", path, errno);
        return;
    }
    /* Printing to the console adds to the log, so read only up to where it
     * ended when we started, or dmesg would chase its own output forever. */
    uint64_t stop = 0;
    while (nsk_log_read(&stop, buf, sizeof(buf)) > 0)
        ;
    while (pos < stop && (n = nsk_log_read(&pos, buf, pos + sizeof(buf) > stop ? (size_t)(stop - pos) : sizeof(buf))) > 0)
        if (write(out, buf, (size_t)n) != n)
            break;
    if (*path) {
        close(out);
        printf("dmesg: %lu bytes to %s\n", (unsigned long)pos, path);
    }
}

/* free: memory, as the kernel accounts for it. */
static void free_cmd(void)
{
    struct nsk_sys_info sys;
    struct nsk_thread_info t;
    int threads = 0, procs = 0, last = 0;
    nsk_info(NSK_INFO_SYS, 0, &sys);
    for (int i = 0; i < sys.max_threads; i++)
        if (!nsk_info(NSK_INFO_THREAD, i, &t)) {
            threads++;
            if (t.pid && t.pid != last)             /* a process's threads sit together */
                procs++, last = t.pid;
        }
    unsigned long total = (unsigned long)sys.pages_total * 4, free_kb = (unsigned long)sys.pages_free * 4;
    printf("                    total        used        free\n");
    printf("  processes   %8lu K  %8lu K  %8lu K   (4 KiB pages: programs, stacks, malloc, page tables)\n",
           total, total - free_kb, free_kb);
    printf("  kernel heap %8lu K  %8lu K  %8lu K   (kernel thread stacks, FP contexts)\n",
           (unsigned long)sys.heap_kb, (unsigned long)(sys.heap_kb - sys.heap_free_kb),
           (unsigned long)sys.heap_free_kb);
    printf("  %d threads (of %d slots) in about %d processes\n", threads, sys.max_threads, procs);
}

/* Start a program: one of the image filesystem's directly, any other file
 * (the SD card) by reading it and handing the kernel the image. */
/* `args`, if any, is what was typed after the program's name: the program
 * gets it, behind its path, as its command line (nsk_cmdline). */
static int launch_args(const char *path, long a0, long a1, int flags, const char *args)
{
    struct stat st;
    char boot[64], line[224];
    if (!strchr(path, '/') && strlen(path) < sizeof(boot) - 11) {   /* a bare name: a program of the image */
        snprintf(boot, sizeof(boot), "/proc/boot/%s", path);
        path = boot;
    }
    snprintf(line, sizeof(line), args && *args ? "%s %s" : "%s", path, args);
    if (!strncmp(path, "/proc/boot/", 11) || stat(path, &st) < 0 || !S_ISREG(st.st_mode))
        return nsk_run_on(line, a0, a1, flags, 0);
    if (st.st_size < 64 || st.st_size > (2 << 20))
        return -ENOEXEC;
    char *image = malloc((size_t)st.st_size);
    int fd = open(path, O_RDONLY), pid = -ENOMEM;
    long got = 0, n;
    if (image && fd >= 0) {
        while (got < st.st_size && (n = read(fd, image + got, (size_t)(st.st_size - got))) > 0)
            got += n;
        struct nsk_run_image r = { image, (size_t)got, line, a0, a1, flags };
        pid = got == st.st_size ? nsk_run_image(&r) : -EIO;
    }
    if (fd >= 0)
        close(fd);
    free(image);
    return pid;
}

static int launch(const char *path, long a0, long a1, int flags)
{
    return launch_args(path, a0, a1, flags, 0);
}

/* use <program>: how to run a program, as QNX's use. The build stores the
 * text of the program's "#ifdef __USAGE" block in an ELF section .usage of
 * the program file (tools/usage.py); "%C" in it stands for the name. */
static void use(const char *name)
{
    char path[96];
    snprintf(path, sizeof(path), strchr(name, '/') ? "%s" : "/proc/boot/%s", name);
    const char *base = strrchr(path, '/') + 1;
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        printf("use: no program %s (ls /proc/boot lists them)\n", path);
        return;
    }
    uint8_t eh[64];
    char *text = 0;
    if (read(fd, eh, 64) == 64 && !memcmp(eh, "\177ELF", 4) && eh[4] == 2) {
        uint64_t shoff;
        uint16_t shentsize, shnum, shstrndx;
        memcpy(&shoff, eh + 0x28, 8);
        memcpy(&shentsize, eh + 0x3a, 2);
        memcpy(&shnum, eh + 0x3c, 2);
        memcpy(&shstrndx, eh + 0x3e, 2);
        size_t tlen = (size_t)shnum * shentsize;
        uint8_t *sh = shnum && shentsize == 64 && tlen < 65536 ? malloc(tlen) : 0;
        if (sh && lseek(fd, (off_t)shoff, SEEK_SET) >= 0 && read(fd, sh, tlen) == (ssize_t)tlen && shstrndx < shnum) {
            uint64_t stroff, strsize;
            memcpy(&stroff, sh + shstrndx * 64 + 0x18, 8);
            memcpy(&strsize, sh + shstrndx * 64 + 0x20, 8);
            char *names = strsize < 65536 ? malloc(strsize + 1) : 0;
            if (names && lseek(fd, (off_t)stroff, SEEK_SET) >= 0 && read(fd, names, strsize) == (ssize_t)strsize) {
                names[strsize] = 0;
                for (unsigned i = 0; i < shnum && !text; i++) {
                    uint32_t nm;
                    uint64_t off, size;
                    memcpy(&nm, sh + i * 64, 4);
                    memcpy(&off, sh + i * 64 + 0x18, 8);
                    memcpy(&size, sh + i * 64 + 0x20, 8);
                    if (nm < strsize && !strcmp(names + nm, ".usage") && size < 16384 &&
                        (text = malloc(size + 1)) != 0) {
                        if (lseek(fd, (off_t)off, SEEK_SET) < 0 || read(fd, text, size) != (ssize_t)size) {
                            free(text);
                            text = 0;
                        } else {
                            text[size] = 0;
                        }
                    }
                }
            }
            free(names);
        }
        free(sh);
    }
    close(fd);
    if (!text) {
        printf("use: no usage text in %s\n", path);
        return;
    }
    for (char *p = text; *p; p++) {                 /* %C: the program's name */
        if (p[0] == '%' && p[1] == 'C') {
            fputs(base, stdout);
            p++;
        } else {
            putchar(*p);
        }
    }
    free(text);
}

/* the programs in the image, for help */
static void programs(void)
{
    DIR *d = opendir("/proc/boot");
    struct dirent *e;
    int col = 2;
    if (!d)
        return;
    fputs("  ", stdout);
    while ((e = readdir(d)) != 0) {
        if (e->d_name[0] == '.' || !strcmp(e->d_name, "README"))
            continue;
        int n = (int)strlen(e->d_name) + 1;
        if (col + n > 78) {
            fputs("\n  ", stdout);
            col = 2;
        }
        printf("%s ", e->d_name);
        col += n;
    }
    closedir(d);
    putchar('\n');
}

/* slay <name or pid>: end a process. By name, every process of that name
 * except this shell itself. */
static void slay(const char *arg)
{
    struct nsk_sys_info sys;
    struct nsk_thread_info t;
    char *end;
    long pid = strtol(arg, &end, 10);
    int last = 0, n = 0;

    if (*arg && !*end) {                            /* a number */
        int r = nsk_kill((int)pid);
        printf(r ? "slay: no process %ld\n" : "slay: pid %ld ended\n", pid);
        return;
    }
    nsk_info(NSK_INFO_SYS, 0, &sys);
    for (int i = 0; i < sys.max_threads; i++) {
        if (nsk_info(NSK_INFO_THREAD, i, &t) || !t.pid || t.pid == last || t.pid == getpid() ||
            strcmp(t.name, arg))
            continue;
        last = t.pid;                               /* its other threads go with it */
        if (!nsk_kill(t.pid)) {
            printf("slay: %s, pid %d ended\n", arg, t.pid);
            n++;
        }
    }
    if (!n)
        printf("slay: no process named '%s' (see ps)\n", arg);
}

/* usb: what the USB servers (io-usb, one per controller) have found, and
 * the drivers for it. */
static void usb(const char *arg)
{
    static const char *const speed[] = { "?", "full", "low", "high", "super" };
    if (!strcmp(arg, "camera") || !strcmp(arg, "l515")) {
        int pid = nsk_run_on("/proc/boot/devu-uvc", arg[0] == 'l', 0, 0, 0);
        if (pid < 0)
            printf("usb: cannot start devu-uvc (error %d)\n", -pid);
        else
            printf("usb: devu-uvc started, pid %d: %s; usb stop ends it\n", pid, arg[0] == 'l' ?
                   "depth frames on TCP port 5150 (PC: tools/l515view.py)" :
                   "pictures on TCP port 5151 (PC: tools/uvcview.py)");
        return;
    }
    if (!strcmp(arg, "stop")) {
        slay("devu-uvc");
        return;
    }
    if (*arg) {
        printf("usb: list the devices; usb camera | usb l515: start the video driver; usb stop: end it\n");
        return;
    }
    int servers = 0;
    for (int c = 0; c < USBD_CONTROLLERS; c++) {
        int u = usbd_connect(c);
        if (u < 0)
            continue;
        struct usb_device_info list[16];
        int n = usbd_list(u, list, 16);
        if (!servers++)
            printf("ctrl dev port  id         class     speed  driver  product\n");
        for (int i = 0; i < n; i++) {
            char driver[12] = "-";
            if (list[i].owner_pid)
                snprintf(driver, sizeof(driver), "pid %d", list[i].owner_pid);
            printf("%4d %3d %3d%s  %04x:%04x  %02x/%02x/%02x  %-5s  %-6s  %s\n", c, list[i].dev, list[i].port,
                   list[i].depth ? "+" : " ", list[i].vendor, list[i].product, list[i].cls, list[i].sub,
                   list[i].proto, speed[list[i].speed < 5 ? list[i].speed : 0], driver, list[i].name);
        }
        if (n <= 0)
            printf("%4d   (nothing plugged in)\n", c);
        usbd_disconnect(u);
    }
    if (!servers)
        printf("usb: no USB server is running. Pi 5: init starts them; ROCK 5B, after U-Boot's \"usb start\":\n"
               "     runio io-usb 0xfc400000 0\n");
}

/* i2c: the bus of /dev/i2c1 (Pi 5: header pins 3 and 5), through the calls
 * a program would use: devctl() for the scan and the speed, smbus_ for the rest. */
static void i2c(char *arg)
{
    unsigned bus = 1, v[40], n = 0;
    char *word = strtok(arg, " "), *op = word;
    if (word && !strcmp(word, "-b")) {
        word = strtok(0, " ");
        bus = word ? (unsigned)strtoul(word, 0, 0) : 1;
        op = strtok(0, " ");
    }
    while ((word = strtok(0, " ")) && n < 40)
        v[n++] = (unsigned)strtoul(word, 0, 0);
    char path[24];
    snprintf(path, sizeof(path), "/dev/i2c%u", bus);
    int fd = open(path, O_RDWR), e;
    if (fd < 0) {
        printf("i2c: no %s: the driver is not running (Pi 5: runio i2c-rp1 0x1c00074000 1)\n", path);
        return;
    }
    if (op && !strcmp(op, "scan")) {
        int found = 0;
        printf("     0  1  2  3  4  5  6  7  8  9  a  b  c  d  e  f\n");
        for (unsigned a = 0; a < 0x80; a++) {
            struct { i2c_recv_t h; uint8_t byte; } m = { { { a, I2C_ADDRFMT_7BIT }, 1, 1 }, 0 };
            if (!(a & 15))
                printf("%02x: ", a);
            if (a < 0x08 || a > 0x77)
                printf("   ");                      /* reserved addresses */
            else if ((e = devctl(fd, DCMD_I2C_RECV, &m, sizeof(m), 0)) == EOK)
                printf("%02x ", a), found++;
            else
                printf(e == ENXIO ? "-- " : "?? ");  /* ??: not a plain "no answer": the bus itself */
            if ((a & 15) == 15)
                putchar('\n');
        }
        printf("%d device(s) answered on %s\n", found, path);
    } else if (op && !strcmp(op, "read") && n >= 2) {
        uint8_t buf[32];
        unsigned count = n > 2 && v[2] >= 1 && v[2] <= 32 ? v[2] : 1;
        if (smbus_read_block_data(bus, (uint8_t)v[0], (uint8_t)v[1], buf, (uint8_t)count) != I2C_SUCCESS) {
            printf("i2c: device 0x%02x: %s\n", v[0], errno == ENXIO ? "no answer" : "bus error");
        } else {
            printf("0x%02x register 0x%02x:", v[0], v[1]);
            for (unsigned i = 0; i < count; i++)
                printf(" %02x", buf[i]);
            putchar('\n');
        }
    } else if (op && !strcmp(op, "write") && n >= 3) {
        uint8_t buf[40];
        for (unsigned i = 2; i < n; i++)
            buf[i - 2] = (uint8_t)v[i];
        if (smbus_write_block_data(bus, (uint8_t)v[0], (uint8_t)v[1], buf, (uint8_t)(n - 2)) != I2C_SUCCESS)
            printf("i2c: device 0x%02x: %s\n", v[0], errno == ENXIO ? "no answer" : "bus error");
    } else if (op && !strcmp(op, "speed") && n == 1) {
        uint32_t hz = v[0];
        if (devctl(fd, DCMD_I2C_SET_BUS_SPEED, &hz, sizeof(hz), 0) != EOK)
            printf("i2c: speed: 10000 to 400000 Hz\n");
    } else {
        printf("i2c [-b <bus>] scan | read <addr> <reg> [count] | write <addr> <reg> <byte>... | speed <Hz>\n"
               "    numbers as in C: 0x54 or 84. The bus is /dev/i2c1 unless -b says another.\n");
    }
    smbus_cleanup(bus);
    close(fd);
}

/* spi: the devices of /dev/io-spi/spi0, as a program would use them:
 * open() and devctl() with the DCMD_SPI_ commands of <hw/io-spi.h>. */
static int spi_dev_open(unsigned devno)
{
    char path[40];
    snprintf(path, sizeof(path), "/dev/io-spi/spi0/dev%u", devno);
    int fd = open(path, O_RDWR);
    if (fd < 0)
        printf("spi: no %s: not in spi.conf, or the driver is not running (start spi)\n", path);
    return fd;
}

static int spi_exchange(int fd, uint8_t *bytes, unsigned n)
{
    static struct { spi_xchng_t x; uint8_t data[1000]; } m;
    if (n > sizeof(m.data))
        return EINVAL;
    m.x.nbytes = n;
    m.x.zero = 0;
    memcpy(m.data, bytes, n);
    int e = devctl(fd, DCMD_SPI_DATA_XCHNG, &m, sizeof(m.x) + n, 0);
    if (e == EOK)
        memcpy(bytes, m.data, n);
    return e;
}

/* wifi: the WPA supplicant in io-net (Pi 5), through its control interface
 * <wpa_ctrl.h>, as wpa_cli does it: a word in capitals goes there as it is. */
static int wpa(struct wpa_ctrl *c, char *reply, size_t size, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static int wpa(struct wpa_ctrl *c, char *reply, size_t size, const char *fmt, ...)
{
    char cmd[256];
    size_t len = size - 1;
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(cmd, sizeof(cmd), fmt, ap);
    va_end(ap);
    if (wpa_ctrl_request(c, cmd, strlen(cmd), reply, &len, 0))
        len = 0;
    reply[len] = 0;
    return len ? 0 : -1;
}

/* Waits for an unsolicited message that begins with one of two texts: 1 or 2; 0 after `ms` */
static int wpa_wait(struct wpa_ctrl *c, const char *one, const char *two, int ms, char *msg, size_t size)
{
    for (int t = 0; t < ms; t += 50) {
        while (wpa_ctrl_pending(c) > 0) {
            size_t len = size - 1;
            char *text = msg;
            if (wpa_ctrl_recv(c, msg, &len))
                return 0;
            msg[len] = 0;
            if (text[0] == '<' && strchr(text, '>'))
                text = strchr(text, '>') + 1;
            if (!strncmp(text, one, strlen(one)))
                return 1;
            if (two && !strncmp(text, two, strlen(two)))
                return 2;
        }
        usleep(50000);
    }
    return 0;
}

/* The next word of a command line, which may be in quotes; 0 at the end */
static char *word(char **p)
{
    char *s = *p, *w;
    while (*s == ' ')
        s++;
    if (!*s)
        return 0;
    if (*s == '"') {
        w = ++s;
        while (*s && *s != '"')
            s++;
    } else {
        w = s;
        while (*s && *s != ' ')
            s++;
    }
    if (*s)
        *s++ = 0;
    *p = s;
    return w;
}

static void wifi(char *arg)
{
    static char reply[WPA_REPLY_MAX];
    char msg[200];
    struct wpa_ctrl *c = wpa_ctrl_open(0);

    if (!c) {
        printf("wifi: no Wi-Fi on this board (the supplicant is part of io-net on the Raspberry Pi 5)\n");
        return;
    }
    while (*arg == ' ')
        arg++;
    if (!*arg || !strcmp(arg, "status")) {
        if (!wpa(c, reply, sizeof(reply), "STATUS"))
            fputs(reply, stdout);      /* not printf: an answer may be long */
    } else if (!strcmp(arg, "scan")) {
        wpa_ctrl_attach(c);
        wpa(c, reply, sizeof(reply), "SCAN");
        if (strncmp(reply, "OK", 2) && strncmp(reply, "FAIL-BUSY", 9)) {
            printf("wifi: cannot scan: %s", reply);
        } else {
            wpa_wait(c, WPA_EVENT_SCAN_RESULTS, 0, 12000, msg, sizeof(msg));
            if (!wpa(c, reply, sizeof(reply), "SCAN_RESULTS")) {
                char *line = strchr(reply, '\n'), *next;
                printf("bssid              freq  signal  flags                          ssid\n");
                for (line = line ? line + 1 : 0; line && *line; line = next) {
                    char *f[5];
                    int n = 0;
                    if ((next = strchr(line, '\n')))
                        *next++ = 0;
                    for (f[n++] = line; n < 5 && (line = strchr(line, '\t')); f[n++] = line)
                        *line++ = 0;
                    if (n == 5)
                        printf("%s  %4s  %6s  %-29s  %s\n", f[0], f[1], f[2], f[3], f[4]);
                }
            }
        }
    } else if (!strncmp(arg, "join ", 5)) {
        char *p = arg + 5, *ssid = word(&p), *psk = word(&p), *line;
        int id = -1, r;
        if (!ssid) {
            printf("wifi join <ssid> [passphrase]\n");
        } else {
            /* a network of that name already in the list? */
            wpa(c, reply, sizeof(reply), "LIST_NETWORKS");
            for (line = strchr(reply, '\n'); line && line[1]; line = strchr(line + 1, '\n')) {
                char *tab = strchr(line + 1, '\t');
                if (tab && !strncmp(tab + 1, ssid, strlen(ssid)) && tab[1 + strlen(ssid)] == '\t')
                    id = atoi(line + 1);
            }
            if (id < 0) {
                wpa(c, reply, sizeof(reply), "ADD_NETWORK");
                id = strncmp(reply, "FAIL", 4) ? atoi(reply) : -1;
                if (id >= 0 && !psk)
                    wpa(c, reply, sizeof(reply), "SET_NETWORK %d key_mgmt NONE", id);
            }
            if (id < 0) {
                printf("wifi: the list of networks is full (wifi forget <id>)\n");
            } else if (wpa(c, reply, sizeof(reply), "SET_NETWORK %d ssid \"%s\"", id, ssid) || strncmp(reply, "OK", 2)) {
                printf("wifi: that name is not accepted\n");
            } else if (psk && (wpa(c, reply, sizeof(reply), "SET_NETWORK %d psk \"%s\"", id, psk) || strncmp(reply, "OK", 2))) {
                printf("wifi: that passphrase is not accepted: 8 to 63 characters\n");
            } else {
                wpa_ctrl_attach(c);
                wpa(c, reply, sizeof(reply), "SELECT_NETWORK %d", id);
                printf("wifi: joining %s ...\n", ssid);
                r = wpa_wait(c, WPA_EVENT_CONNECTED, WPA_EVENT_TEMP_DISABLED, 30000, msg, sizeof(msg));
                if (r == 1) {
                    for (int t = 0; t < 100; t++) {             /* DHCP */
                        wpa(c, reply, sizeof(reply), "STATUS");
                        if (strstr(reply, "ip_address="))
                            break;
                        usleep(100000);
                    }
                    fputs(reply, stdout);
                    if (!strstr(reply, "ip_address="))
                        printf("wifi: connected, but no address from DHCP yet\n");
                    printf("wifi: \"wifi save\" keeps this network for the next start\n");
                } else if (r == 2) {
                    printf("wifi: not joined: %s\n", strstr(msg, "reason=") ? strstr(msg, "reason=") + 7 : msg);
                    wpa(c, reply, sizeof(reply), "DISCONNECT");
                } else {
                    printf("wifi: no such network in range, or no answer yet (wifi status)\n");
                }
            }
        }
    } else if (!strcmp(arg, "leave")) {
        wpa(c, reply, sizeof(reply), "DISCONNECT");
        fputs(reply, stdout);
    } else if (!strcmp(arg, "list")) {
        wpa(c, reply, sizeof(reply), "LIST_NETWORKS");
        fputs(reply, stdout);
    } else if (!strncmp(arg, "forget ", 7)) {
        wpa(c, reply, sizeof(reply), "REMOVE_NETWORK %s", arg + 7);
        fputs(reply, stdout);
    } else if (!strcmp(arg, "save")) {
        wpa(c, reply, sizeof(reply), "SAVE_CONFIG");
        printf(strncmp(reply, "OK", 2) ? "wifi: could not write /sd/wpa_supplicant.conf\n" : "wifi: saved in /sd/wpa_supplicant.conf\n");
    } else if (!strcmp(arg, "off")) {
        wpa(c, reply, sizeof(reply), "TERMINATE");
        fputs(reply, stdout);
    } else if (!strcmp(arg, "on")) {
        wpa(c, reply, sizeof(reply), "START");
        fputs(reply, stdout);
    } else if (!strncmp(arg, "watch", 5)) {                     /* the unsolicited messages, for some seconds */
        int secs = atoi(arg + 5) ? atoi(arg + 5) : 30;
        wpa_ctrl_attach(c);
        for (int t = 0; t < secs * 20; t++) {
            while (wpa_ctrl_pending(c) > 0) {
                size_t len = sizeof(msg) - 1;
                if (wpa_ctrl_recv(c, msg, &len))
                    break;
                msg[len] = 0;
                printf("%s\n", msg);
            }
            usleep(50000);
        }
    } else if (arg[0] >= 'A' && arg[0] <= 'Z') {                /* a command of the control interface itself */
        if (wpa(c, reply, sizeof(reply), "%s", arg))
            printf("wifi: no answer\n");
        else
            fputs(reply, stdout);
    } else {
        printf("wifi [status]                  state, network, address\n"
               "wifi scan                      the networks in range\n"
               "wifi join <ssid> [passphrase]  join a network (WPA2 with a passphrase, or open); quotes around a name with spaces\n"
               "wifi leave | list | forget <id>|all | save | off | on | watch [seconds]\n"
               "wifi <COMMAND> ...             a command of the WPA control interface, as PING, STATUS, SCAN_RESULTS,\n"
               "                               ADD_NETWORK, SET_NETWORK 0 ssid \"name\", SELECT_NETWORK 0, SAVE_CONFIG\n");
    }
    wpa_ctrl_close(c);
}

static void spi(char *arg)
{
    unsigned v[66], n = 0;
    char *op = strtok(arg, " "), *word;
    int shown_radar = 0;
    while ((word = strtok(0, " ")) && n < 66) {
        shown_radar |= !strcmp(word, "radar");
        v[n++] = (unsigned)strtoul(word, 0, 0);
    }
    spi_devinfo_t info;
    int fd, e;
    if (op && (!strcmp(op, "show") || !strcmp(op, "pins"))) {
        /* where to connect: the header's picture in a kitty terminal, a table in any (gpio.c) */
        char what[32];
        snprintf(what, sizeof(what), "%s%s", strcmp(op, "show") ? "" : "show ", shown_radar ? "radar" : "spi-pins");
        if (launch_args("gpio", 0, 0, NSK_RUN_IO, what) <= 0)
            printf("spi: cannot start /proc/boot/gpio\n");
        return;
    }
    if (op && !strcmp(op, "loopback")) {
        /* the controller's output joined to its input inside: every byte must come back, and in the time its speed says */
        static uint8_t out[1000], in[1000];
        unsigned hz = n ? v[0] : 1000000;
        if ((fd = spi_dev_open(0)) < 0)
            return;
        devctl(fd, DCMD_SPI_GET_DEVINFO, &info, sizeof(info), 0);
        spi_cfg_t was = info.cfg, cfg = { 8 | SPI_MODE_BODER_MSB | SPI_MODE_NSK_LOOPBACK, hz };
        if ((e = devctl(fd, DCMD_SPI_SET_CONFIG, &cfg, sizeof(cfg), 0)) != EOK) {
            printf("spi: cannot set %u Hz (error %d)\n", hz, e);
        } else {
            devctl(fd, DCMD_SPI_GET_DEVINFO, &info, sizeof(info), 0);
            for (unsigned i = 0; i < sizeof(out); i++)
                in[i] = out[i] = (uint8_t)(i * 7 + 3);
            uint64_t t = ClockTime();
            e = spi_exchange(fd, in, sizeof(in));
            unsigned us = (unsigned)((ClockTime() - t) / 1000), bad = 0;
            for (unsigned i = 0; i < sizeof(out); i++)
                bad += in[i] != out[i];
            printf("spi: loopback, %u bytes at %u Hz: %s (%u wrong), %u us (the bits alone take %u us)\n",
                   (unsigned)sizeof(out), info.current_clkrate, e == EOK && !bad ? "ok" : "FAILED", bad, us,
                   (unsigned)(8000000ull * sizeof(out) / info.current_clkrate));
            devctl(fd, DCMD_SPI_SET_CONFIG, &was, sizeof(was), 0);      /* as it was */
        }
        close(fd);
    } else if (op && !strcmp(op, "speed") && n >= 2) {
        spi_cfg_t cfg = { 8 | SPI_MODE_BODER_MSB | (n > 2 && (v[2] & 2) ? SPI_MODE_CPOL_1 : 0) |
                          (n > 2 && (v[2] & 1) ? SPI_MODE_CPHA_1 : 0), v[1] };
        if ((fd = spi_dev_open(v[0])) < 0)
            return;
        if (devctl(fd, DCMD_SPI_SET_CONFIG, &cfg, sizeof(cfg), 0) != EOK)
            printf("spi: 3052 to 50000000 Hz, mode 0 to 3\n");
        else if (devctl(fd, DCMD_SPI_GET_DEVINFO, &info, sizeof(info), 0) == EOK)
            printf("spi: %s: %u Hz, mode %u\n", info.name, info.current_clkrate,
                   (info.cfg.mode & SPI_MODE_CPOL_1 ? 2u : 0) | (info.cfg.mode & SPI_MODE_CPHA_1 ? 1u : 0));
        close(fd);
    } else if (op && !strcmp(op, "info")) {
        spi_drvinfo_t drv;
        for (unsigned d = 0; d < 2; d++) {
            if ((fd = spi_dev_open(d)) < 0)
                continue;
            if (!d && devctl(fd, DCMD_SPI_GET_DRVINFO, &drv, sizeof(drv), 0) == EOK)
                printf("driver: %s, version %u.%u.%u\n", drv.name, drv.version >> 16, drv.version >> 8 & 255, drv.version & 255);
            if (devctl(fd, DCMD_SPI_GET_DEVINFO, &info, sizeof(info), 0) == EOK)
                printf("/dev/io-spi/spi0/%s: devno %d, %u Hz, mode %u, %u bits\n", info.name, info.devno,
                       info.current_clkrate, (info.cfg.mode & SPI_MODE_CPOL_1 ? 2u : 0) | (info.cfg.mode & SPI_MODE_CPHA_1 ? 1u : 0),
                       info.cfg.mode & SPI_MODE_WORD_WIDTH_MASK);
            close(fd);
        }
    } else if (op && op[0] >= '0' && op[0] <= '9' && n >= 1) {
        uint8_t bytes[66];
        for (unsigned i = 0; i < n; i++)
            bytes[i] = (uint8_t)v[i];
        if ((fd = spi_dev_open((unsigned)strtoul(op, 0, 0))) < 0)
            return;
        if ((e = spi_exchange(fd, bytes, n)) != EOK) {
            printf("spi: failed (error %d)\n", e);
        } else {
            printf("in:");
            for (unsigned i = 0; i < n; i++)
                printf(" %02x", bytes[i]);
            putchar('\n');
        }
        close(fd);
    } else {
        printf("spi show [radar]                   a picture of the pins to connect (kitty terminal); spi pins: as text only\n"
               "                                   radar: an Acconeer A121 board with its ENABLE and INTERRUPT wires\n"
               "spi info                           the devices of spi.conf and their settings\n"
               "spi loopback [Hz]                  test the controller, no wires needed\n"
               "spi <devno> <byte>...              send the bytes to dev0 (CE0) or dev1 (CE1), print what came back\n"
               "spi speed <devno> <Hz> [mode 0-3]  numbers as in C: 0x9f or 159\n");
    }
}

/* A command for the board server, e.g. "led green on" or "reboot". */
static void board(const char *text)
{
    int fd = open("/dev/board", O_WRONLY);
    if (fd < 0) {
        printf("no /dev/board on this board\n");
        return;
    }
    if (write(fd, text, strlen(text)) >= 0)
        ;
    else if (errno == EOPNOTSUPP)
        printf("board: this board's clock cannot be changed ('clock' shows why)\n");
    else if (errno == EPERM)
        printf("board: the firmware kept the cores' clock (see 'temp'); "
               "force_turbo=1 in config.txt pins it at the maximum\n");
    else
        printf("board: '%s' refused (led green|red on|off (Pi 4), clock <MHz>, fan <0-255>|auto (Pi 5), "
               "reboot [tryboot], shutdown [tryboot])\n", text);
    close(fd);
}

/* "temp": the SoC temperature from the board server's status line
 * ("revision .., MAC .., 47.2 C, emmc2 .., cores 1500 MHz (measured ..), throttled 0"). */
static void temp(void)
{
    char buf[256];
    int fd = open("/dev/board", O_RDONLY);
    if (fd < 0) {
        printf("no /dev/board on this board\n");
        return;
    }
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) {
        printf("temp: no answer from the board server\n");
        return;
    }
    buf[n] = 0;
    char *c = strstr(buf, " C,"), *cores = strstr(buf, "cores "), *thr = strstr(buf, "throttled ");
    if (!c) {
        printf("temp: no temperature in: %s", buf);
        return;
    }
    char *start = c;
    while (start > buf && start[-1] != ' ')
        start--;
    *c = 0;
    int mhz = cores ? atoi(cores + 6) : 0;
    printf("temperature %s C, cores %d MHz, throttled %s", start, mhz, thr ? thr + 10 : "?\n");
}

/* "clock": the cores' clock now and the range "clock <MHz>" takes, both
 * from the board server's status line. */
static void clock_show(void)
{
    char buf[400];
    int fd = open("/dev/board", O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, buf, sizeof(buf) - 1);
    if (fd >= 0)
        close(fd);
    if (n <= 0) {
        printf("clock: no /dev/board on this board, so its clock is neither known nor changeable\n");
        return;
    }
    buf[n] = 0;
    char *cores = strstr(buf, "cores "), *range = strstr(buf, "clock range ");
    unsigned mhz = 0, measured = 0;
    if (cores)
        sscanf(cores, "cores %u MHz (measured %u)", &mhz, &measured);
    printf("cores at %u MHz (measured %u)\n", mhz, measured);
    if (range) {
        range[strcspn(range, "\n")] = 0;
        printf("allowed: %s\n", range + 12);
    }
}

/* ip: the network interfaces, as io-net sees them. */
/* ip <interface> dhcp | <address>[/<bits>] [<gateway>], and ip dns <address>:
 * how an interface gets its address. The interface is en or wl (a digit
 * after it is ignored); it need not exist yet. */
static void ip_set(char *arg)
{
    struct { struct _io_sock h; struct sock_ifconfig c; } m;
    char *what = strchr(arg, ' '), *gw, *slash;
    struct in_addr a;
    int bits = 24;

    memset(&m, 0, sizeof(m));
    m.h.type = _IO_SOCK;
    m.h.op = SOCK_OP_IFCONFIG;
    m.h.len = sizeof(m.c);
    if (!what || strlen(arg) < 2)
        goto usage;
    *what++ = 0;
    while (*what == ' ')
        what++;
    memcpy(m.c.name, arg, strlen(arg) < 3 ? strlen(arg) : 3);
    if (strcmp(arg, "dns") && strncmp(arg, "en", 2) && strncmp(arg, "wl", 2))
        goto usage;
    if ((gw = strchr(what, ' ')))
        *gw++ = 0;
    if (!strcmp(arg, "dns")) {
        if (inet_pton(AF_INET, what, &a) != 1)
            goto usage;
        m.c.addr = a.s_addr;
    } else if (strcmp(what, "dhcp")) {
        if ((slash = strchr(what, '/'))) {
            *slash++ = 0;
            bits = atoi(slash);
        }
        if (inet_pton(AF_INET, what, &a) != 1 || bits < 1 || bits > 32)
            goto usage;
        m.c.fixed = 1;
        m.c.addr = a.s_addr;
        m.c.mask = htonl(0xffffffffu << (32 - bits));
        if (gw) {
            while (*gw == ' ')
                gw++;
            if (inet_pton(AF_INET, gw, &a) != 1)
                goto usage;
            m.c.gw = a.s_addr;
        }
    }
    int fd = nsk_path_open("/dev/socket");
    long r = fd < 0 ? fd : MsgSend(fd, &m, sizeof(m), 0, 0);
    if (fd >= 0)
        ConnectDetach(fd);
    if (r < 0)
        printf("ip: not done (%s)\n", strerror((int)-r));
    return;
usage:
    printf("ip                                         the interfaces\n"
           "ip en|wl dhcp                              address from DHCP (as from the start)\n"
           "ip en|wl <address>[/<bits>] [<gateway>]    a fixed address; /24 if not said\n"
           "ip dns <address>                           the name server (DHCP sets it too)\n");
}

static void ip_cmd(void)
{
    int fd = nsk_path_open("/dev/socket");
    if (fd < 0) {
        printf("ip: no network process (/dev/socket)\n");
        return;
    }
    struct _io_sock m = { _IO_SOCK, SOCK_OP_IFINFO, 0, 0, 0, 0 };
    struct sock_ifinfo list[SOCK_IF_MAX];
    long n = MsgSend(fd, &m, sizeof(m), list, sizeof(list));
    ConnectDetach(fd);
    if (n < 0) {
        printf("ip: io-net does not answer (%ld)\n", n);
        return;
    }
    for (long i = 0; i < n && i < SOCK_IF_MAX; i++) {
        struct sock_ifinfo *f = &list[i];
        struct in_addr a = { f->addr }, k = { f->mask }, g = { f->gw };
        int bits = 0;
        for (uint32_t v = ntohl(f->mask); v & 0x80000000u; v <<= 1)
            bits++;
        int loop = f->name[0] == 'l';
        printf("%-4s %s, %s%s%s", f->name, f->flags & SOCK_IF_UP ? "UP" : "DOWN",
               loop ? "loopback" : f->flags & SOCK_IF_LINK ? "link up" : "NO LINK (cable?)",
               f->flags & SOCK_IF_DEFAULT ? ", default route" : "", f->flags & SOCK_IF_DHCP ? ", DHCP" : "");
        if (f->mtu)
            printf(", mtu %u", f->mtu);
        printf("\n");
        if (!loop)
            printf("     ether %02x:%02x:%02x:%02x:%02x:%02x\n",
                   f->mac[0], f->mac[1], f->mac[2], f->mac[3], f->mac[4], f->mac[5]);
        if (f->addr) {
            printf("     inet %s/%d", inet_ntoa(a), bits);
            printf(" (mask %s)", inet_ntoa(k));
            if (f->gw && !loop)
                printf(" gateway %s", inet_ntoa(g));
            printf("\n");
        } else {
            printf("     no address%s\n", f->name[0] != 'l' && (f->flags & SOCK_IF_LINK) ? " yet (DHCP is asking)" : "");
        }
    }
}

static void help(void)
{
    static const char *const text[] = {
        "commands:",
        "  ps                  threads (* = inherited priority, fp = has FP context), names",
        "  top                 the same, live: CPU and memory bars, busiest threads first",
        "  free                memory: total, used, free",
        "  ip                  network interfaces: link, MAC and IP addresses",
        "  jtag [on|off|show]  the CPU debug port (SWD/JTAG): state, pins, how to switch it on; show: a picture",
        "  gpio [show] [what]  the 40-pin header: each pin's function now; show: a picture (kitty), e.g. gpio show uart",
        "  ls [dir]            list a directory, e.g. ls /proc/boot",
        "  cat <file>          print a file",
        "  run <file> [a0 [a1]]  run a program, e.g. run hello (from /proc/boot) or run /sd/myprog",
        "                      (runio: with I/O privilege, as a driver)",
        "  use <program>       how to run a program of the image, e.g. use kitty",
        "  debug <file> [a0 [a1]]  run a program stopped, under a gdb server on port 2345",
        "                      (debugio: with I/O privilege; debug -p <port> ...: another port)",
        "  start board | sd    Pi 4: the board server (/dev/board), if it is not running; the SD card (/sd)",
        "  cp <from> <to>, mv <from> <to>, rm <file>, mkdir <dir>, sum <file>   (writing: /sd only)",
        "  recv <port> <file>  store what a TCP connection sends: nc <address> <port> < file",
        "  sendfile <port> <file>  the other way: nc <address> <port> > file",
        "  nc <address> <port> | nc -l <port>    a TCP connection on this terminal",
        "  relay <end> <end>   join two TCP ends (L:<port> or <address>:<port>), like socat",
        "  start tunnel        SSH from anywhere: see /sd/tunnel.conf in the README",
        "  slay <name|pid>     end a process, e.g. slay kitty",
        "  dmesg [file]        the system log: all console output since boot, crash reports too",
        "                      (a name without / is stored in /sd/log; cores are in /sd/core)",
        "  sync                write files held back to the card",
        "  temp                Pi 4/5: SoC temperature, core clock, throttling, fan (also in cat /dev/board)",
        "  led <green|red> <on|off>   Pi 4; reboot [tryboot], shutdown   (boards with /dev/board)",
        "  clock [<MHz>]       the cores' clock and the range allowed; Pi 4/5: set it, e.g. 1500 or 600",
        "  fan <0-255>|auto    Pi 5: the fan at a fixed speed (0 off, 255 full), or by temperature",
        "  usb                 USB devices (from io-usb, the USB server) and which driver has each",
        "  usb camera | l515 | stop   start the video driver for a UVC camera or the L515 lidar; end it",
        "  fb [clear | test | text <x> <y> <text> | console full|off|<lines>]   the screen (start fbdraw)",
        "  i2c scan | read <addr> <reg> [n] | write <addr> <reg> <byte>... | speed <Hz>   Pi 5: /dev/i2c1, pins 3 and 5",
        "  spi info | loopback | <devno> <byte>... | speed <devno> <Hz> [mode]   Pi 5: /dev/io-spi/spi0/dev0, dev1",
        "  wifi [status] | scan | join <ssid> [passphrase] | leave | list | save | off | on   Pi 5: Wi-Fi; wifi help for more",
        "  send <text>         MsgSend text to the echo server",
        "  bench               1000 message round trips",
        "  spin <prio> <ms>    busy thread (above prio 20 it starves this shell for a while)",
        "  date [<yyyy-mm-dd> <hh:mm[:ss]>]   the real-time clock, UTC: show it, or set it",
        "  source <file>       run the commands in a file; # begins a comment. At boot: /etc/init.sh, then /sd/etc/init.sh",
        "  uptime, help, exit",
        "Programs in /proc/boot (run <name> [a0 [a1]]; use <name> says what they do):",
    };
    for (unsigned i = 0; i < sizeof(text) / sizeof(text[0]); i++)
        puts(text[i]);                              /* one printf holds 255 characters */
    programs();
}

static int scripted;                /* a script is being run: what a board has not is no error */

/* fb: the screen, through nsk_fbdraw as any program reaches it (fbdraw.h) */
static void fb_command(char *arg)
{
    int w = 0, h = 0;
    if (fb_init(0) || fb_size(&w, &h)) {
        printf("fb: no screen server (nsk_fbdraw): start fbdraw\n");
        return;
    }
    if (!*arg) {
        printf("fb: screen %d x %d\n"
               "fb clear | fb test | fb text <x> <y> <text> | fb console full | off | <lines at the bottom>\n", w, h);
    } else if (!strcmp(arg, "clear")) {
        clearScreen();
    } else if (!strncmp(arg, "console ", 8)) {
        const char *v = arg + 8;
        fb_console(!strcmp(v, "full") ? -1 : !strcmp(v, "off") ? 0 : atoi(v));
    } else if (!strncmp(arg, "text ", 5)) {
        char *p = arg + 5;
        long x = strtol(p, &p, 0), y = strtol(p, &p, 0);
        while (*p == ' ')
            p++;
        drawStringScaled((int)x, (int)y, p, COLOR_YELLOW, 2);
    } else if (!strcmp(arg, "test")) {          /* every kind of drawing, in the top half */
        static unsigned char ramp[256 * 64];
        for (int i = 0; i < 256 * 64; i++)
            ramp[i] = (unsigned char)(i % 256);
        fb_console(20);
        for (int i = 0; i < 16; i++)
            drawRect(40 + i * 60, 40, 40 + i * 60 + 50, 90, (t_color)i, 1);
        drawRect(30, 30, 1010, 100, COLOR_WHITE, 0);
        drawCircle(200, 260, 100, COLOR_RED, 1);
        drawCircle(200, 260, 120, COLOR_YELLOW, 0);
        drawLine(360, 140, 1000, 380, COLOR_LIGHT_GREEN);
        drawLine(360, 380, 1000, 140, COLOR_CYAN);
        drawGreyscaleAt(360, 420, ramp, 256, 64);
        drawString(40, 420, "nsk_fbdraw: 8 x 8 text", COLOR_WHITE);
        drawStringScaled(40, 450, "NSK", COLOR_ORANGE, 6);
        printf("fb: test picture drawn; the console has the bottom 20 lines (fb console full)\n");
    } else {
        printf("usage: fb | fb clear | fb test | fb text <x> <y> <text> | fb console full|off|<lines>\n");
    }
    fb_close();
}

/* start usb | i2c | spi | wittypi: the Pi 5's drivers for what is in RP1 and
 * on the header, with their register addresses. Where RP1 is, the board
 * server knows (init found it). /etc/init.sh does this at boot. */
static void start_rp1(const char *what)
{
    char buf[400], *p;
    unsigned long rp1 = 0;
    int fd = open("/dev/board", O_RDONLY), pid = 0;
    ssize_t n = fd < 0 ? -1 : read(fd, buf, sizeof(buf) - 1);

    if (fd >= 0)
        close(fd);
    if (n > 0) {
        buf[n] = 0;
        if ((p = strstr(buf, ", rp1 ")))
            rp1 = strtoul(p + 6, 0, 16);
    }
    if (!rp1 && n > 0 && !strcmp(what, "usb")) {    /* a Raspberry Pi 4: one controller, behind PCIe */
        if (usbd_connect(0) >= 0) {
            printf("start: usb is running already\n");
            return;
        }
        pid = nsk_run_io("/proc/boot/io-usb", 0x600000000L, 0);
        for (int i = 0; pid > 0 && i < 100 && usbd_connect(0) < 0; i++)
            usleep(50000);                      /* the PCIe link and the controller's firmware take a while */
        if (pid > 0) {
            usleep(1500000);                    /* and so do the devices, to be found */
            if (nsk_run_io("/proc/boot/devb-umass", 0, 0) > 0 && !scripted)
                printf("started usb; a USB disk, if one is in, is /usb\n");
        } else {
            printf("start: usb failed (%d)\n", pid);
        }
        return;
    }
    if (!rp1 && n > 0 && !strcmp(what, "spi")) {     /* a Raspberry Pi 4: SPI0, the same pins */
        if ((fd = open("/dev/io-spi/spi0/dev0", O_RDWR)) >= 0) {
            close(fd);
            printf("start: spi is running already\n");
            return;
        }
        pid = nsk_run_io("/proc/boot/spi-bcm2835", 0xfe204000L, 0);
        if (pid <= 0)
            printf("start: spi failed (%d)\n", pid);
        else if (!scripted)
            printf("started spi (pid %d)\n", pid);
        return;
    }
    if (!rp1) {
        if (!scripted)
            printf("start: no RP1 chip on this board (it is the Raspberry Pi 5's)\n");
        return;
    }
    if (!strcmp(what, "usb")) {                 /* a server for each of RP1's two controllers */
        if (usbd_connect(0) >= 0) {
            printf("start: usb is running already\n");
            return;
        }
        pid = nsk_run_io("/proc/boot/io-usb", (long)(rp1 + 0x200000), 0);
        if (pid > 0)
            pid = nsk_run_io("/proc/boot/io-usb", (long)(rp1 + 0x300000), 1);
    } else if (!strcmp(what, "i2c")) {          /* header pins 3 and 5: /dev/i2c1 */
        if ((fd = open("/dev/i2c1", O_RDWR)) >= 0) {
            close(fd);
            printf("start: i2c is running already\n");
            return;
        }
        pid = nsk_run_io("/proc/boot/i2c-rp1", (long)(rp1 + 0x74000), 1);
    } else if (!strcmp(what, "spi")) {          /* header pins 19, 21, 23, 24, 26: the devices of spi.conf */
        if ((fd = open("/dev/io-spi/spi0/dev0", O_RDWR)) >= 0) {
            close(fd);
            printf("start: spi is running already\n");
            return;
        }
        pid = nsk_run_io("/proc/boot/spi-rp1", (long)(rp1 + 0x50000), 0);
    } else {                                    /* the time of day from a Witty Pi HAT, if one is there */
        pid = nsk_run_io("/proc/boot/wittypi", 4, 0);
    }
    if (pid <= 0)
        printf("start: %s failed (%d)\n", what, pid);
    else if (!scripted)
        printf("started %s\n", what);
}

static void run_line(char *line);

/* A script: one command a line, as typed at the prompt. # begins a comment,
 * at the start of a line or after a space, but not between quotes. */
static int script(const char *path, int announce)
{
    FILE *f = fopen(path, "r");
    char line[256];
    int was = scripted;

    if (!f)
        return -1;
    if (announce)
        printf("sh: running %s\n", path);
    scripted = 1;
    while (fgets(line, sizeof(line), f)) {
        int quoted = 0;
        char *s = line;
        for (char *p = line; *p; p++) {
            if (*p == '"')
                quoted = !quoted;
            if ((*p == '#' && !quoted && (p == line || p[-1] == ' ' || p[-1] == '\t')) || *p == '\n' || *p == '\r') {
                *p = 0;
                break;
            }
        }
        while (*s == ' ' || *s == '\t')
            s++;
        for (size_t n = strlen(s); n && (s[n - 1] == ' ' || s[n - 1] == '\t'); )
            s[--n] = 0;
        if (!*s || !strcmp(s, "exit"))
            continue;
        if (announce)
            printf("%s: %s\n", path, s);
        run_line(s);
    }
    fclose(f);
    scripted = was;
    return 0;
}

static void run_line(char *line)
{
    while (*line == ' ') line++;
    for (size_t n = strlen(line); n && (line[n - 1] == ' ' || line[n - 1] == '\t'); )
        line[--n] = 0;                              /* "use kitty   " is "use kitty" */
    char *arg = strchr(line, ' ');
    if (arg) {
        *arg++ = 0;
        while (*arg == ' ') arg++;
    } else {
        arg = line + strlen(line);
    }

    if (!*line) {
    } else if (!strcmp(line, "help")) {
        help();
    } else if (!strcmp(line, "ps")) {
        ps();
    } else if (!strcmp(line, "top") || !strcmp(line, "htop")) {
        top();
    } else if (!strcmp(line, "ls")) {
        ls(arg);
    } else if (!strcmp(line, "cat") && *arg) {
        cat(arg);
    } else if (!strcmp(line, "temp")) {
        temp();
    } else if (!strcmp(line, "date")) {
        /* date: the real-time clock (UTC); date <yyyy-mm-dd> <hh:mm[:ss]> sets it */
        struct timespec ts;
        struct tm tm;
        char text[40];
        memset(&tm, 0, sizeof(tm));
        if (*arg) {
            int n = sscanf(arg, "%d-%d-%d %d:%d:%d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec);
            if (n < 5 || tm.tm_year < 1970 || tm.tm_mon < 1 || tm.tm_mon > 12 || tm.tm_mday < 1 || tm.tm_mday > 31 ||
                tm.tm_hour > 23 || tm.tm_min > 59 || tm.tm_sec > 59 || tm.tm_hour < 0 || tm.tm_min < 0 || tm.tm_sec < 0) {
                printf("date [<yyyy-mm-dd> <hh:mm[:ss]>]   show the clock, or set it; UTC\n");
                return;
            }
            tm.tm_year -= 1900;
            tm.tm_mon--;
            ts.tv_sec = timegm(&tm);
            ts.tv_nsec = 0;
            if (clock_settime(CLOCK_REALTIME, &ts)) {
                printf("date: cannot set the clock: %s\n", strerror(errno));
            } else {                            /* Pi 5: its own clock keeps the time for the next start */
                int fd = open("/dev/board", O_WRONLY);
                if (fd >= 0) {
                    if (write(fd, "rtc set", 7) == 7)
                        printf("date: also written to the board's clock\n");
                    close(fd);
                }
            }
        }
        clock_gettime(CLOCK_REALTIME, &ts);
        gmtime_r(&ts.tv_sec, &tm);
        strftime(text, sizeof(text), "%a %Y-%m-%d %H:%M:%S UTC", &tm);
        printf("%s%s\n", text, tm.tm_year < 100 ? "  (not set: counting from boot)" : "");
    } else if ((!strcmp(line, "source") || !strcmp(line, ".")) && *arg) {
        if (script(arg, 0))
            printf("source: cannot read %s\n", arg);
    } else if (!strcmp(line, "uptime")) {
        uint64_t ns = ClockTime();
        printf("up %lu.%03lu s\n", ns / 1000000000UL, (ns / 1000000UL) % 1000);
    } else if ((!strcmp(line, "debug") || !strcmp(line, "debugio")) && *arg) {
        /* debug[io] [-p port] <file> [a0 [a1]]: start it stopped, as run or
         * runio would, and a gdb server for it */
        long port = 0, a0 = 0, a1 = 0;
        if (!strncmp(arg, "-p ", 3)) {
            port = strtol(arg + 3, &arg, 0);
            while (*arg == ' ')
                arg++;
        }
        char *rest = strchr(arg, ' ');
        if (rest) {
            *rest++ = 0;
            a0 = strtol(rest, &rest, 0);
            a1 = strtol(rest, 0, 0);
        }
        int pid = launch(arg, a0, a1, NSK_RUN_STOPPED | (line[5] ? NSK_RUN_IO : 0));
        if (pid < 0)
            printf("debug: %s: cannot start (%d)\n", arg, pid);
        else if (nsk_run("/proc/boot/pdebug", pid, port) < 0) {
            printf("debug: cannot start /proc/boot/pdebug\n");
            nsk_kill(pid);
        }
    } else if (!strcmp(line, "start") && *arg) {
        /* The Pi 4's optional servers, with their register addresses. Not
         * when one is running already: init starts them, and on the Pi 5
         * those addresses are RAM. */
        if (!strcmp(arg, "fbdraw")) {           /* the screen: drawing for all programs, and the console text */
            int pid;
            if (fb_init(0) == 0) {
                fb_close();
                printf("start: fbdraw is running already\n");
            } else if ((pid = nsk_run_io("/proc/boot/nsk_fbdraw", 0, 0)) <= 0) {
                printf("start: fbdraw failed (%d)\n", pid);
            }
            return;
        }
        if (!strcmp(arg, "kbd") || !strcmp(arg, "kbd se")) {    /* a USB keyboard types on the console */
            int pid = nsk_run("/proc/boot/devu-kbd", arg[3] != 0, scripted);
            if (pid <= 0)
                printf("start: kbd failed (%d)\n", pid);
            return;
        }
        if (!strcmp(arg, "serusb")) {           /* USB serial devices (a GPS receiver): /dev/serusb1 */
            int fd = open("/dev/serusb1", O_RDONLY), pid;
            if (fd >= 0) {
                close(fd);
                printf("start: serusb is running already\n");
            } else if ((pid = nsk_run("/proc/boot/devc-serusb", 1, scripted)) <= 0) {
                printf("start: serusb failed (%d)\n", pid);
            }
            return;
        }
        if (!strcmp(arg, "usb") || !strcmp(arg, "i2c") || !strcmp(arg, "spi") || !strcmp(arg, "wittypi")) {
            start_rp1(arg);
            return;
        }
        int fd = !strcmp(arg, "board") ? open("/dev/board", O_RDONLY) : !strcmp(arg, "sd") ? open("/sd", O_RDONLY) : -1;
        if (fd >= 0) {
            close(fd);
            printf("start: %s is running already\n", arg);
            return;
        }
        int pid = !strcmp(arg, "board") ? nsk_run_io("/proc/boot/board", 0xfe000000L, 0) :
                  !strcmp(arg, "sd") ? nsk_run_io("/proc/boot/devb-sdmmc", 0xfe340000L, 0) :
                  !strcmp(arg, "tunnel") ? nsk_run("/proc/boot/relay", 0, 0) : -EINVAL;
        if (pid > 0)
            printf("started pid %d\n", pid);
        else
            printf(pid == -EINVAL ? "usage: start usb (Pi 4, Pi 5), start i2c | spi | wittypi | serusb | kbd [se] (Pi 5), start fbdraw, start board | sd | tunnel (Pi 4)\n" :
                   "start: failed (%d)\n", pid);
    } else if ((!strcmp(line, "run") || !strcmp(line, "runio")) && *arg) {
        /* run <file> [arg0 [arg1]]; runio gives the program I/O privilege */
        char *rest = strchr(arg, ' ');
        const char *words = "";             /* numbers for the program's two arguments, or words for its command line */
        long a0 = 0, a1 = 0;
        if (rest) {
            *rest++ = 0;
            words = rest;
            a0 = strtol(rest, &rest, 0);
            a1 = strtol(rest, 0, 0);
        }
        int pid = launch_args(arg, a0, a1, line[3] ? NSK_RUN_IO : 0, words);   /* on our terminal */
        if (pid > 0)
            printf("started pid %d\n", pid);
        else
            printf("run: %s: %s (%d)\n", arg, pid == -ENOENT ? "not found" :
                   pid == -ENOEXEC ? "not an aarch64 ELF executable" : "failed", pid);
    } else if (!strcmp(line, "net_run")) {
        /* net_run --container <model.tflite> ...: run a TensorFlow Lite model (use net_run) */
        /* --use_npu: the NPU's driver is part of the program, which then needs I/O privilege */
        int pid = launch_args("net_run", 0, 0, strstr(arg, "--use_npu") ? NSK_RUN_IO : 0, arg);
        if (pid <= 0)
            printf("net_run: cannot start /proc/boot/net_run (%d)\n", pid);
    } else if (!strcmp(line, "detect")) {
        /* detect [--frames n] ...: people in a USB camera's pictures (use detect); I/O privilege for the NPU */
        int pid = launch_args("detect", 0, 0, NSK_RUN_IO, arg);
        if (pid <= 0)
            printf("detect: cannot start /proc/boot/detect (%d)\n", pid);
    } else if (!strcmp(line, "trace")) {
        /* trace start | live | trigger ... | snap | serve: the kernel's event trace (use trace) */
        /* "trace run <program>" starts the program itself, so it gets the privilege we would give */
        int pid = launch_args("trace", 0, 0, !strncmp(arg, "run ", 4) ? NSK_RUN_IO : 0, arg);
        if (pid <= 0)
            printf("trace: cannot start /proc/boot/trace (%d)\n", pid);
    } else if (!strcmp(line, "skeleton")) {
        /* skeleton [--frames n] ...: people and their skeletons in a USB camera's pictures (use skeleton) */
        int pid = launch_args("skeleton", 0, 0, 0, arg);
        if (pid <= 0)
            printf("skeleton: cannot start /proc/boot/skeleton (%d)\n", pid);
    } else if (!strcmp(line, "santa")) {
        /* santa [--frames n] ...: a red hat on everybody in a USB camera's pictures (use santa) */
        int pid = launch_args("santa", 0, 0, 0, arg);
        if (pid <= 0)
            printf("santa: cannot start /proc/boot/santa (%d)\n", pid);
    } else if (!strcmp(line, "fb")) {
        fb_command(arg);
    } else if (!strcmp(line, "use") && *arg) {
        use(arg);
    } else if (!strcmp(line, "jtag")) {
        long op = !*arg ? 0 : !strcmp(arg, "on") ? 1 : !strcmp(arg, "off") ? 2 :
                  !strcmp(arg, "show") || !strcmp(arg, "-show") ? 3 : -1;
        int pid = op < 0 ? -EINVAL : launch("/proc/boot/jtag", op, 0, NSK_RUN_IO);
        if (pid < 0)
            printf(op < 0 ? "usage: jtag [on|off|show]\n" : "jtag: cannot start (%d)\n", pid);
    } else if (!strcmp(line, "gpio")) {
        /* gpio [show] [jtag|uart|i2c|spi|pwm|pcm|<n>...]: the 40-pin header (use gpio) */
        int pid = launch_args("gpio", 0, 0, NSK_RUN_IO, arg);
        if (pid <= 0)
            printf("gpio: cannot start /proc/boot/gpio (%d)\n", pid);
    } else if (!strcmp(line, "ip") || !strcmp(line, "ifconfig")) {
        if (*arg)
            ip_set(arg);
        else
            ip_cmd();
    } else if (!strcmp(line, "free")) {
        free_cmd();
    } else if (!strcmp(line, "dmesg")) {
        dmesg(arg);
    } else if (!strcmp(line, "sum") && *arg) {
        sum(arg);
    } else if (!strcmp(line, "nc")) {
        nc(arg);
    } else if (!strcmp(line, "relay")) {
        char *second = strchr(arg, ' ');
        long a = 0, b = 0;
        if (second) {
            *second++ = 0;
            a = endpoint(arg);
            b = endpoint(second);
        }
        if (!a || !b)
            printf("usage: relay <end> <end>, each L:<port> (listen) or <address>:<port> (connect),\n"
                   "       e.g. relay L:8022 192.168.1.10:22\n");
        else if (nsk_run("/proc/boot/relay", a, b) < 0)
            printf("relay: cannot start /proc/boot/relay\n");
    } else if (!strcmp(line, "sendfile")) {
        send_file(arg);
    } else if (!strcmp(line, "recv")) {
        recv_file(arg);
    } else if (!strcmp(line, "cp")) {
        cp(arg);
    } else if (!strcmp(line, "mv")) {
        mv(arg);
    } else if (!strcmp(line, "mkdir") && *arg) {
        if (mkdir(arg, 0755) < 0)
            printf("mkdir: %s: failed (error %d)\n", arg, errno);
    } else if (!strcmp(line, "rm") && *arg) {
        if (unlink(arg) < 0)
            printf("rm: %s: failed (error %d)\n", arg, errno);
    } else if (!strcmp(line, "slay") && *arg) {
        slay(arg);
    } else if (!strcmp(line, "usb")) {
        usb(arg);
    } else if (!strcmp(line, "i2c")) {
        i2c(arg);
    } else if (!strcmp(line, "spi")) {
        spi(arg);
    } else if (!strcmp(line, "wifi")) {
        wifi(arg);
    } else if (!strcmp(line, "sync")) {
        sync();
    } else if (!strcmp(line, "reboot") || !strcmp(line, "shutdown")) {
        /* optional argument "tryboot" (or "0 tryboot"): the next start uses tryboot.txt, once */
        char cmd[48];
        snprintf(cmd, sizeof(cmd), *arg ? "%s %s" : "%s", line, arg);
        sync();                                     /* files on the card */
        printf(line[0] == 'r' ? "rebooting%s\n" : "shutting down: unplug when the green LED is off%s\n",
               strstr(arg, "tryboot") ? " (tryboot: tryboot.txt, once)" : "");
        usleep(100000);                             /* let the line out */
        int fd = open("/dev/board", O_WRONLY);
        if (fd >= 0) {
            close(fd);
            board(cmd);
        } else if (nsk_power(line[0] == 's') == -ENOSYS) {      /* no board server: the firmware (PSCI) */
            printf("%s: this board cannot do it\n", line);
        }
    } else if (!strcmp(line, "clock") && !*arg) {
        clock_show();
    } else if (!strcmp(line, "clock") && *arg) {
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "clock %s", arg);
        board(cmd);
    } else if (!strcmp(line, "fan") && *arg) {
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "fan %s", arg);
        board(cmd);
    } else if (!strcmp(line, "led") && *arg) {
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "led %s", arg);
        board(cmd);
    } else if (!strcmp(line, "send") || !strcmp(line, "bench")) {
        char reply[128] = "";
        int echo = nsk_path_open("/dev/echo");
        if (echo < 0) {
            printf("no /dev/echo\n");
        } else if (line[0] == 's') {
            long r = MsgSend(echo, arg, strlen(arg) + 1, reply, sizeof(reply));
            printf("reply (%ld): %s\n", r, reply);
        } else {
            uint64_t t0 = ClockTime();
            for (int i = 0; i < 1000; i++)
                MsgSend(echo, "x", 2, reply, sizeof(reply));
            printf("%lu ns per MsgSend round trip\n", (ClockTime() - t0) / 1000);
        }
        ConnectDetach(echo);
    } else if (!strcmp(line, "spin")) {
        char *rest;
        long prio = strtol(arg, &rest, 10), ms = strtol(rest, 0, 10);
        pthread_attr_t a = { 0 };
        pthread_t t;
        if (prio < 1 || prio > 255 || ms <= 0) {
            printf("usage: spin <prio 1-255> <ms>\n");
            return;
        }
        a.__param.sched_priority = (int)prio;
        a.__policy = SCHED_RR;
        a.__flags = PTHREAD_CREATE_DETACHED;        /* nobody waits for it */
        if (pthread_create(&t, &a, spinner, (void *)ms) == 0)
            printf("spinner thread %d at prio %ld for %ld ms\n", t, prio, ms);
    } else {
        printf("unknown command '%s', try help\n", line);
    }
}

int main(void)
{
    char line[256];

    if (__nsk_arg[0] == 2) {
        /* Started by init to run the boot scripts: the image's own, which is
         * the board's (boards/<board>.init.sh) and starts what that board has
         * by default, then the card's, for what this one board should do besides. The card's file server is started
         * just before this: wait for it a little. */
        pthread_setname_np(0, "init.sh");
        script("/etc/init.sh", 0);
        for (int i = 0; i < 50; i++) {
            int fd = open("/sd", O_RDONLY);
            if (fd >= 0) {
                close(fd);
                break;
            }
            usleep(100000);
        }
        script("/sd/etc/init.sh", 1);
        return 0;
    }
    pthread_setname_np(0, "sh");
    SchedSet(0, 0, SCHED_RR, 20);                   /* an interactive priority */
    cat("/etc/motd");
    help();

    for (;;) {
        printf("nsk# ");
        /* The terminal's driver does the echo and the editing; a read
         * returns one finished line. */
        long n = read(0, line, sizeof(line) - 1);
        if (n < 0)
            return 0;                               /* the terminal went away */
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
            n--;
        line[n] = 0;
        if (!strcmp(line, "exit")) {
            if (!__nsk_arg[0])
                return 0;
            printf("this is the console shell; it stays\n");
            continue;
        }
        run_line(line);
    }
}
