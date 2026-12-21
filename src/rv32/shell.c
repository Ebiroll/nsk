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

static void list(const char *path)
{
    if (!strcmp(path, "/dev") || !strcmp(path, "/dev/")) {
        for (unsigned i = SERIAL; i < sizeof(devices)/sizeof(*devices); ++i)
            kprintf("%s\n", devices[i]);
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

void shell_command(char *line)
{
    char *arg = split(line);
    char *text = split(arg);
    int rc = 0;
    if (!strcmp(line, "threads")) DebugThreads();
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
    else if (!strcmp(line, "kill")) {
        int pid = program_running();
        rc = pid ? nsk_kill(pid) : -ESRCH;
    }
    else if (!strcmp(line, "echo")) kprintf("%s%s%s\n", arg, *text ? " " : "", text);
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
    else kprintf("commands: ls cat echo write accel free threads uptime run debug trace kill help"
#ifdef LCD_RESET
                 " fill"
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
