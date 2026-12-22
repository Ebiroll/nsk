#include "kernel.h"
#include "iomsg.h"
#include <string.h>

char *strchr(const char *s, int c)
{
    do {
        if (*s == (char)c) return (char *)s;
    } while (*s++);
    return 0;
}

enum node { CLOSED, FILE_NODE, SERIAL, DISCARD, ZERO, PANEL };
static const char *const devices[] = {
    [SERIAL] = "/dev/ser1", [DISCARD] = "/dev/null", [ZERO] = "/dev/zero",
#ifdef LCD_RESET
    [PANEL] = "/dev/lcd",
#endif
};

struct descriptor {
    enum node node;
    const uint8_t *data;
    unsigned left;
};
static struct descriptor files[MAX_CONNECTS];

struct request {
    union {
        struct _io_connect open;
        struct _io_read read;
        struct _io_write write;
    } hdr;
    char data[IO_WRITE_MAX];
};

static int open_node(struct descriptor *fd, const char *path)
{
    *fd = (struct descriptor){0};
    for (unsigned i = SERIAL; i < sizeof(devices)/sizeof(*devices); ++i)
        if (!strcmp(path, devices[i])) {
            fd->node = i;
            return 0;
        }
    struct ifs_entry e;
    if (ifs_lookup(path, &e) || !S_ISREG(e.mode))
        return -ENOENT;
    *fd = (struct descriptor){FILE_NODE, e.data, e.size};
    return 0;
}

/* Shared address space, but clients still open paths and send NSK I/O messages. */
static void *server(void *arg)
{
    struct request req;
    static const char zeros[IO_WRITE_MAX];
    for (;;) {
        struct _msg_info mi;
        int id = MsgReceive((int)arg, &req, sizeof(req), &mi);
        if (id <= 0) continue;
        int result = -EINVAL;
        const void *reply = 0;
        if (mi.coid < 1 || mi.coid > MAX_CONNECTS || mi.msglen < 2)
            goto done;
        struct descriptor *fd = &files[mi.coid - 1];
        if (req.hdr.open.type == _IO_CONNECT && mi.msglen > sizeof(struct _io_connect)) {
            const char *path = (const char *)&req + sizeof(req.hdr.open);
            unsigned len = req.hdr.open.path_len;
            if (len && len <= mi.msglen - sizeof(struct _io_connect) && !path[len-1])
                result = open_node(fd, path);
        } else if (req.hdr.open.type == _IO_CLOSE) {
            fd->node = CLOSED;
            result = 0;
        } else if (req.hdr.read.type == _IO_READ && mi.msglen >= sizeof(struct _io_read)) {
            unsigned n = req.hdr.read.nbytes;
            if (n > IO_WRITE_MAX) n = IO_WRITE_MAX;
            if (n > (unsigned)mi.dstmsglen) n = mi.dstmsglen;
            if (fd->node == FILE_NODE) {
                if (n > fd->left) n = fd->left;
                reply = fd->data;
                fd->data += n;
                fd->left -= n;
                result = n;
            } else if (fd->node == SERIAL) {
                result = 0;
                while ((unsigned)result < n) {
                    int c = rv_uart_read();
                    if (c < 0) break;
                    req.data[result++] = c;
                }
                reply = req.data;
            } else if (fd->node == ZERO) {
                reply = zeros;
                result = n;
            } else if (fd->node == DISCARD)
                result = 0;
        } else if (req.hdr.write.type == _IO_WRITE && mi.msglen >= sizeof(struct _io_write)) {
            unsigned n = req.hdr.write.nbytes;
            if (n > mi.msglen - sizeof(struct _io_write)) goto done;
            if (fd->node == SERIAL) {
                for (unsigned i = 0; i < n; ++i) uart_putc(req.data[i]);
                result = n;
            } else if (fd->node == DISCARD || fd->node == ZERO)
                result = n;
            else if (fd->node == PANEL && req.hdr.write.xtype == 1 && n == 2) {
                unsigned rgb = (uint8_t)req.data[0] | ((uint8_t)req.data[1] << 8);
                result = panel_draw(rgb, 0, 0) ? -EIO : 2;
            } else if (fd->node == PANEL && req.hdr.write.xtype == 2 && n == 5 * sizeof(uint16_t)) {
                uint16_t v[5];                  /* a line: both ends and its colour */
                memcpy(v, req.data, sizeof(v));
                result = panel_line(v[0], v[1], v[2], v[3], v[4]);
                if (!result) result = n;
            } else if (fd->node == PANEL)
                result = panel_draw(0x0884, req.data, n) ? -EIO : (int)n;
        }
done:
        MsgReply(id, result, reply, reply ? result : 0);
    }
}

