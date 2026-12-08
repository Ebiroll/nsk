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
#include <nsk.h>
#include <dirent.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/stat.h>
#include "nskinfo.h"
#include "sockmsg.h"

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
static int launch(const char *path, long a0, long a1, int flags)
{
    struct stat st;
    if (!strncmp(path, "/proc/boot/", 11) || stat(path, &st) < 0 || !S_ISREG(st.st_mode))
        return nsk_run_on(path, a0, a1, flags, 0);
    if (st.st_size < 64 || st.st_size > (2 << 20))
        return -ENOEXEC;
    char *image = malloc((size_t)st.st_size);
    int fd = open(path, O_RDONLY), pid = -ENOMEM;
    long got = 0, n;
    if (image && fd >= 0) {
        while (got < st.st_size && (n = read(fd, image + got, (size_t)(st.st_size - got))) > 0)
            got += n;
        struct nsk_run_image r = { image, (size_t)got, path, a0, a1, flags };
        pid = got == st.st_size ? nsk_run_image(&r) : -EIO;
    }
    if (fd >= 0)
        close(fd);
    free(image);
    return pid;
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

/* ip: the network interfaces, as io-net sees them. */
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
        "  jtag [on|off]       the CPU debug port (SWD/JTAG): state, pins, how to switch it on",
        "  ls [dir]            list a directory, e.g. ls /proc/boot",
        "  cat <file>          print a file",
        "  run <file> [a0 [a1]]  run a program, e.g. run /proc/boot/hello or run /sd/myprog",
        "                      (runio: with I/O privilege, as a driver)",
        "  debug <file> [port] run a program under a gdb server (port 2345): see its message",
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
        "  clock <MHz>         Pi 4/5: the cores' frequency, e.g. 1500 or 600; cat /dev/board shows it",
        "  fan <0-255>|auto    Pi 5: the fan at a fixed speed (0 off, 255 full), or by temperature",
        "  send <text>         MsgSend text to the echo server",
        "  bench               1000 message round trips",
        "  spin <prio> <ms>    busy thread (above prio 20 it starves this shell for a while)",
        "  uptime, help, exit",
    };
    for (unsigned i = 0; i < sizeof(text) / sizeof(text[0]); i++)
        puts(text[i]);                              /* one printf holds 255 characters */
}

static void run_line(char *line)
{
    while (*line == ' ') line++;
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
    } else if (!strcmp(line, "uptime")) {
        uint64_t ns = ClockTime();
        printf("up %lu.%03lu s\n", ns / 1000000000UL, (ns / 1000000UL) % 1000);
    } else if (!strcmp(line, "debug") && *arg) {
        /* debug <file> [port]: start it stopped, and a gdb server for it */
        char *rest = strchr(arg, ' ');
        long port = 0;
        if (rest) {
            *rest++ = 0;
            port = strtol(rest, 0, 0);
        }
        int pid = launch(arg, 0, 0, NSK_RUN_STOPPED);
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
            printf(pid == -EINVAL ? "usage: start board | start sd | start tunnel\n" :
                   "start: failed (%d)\n", pid);
    } else if ((!strcmp(line, "run") || !strcmp(line, "runio")) && *arg) {
        /* run <file> [arg0 [arg1]]; runio gives the program I/O privilege */
        char *rest = strchr(arg, ' ');
        long a0 = 0, a1 = 0;
        if (rest) {
            *rest++ = 0;
            a0 = strtol(rest, &rest, 0);
            a1 = strtol(rest, 0, 0);
        }
        int pid = launch(arg, a0, a1, line[3] ? NSK_RUN_IO : 0);           /* on our terminal */
        if (pid > 0)
            printf("started pid %d\n", pid);
        else
            printf("run: %s: %s (%d)\n", arg, pid == -ENOENT ? "not found" :
                   pid == -ENOEXEC ? "not an aarch64 ELF executable" : "failed", pid);
    } else if (!strcmp(line, "jtag")) {
        long op = !*arg ? 0 : !strcmp(arg, "on") ? 1 : !strcmp(arg, "off") ? 2 : -1;
        int pid = op < 0 ? -EINVAL : launch("/proc/boot/jtag", op, 0, NSK_RUN_IO);
        if (pid < 0)
            printf(op < 0 ? "usage: jtag [on|off]\n" : "jtag: cannot start (%d)\n", pid);
    } else if (!strcmp(line, "ip") || !strcmp(line, "ifconfig")) {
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