int services_start(void)
{
    int ch = ChannelCreate(0);
    if (ch < 1 || nsk_path_attach("/", ch) < 0) return -1;
    for (unsigned i = SERIAL; i < sizeof(devices)/sizeof(*devices); ++i)
        if (nsk_path_attach(devices[i], ch) < 0) return -1;
    int tid = ThreadCreate(0, server, (void *)ch, 0);
    if (tid < 1) return -1;
    pthread_setname_np(tid, "io-ifs");
#ifdef MIC_DIN
    if (mic_start()) return -1;
#endif
#ifdef CAM_DATA
    if (camera_start()) return -1;
#endif
    return 0;
}

int io_open(const char *path)
{
    struct request q = {0};
    unsigned size = strlen(path) + 1;
    if (size >= NAME_LEN) return -EINVAL;
    int coid = nsk_path_open(path);
    if (coid < 0) return coid;
    q.hdr.open.type = _IO_CONNECT;
    q.hdr.open.path_len = size;
    memcpy((char *)&q + sizeof(q.hdr.open), path, size);
    int rc = MsgSend(coid, &q, sizeof(q.hdr.open) + size, 0, 0);
    if (rc < 0) ConnectDetach(coid);
    return rc < 0 ? rc : coid;
}

int io_read(int coid, void *data, unsigned len)
{
    struct _io_read q = {_IO_READ, sizeof(q), len};
    return MsgSend(coid, &q, sizeof(q), data, len);
}

int io_close(int coid)
{
    struct _io_close close = { .type = _IO_CLOSE };
    int rc = MsgSend(coid, &close, sizeof(close), 0, 0);
    ConnectDetach(coid);
    return rc;
}

static int file_io(const char *path, const void *data, unsigned len, unsigned xtype)
{
    struct request q = {0};
    if (len > sizeof(q.data)) return -EINVAL;
    int coid = io_open(path);
    if (coid < 0) return coid;
    int rc;
    if (data) {
        q.hdr.write = (struct _io_write){_IO_WRITE, sizeof(q.hdr.write), len, xtype};
        memcpy(q.data, data, len);
        rc = MsgSend(coid, &q, sizeof(q.hdr.write) + len, 0, 0);
    } else {
        do {
            rc = io_read(coid, q.data, sizeof(q.data));
            for (int i = 0; i < rc; ++i) uart_putc(q.data[i]);
        } while (rc > 0 && strcmp(path, "/dev/zero"));
    }
    io_close(coid);
    return rc;
}

static int echo_started;                /* /dev/echo is there: see echo_start() */

static void list(const char *path)
{
    if (!strcmp(path, "/dev") || !strcmp(path, "/dev/")) {
        for (unsigned i = SERIAL; i < sizeof(devices)/sizeof(*devices); ++i)
            kprintf("%s\n", devices[i]);
        if (echo_started) kprintf("/dev/echo\n");
#ifdef MIC_DIN
        kprintf("/dev/mic\n");
#endif
#ifdef CAM_DATA
        kprintf("/dev/camera\n");
#endif
        return;
    }
    while (*path == '/') ++path;
    size_t n = strlen(path);
    while (n && path[n-1] == '/') --n;
    if (!n) {
        kprintf("dev/\n");
#ifdef SD_SLOT0
        kprintf("sd/\n");
#endif
    }
    struct ifs_entry entry;
    uint32_t pos = 0;
    while (ifs_next(&pos, &entry)) {
        const char *s = entry.path;
        if (n && (strncmp(s, path, n) || s[n] != '/')) continue;
        s += n ? n + 1 : 0;
        if (*s && !strchr(s, '/')) kprintf("%s%s\n", s, S_ISDIR(entry.mode) ? "/" : "");
    }
}

static char *split(char *line)
{
    char *p = strchr(line, ' ');
    if (!p) return line + strlen(line);
    *p++ = 0;
    while (*p == ' ') ++p;
    return p;
}

#ifdef MIC_DIN
/* An optional count from 1 to max. */
static int number(const char *arg, int max)
{
    const char *end;
    if (!*arg) return 1;
    long value = strlen(arg) <= 5 ? strtol_simple(arg, &end) : -1;
    return value < 1 || value > max || *end ? -EINVAL : (int)value;
}
#endif

/* run [program [arguments] [&]], debug [-t serial|tcp[:port]] [program [arguments]] */
static int program_command(const char *op, const char *name, const char *args)
{
    char full[CMDLINE_LEN];
    int debug = *op == 'd';
    if (!*name && !debug) {
        program_list();
        return 0;
    }
    int n = ksnprintf(full, sizeof(full), "%s%s%s", name, *args ? " " : "", args);
    if (debug) return debug_command(full);
    int background = n > 2 && full[n-1] == '&' && full[n-2] == ' ';
    if (background) full[n-2] = 0;
    int pid = program_start(full, 0);
    return pid < 0 || background ? pid : program_wait(pid);
}

/* The message test of the other boards: a server at /dev/echo that answers
 * a message with its text in capitals. The first "send" or "bench" starts
 * it, so that its stack costs nothing until then. */

static void *echo_server(void *arg)
{
    char buf[128];
    for (;;) {
        int id = MsgReceive((int)arg, buf, sizeof(buf) - 1, 0);
        if (id <= 0) continue;                  /* pulses are ignored */
        buf[sizeof(buf) - 1] = 0;
        unsigned n = strlen(buf);
        for (unsigned i = 0; i < n; ++i)
            if (buf[i] >= 'a' && buf[i] <= 'z') buf[i] -= 32;
        MsgReply(id, n, buf, n + 1);
    }
    return 0;
}

static int echo_start(void)
{
    if (echo_started) return 0;
    int ch = ChannelCreate(0);
    if (ch < 1) return -EAGAIN;
    struct _thread_attr attr = { .__stacksize = 4096, .__param.sched_priority = 15 };
    int tid = ThreadCreate(0, echo_server, (void *)ch, &attr);
    if (tid < 1 || nsk_path_attach("/dev/echo", ch) < 0) return -EAGAIN;
    pthread_setname_np(tid, "echo-server");
    echo_started = 1;
    return 0;
}

/* What "use" prints: the forms of a command, then examples. */
static const struct { const char *name, *text; } usage[] = {
    { "ls", "ls [path]                    the files of the image, the devices%s\n"
            "  ls /   ls /dev   ls /proc/boot   ls /etc\n" },
    { "cat", "cat <path>                   print a file, or what a device gives\n"
             "  cat /etc/motd   cat /etc/init.sh   cat /dev/ser1\n" },
    { "echo", "echo <text>                  print the text\n" },
    { "write", "write <path> <text>          send the text to a device%s\n"
               "  write /dev/ser1 hello        to the console\n"
#ifdef LCD_RESET
               "  write /dev/lcd Hello         on the screen, in place of the text there (see fill, line)\n"
#endif
#ifdef SD_SLOT0
               "  write /sd/note.txt hello     a file on the card, made new\n"
#endif
               "  write /dev/null gone         nowhere\n" },
    { "run", "run                          list the programs\n"
             "run <program> [arguments]    run one and wait; Ctrl-C ends it\n"
             "run <program> [arguments] &  run it in the background (see ps, slay)\n"
             "  run demo   run threads   run demo spin &\n" },
    { "slay", "slay [name|pid]              end the running program\n"
              "  slay   slay demo   slay 3\n" },
    { "ps", "ps                           the threads, their state and CPU time, and the names of the servers\n" },
    { "free", "free                         the heap, and the free on-chip memory and PSRAM\n" },
    { "uptime", "uptime                       the time since the start\n" },
    { "send", "send <text>                  MsgSend the text to the echo server; it answers in capitals\n"
              "  send hello\n" },
    { "bench", "bench                        1000 message round trips to the echo server, and the time of one\n" },
    { "accel", "accel                        the arithmetic checks of the accelerator worker on CPU1\n" },
    { "debug", "debug <program> [arguments]  start it stopped, for gdb\n"
               "debug                        stop the running program, for gdb\n"
               "debug -t serial|tcp[:port]   where gdb connects; debug -t shows it\n"
               "  debug demo   debug -t tcp   debug -t tcp:3333\n" },
    { "trace", "trace <command>              instruction traces; trace help lists the commands\n"
               "  trace start   trace on-enter 0x50000006   trace stop   trace status\n" },
#ifdef LCD_RESET
    { "fill", "fill <rgb565>                the screen in one colour, without text and lines\n"
              "  fill 0   fill 63488 (red)   fill 2016 (green)   fill 31 (blue)\n" },
    { "line", "line <x0> <y0> <x1> <y1> [rgb565]   a line on the screen, 0 to 479, white without a colour\n"
              "  line 0 0 479 479   line 24 48 455 48 2016\n" },
#endif
#ifdef MIC_DIN
    { "mic", "mic [seconds]                record, and print samples, peak and RMS: 1 to 60, 1 without a number\n" },
#endif
#if defined(MIC_DIN) && defined(NSK_TFLM)
    { "speech", "speech [seconds]             listen for yes and no: 10 without a number\n" },
#endif
#ifdef CAM_DATA
    { "camera", "camera [frames]              capture frames, show them on the screen and print the brightness range\n" },
#endif
#ifdef NSK_TFLM
    { "digits", "digits                       the digit classifier on its test pictures\n" },
#endif
#ifdef ESP32SIM_RAW_PSRAM
    { "wifi", "wifi <name>                  join the simulator's open network of that name\n" },
#elif defined(NSK_WIFI)
    { "wifi", "wifi                         state, network and address\n"
              "wifi scan                    the networks in range\n"
              "wifi join <name> [passphrase]   join one; a name with spaces in quotes\n"
              "wifi leave\n"
              "  wifi join myssid mypassword   wifi join \"My network\"\n" },
#endif
    { "use", "use [command]                how to type a command; without one, all of them\n"
             "  use write   use run\n" },
};

static void use(const char *name)
{
    const char *sd =
#ifdef SD_SLOT0
        " and the card (/sd)";
#else
        "";
#endif
    int found = 0;
    for (unsigned i = 0; i < sizeof(usage)/sizeof(*usage); ++i) {
        if (*name && strcmp(name, usage[i].name)) continue;
        found = 1;
        if (*name) {
            kprintf(usage[i].text, sd);
            continue;
        }
        const char *s = usage[i].text;              /* all of them: the first form of each */
        while (*s && *s != '\n') {
            if (s[0] == '%' && s[1] == 's') {
                kprintf("%s", sd);
                ++s;
            } else uart_putc(*s);
            ++s;
        }
        uart_putc('\n');
    }
    if (!found) kprintf("use: no command %s (use lists them)\n", name);
    else if (!*name) kprintf("use <command> shows all its forms, with examples\n");
}

void shell_command(char *line)
{
    char *arg = split(line);
    char *text = split(arg);
    int rc = 0;
    /* ps and slay are the names on the other boards; threads and kill were the names here before. */
    if (!strcmp(line, "ps") || !strcmp(line, "threads")) DebugThreads();
#ifdef NSK_TFLM
    else if (!strcmp(line, "digits")) rc = accel_digits();
#endif
    else if (!strcmp(line, "accel")) rc = accel_test();
#ifdef ESP32SIM_RAW_PSRAM
    else if (!strcmp(line, "wifi")) rc = wifi_join(arg);
#elif defined(NSK_WIFI)
    else if (!strcmp(line, "wifi")) rc = wifi_command(arg, text);
#endif
    else if (!strcmp(line, "uptime")) kprintf("uptime %llu ms\n", ClockTime()/1000000);
    else if (!strcmp(line, "free")) {
        uint64_t flags = irq_save();
        kernel_lock();
        size_t free = kheap_free(), total = kheap_size(), internal = kheap_internal_free();
        kernel_unlock();
        irq_restore(flags);
        kprintf("heap %u free / %u bytes, IFS %u bytes\n", free, total, ifs_size());
        kprintf("free SRAM %u bytes, PSRAM %u bytes\n", internal, free-internal);
    } else if ((!strcmp(line, "ls") || !strcmp(line, "cat") || !strcmp(line, "write")) &&
               !strncmp(arg, "/sd", 3) && (!arg[3] || arg[3] == '/'))
        rc = sd_command(line, arg+3, text);
    else if (!strcmp(line, "ls")) list(arg);
    else if (!strcmp(line, "cat")) rc = file_io(arg, 0, 0, 0);
    else if (!strcmp(line, "write")) rc = file_io(arg, text, strlen(text), 0);
    else if (!strcmp(line, "run") || !strcmp(line, "debug")) rc = program_command(line, arg, text);
    else if (!strcmp(line, "trace")) {
        char full[CMDLINE_LEN];
        ksnprintf(full, sizeof(full), "%s%s%s", arg, *text ? " " : "", text);
        rc = debug_trace(full);
    }
    else if (!strcmp(line, "slay") || !strcmp(line, "kill")) {
        int pid = program_named(arg);
        if (pid) rc = nsk_kill(pid);
        else if (*arg) kprintf("slay: no program '%s' is running (see ps)\n", arg);
        else kprintf("slay: no program is running\n");
    }
    else if (!strcmp(line, "echo")) kprintf("%s%s%s\n", arg, *text ? " " : "", text);
    else if (!strcmp(line, "use") || !strcmp(line, "help")) use(arg);
    else if (!strcmp(line, "send") || !strcmp(line, "bench")) {
        char reply[128] = "";
        int echo = echo_start();
        if (!echo) echo = nsk_path_open("/dev/echo");
        if (echo < 0) rc = echo;
        else if (*line == 's') {
            char full[CMDLINE_LEN];
            ksnprintf(full, sizeof(full), "%s%s%s", arg, *text ? " " : "", text);
            long r = MsgSend(echo, full, strlen(full) + 1, reply, sizeof(reply));
            kprintf("reply (%ld): %s\n", r, reply);
        } else {
            uint64_t t0 = ClockTime();
            for (int i = 0; i < 1000; ++i) MsgSend(echo, "x", 2, reply, sizeof(reply));
            kprintf("%llu ns per MsgSend round trip\n", (ClockTime() - t0) / 1000);
        }
        if (echo > 0) ConnectDetach(echo);
    }
#ifdef MIC_DIN
    else if (!strcmp(line, "mic")) {
        rc = number(arg, 60);
        if (rc > 0) rc = mic_command(rc);
    }
#endif
#if defined(MIC_DIN) && defined(NSK_TFLM)
    else if (!strcmp(line, "speech")) {
        rc = number(arg, 3600);
        if (rc > 0) rc = speech_command(*arg ? rc : 10);
    }
#endif
#ifdef CAM_DATA
    else if (!strcmp(line, "camera")) {
        rc = number(arg, 1000);
        if (rc > 0) rc = camera_command(rc);
    }
#endif
#ifdef LCD_RESET
    else if (!strcmp(line, "line")) {       /* line <x0> <y0> <x1> <y1> [rgb565]: 0 to 479, white */
        uint16_t v[5] = {0, 0, 0, 0, 0xffff};
        int n = 0;
        for (char *word = arg, *rest = text; *word && n >= 0; ) {
            const char *end;
            long value = strlen(word) <= 5 ? strtol_simple(word, &end) : -1;
            if (n == 5 || value < 0 || value > (n < 4 ? 479 : 65535) || *end) n = -1;
            else v[n++] = value;
            word = rest;
            rest = split(rest);
        }
        rc = n < 4 ? -EINVAL : file_io("/dev/lcd", v, sizeof(v), 2);
    }
    else if (!strcmp(line, "fill")) {
        const char *end;
        long value = strlen(arg) <= 5 ? strtol_simple(arg, &end) : -1;
        if (!*arg || value < 0 || value > 65535 || *end) rc = -EINVAL;
        else {
            uint16_t rgb = value;
            rc = file_io("/dev/lcd", &rgb, sizeof(rgb), 1);
        }
    }
#endif
    else kprintf("commands: ls cat echo write accel free ps uptime run debug trace slay send bench use"
#ifdef LCD_RESET
                 " fill line"
#endif
#ifdef MIC_DIN
                 " mic"
#endif
#ifdef CAM_DATA
                 " camera"
#endif
#ifdef NSK_TFLM
                 " digits"
#ifdef MIC_DIN
                 " speech"
#endif
#endif
#if defined(ESP32SIM_RAW_PSRAM) || defined(NSK_WIFI)
                 " wifi"
#endif
                 "\n");
    if (rc < 0) kprintf("error %d\n", rc);
}
