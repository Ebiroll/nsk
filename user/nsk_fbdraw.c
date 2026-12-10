/*
 * nsk_fbdraw: the process that owns the screen (the Raspberry Pi's HDMI
 * output, through the firmware's framebuffer). Programs do not map the
 * screen themselves, as the QNX program this comes from did, where one
 * program had it and no other could: they send drawing requests here
 * (fbdraw.h: drawRect(), drawString(), drawGreyscaleImage() ...), to the
 * name /dev/fbdraw, and any number of them can draw at the same time.
 *
 * nsk_fbdraw is also the console on the screen: a thread follows the system
 * log, which holds what the kernel prints and all output of the serial
 * console, and shows it as scrolling text. Started late in the boot, it
 * shows the boot messages from the beginning all the same: the log has
 * them. The console has the whole screen until a program asks for it to be
 * kept to some lines at the bottom (fb_console()), or to go.
 *
 * It asks the board server for the framebuffer ("fb <width> <height>"
 * written to /dev/board: the mailbox to the firmware is the board
 * server's), maps it, and draws. It needs I/O privilege for the mapping.
 */
#ifdef __USAGE
%C - the screen (HDMI): draws for all programs, and shows the console text

runio %C [<width> * 65536 + <height> [scale]]    default 1920 x 1080; console characters 8 x 8 times scale (2)
  scale + 0x1000: ask for 16 bits a pixel instead of 32 (the firmware decides: the Pi 5 gives 16 either way)
Registers /dev/fbdraw. The shell's "start fbdraw" does the same; "fb" draws and sets the console's place.
Needs the board server (Raspberry Pi 4 and 5).
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <nsk.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "iomsg.h"
#include "fbmsg.h"
#include "fbfont.h"

static const uint32_t vgapal[16] = {
    0x000000, 0x0000AA, 0x00AA00, 0x00AAAA, 0xAA0000, 0xAA00AA, 0xAA5500, 0xAAAAAA,
    0x555555, 0x5555FF, 0x55FF55, 0x55FFFF, 0xFF5555, 0xFF55FF, 0xFFFF55, 0xFFFFFF
};

static uint8_t *fb;
static int width, height, pitch, bytespp;
static pthread_mutex_t lock;            /* the screen and the console's state */

/* ---- pixels ---- */

static uint32_t native(uint32_t rgb)    /* a colour as the framebuffer holds it */
{
    if (bytespp == 4)
        return rgb & 0xffffff;
    return ((rgb >> 19) & 0x1f) << 11 | ((rgb >> 10) & 0x3f) << 5 | ((rgb >> 3) & 0x1f);
}

static uint32_t colour(uint32_t c)      /* of a request: palette number, or FB_RGB() */
{
    return native(c & 0x01000000u ? c : vgapal[c & 15]);
}

static inline void put(int x, int y, uint32_t v)
{
    if (x < 0 || x >= width || y < 0 || y >= height)
        return;
    uint8_t *p = fb + (size_t)y * (size_t)pitch + (size_t)x * (size_t)bytespp;
    if (bytespp == 4)
        *(uint32_t *)(void *)p = v;
    else
        *(uint16_t *)(void *)p = (uint16_t)v;
}

static void span(int x1, int x2, int y, uint32_t v)     /* x1..x2 inclusive */
{
    if (y < 0 || y >= height)
        return;
    if (x1 < 0) x1 = 0;
    if (x2 >= width) x2 = width - 1;
    uint8_t *p = fb + (size_t)y * (size_t)pitch + (size_t)x1 * (size_t)bytespp;
    if (bytespp == 4)
        for (uint32_t *q = (void *)p; x1 <= x2; x1++) *q++ = v;
    else
        for (uint16_t *q = (void *)p; x1 <= x2; x1++) *q++ = (uint16_t)v;
}

static void rect(int x1, int y1, int x2, int y2, uint32_t v, int fill)
{
    if (y1 < 0 && fill) y1 = 0;
    if (y2 >= height && fill) y2 = height - 1;
    if (fill) {
        for (int y = y1; y <= y2; y++)
            span(x1, x2, y, v);
        return;
    }
    span(x1, x2, y1, v);
    span(x1, x2, y2, v);
    if (y1 < 0) y1 = 0;
    if (y2 >= height) y2 = height - 1;
    for (int y = y1; y <= y2; y++) {
        put(x1, y, v);
        put(x2, y, v);
    }
}

static void line(int x1, int y1, int x2, int y2, uint32_t v)
{
    int dx = abs(x2 - x1), sx = x1 < x2 ? 1 : -1;
    int dy = -abs(y2 - y1), sy = y1 < y2 ? 1 : -1;
    int err = dx + dy;
    for (long steps = 0; steps < 100000; steps++) {     /* (a request may name any coordinates) */
        put(x1, y1, v);
        if (x1 == x2 && y1 == y2)
            break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x1 += sx; }
        if (e2 <= dx) { err += dx; y1 += sy; }
    }
}

static void circle(int x0, int y0, int radius, uint32_t v, int fill)
{
    int x = radius, y = 0, err = 0;
    if (radius < 0 || radius > 8192)
        return;
    while (x >= y) {
        if (fill) {
            span(x0 - y, x0 + y, y0 + x, v);
            span(x0 - x, x0 + x, y0 + y, v);
            span(x0 - x, x0 + x, y0 - y, v);
            span(x0 - y, x0 + y, y0 - x, v);
        }
        put(x0 - y, y0 + x, v); put(x0 + y, y0 + x, v);
        put(x0 - x, y0 + y, v); put(x0 + x, y0 + y, v);
        put(x0 - x, y0 - y, v); put(x0 + x, y0 - y, v);
        put(x0 - y, y0 - x, v); put(x0 + y, y0 - x, v);
        if (err <= 0) {
            y += 1;
            err += 2 * y + 1;
        }
        if (err > 0) {
            x -= 1;
            err -= 2 * x + 1;
        }
    }
}

/* One character, 8 x 8 times scale. bg < 0: only the set pixels are drawn. */
static void glyph(unsigned char ch, int x, int y, uint32_t fg, long bg, int scale)
{
    const unsigned char *g = fb_font[ch < FONT_NUMGLYPHS ? ch : 0];
    for (int i = 0; i < FONT_HEIGHT; i++)
        for (int j = 0; j < FONT_WIDTH; j++) {
            int on = g[i] >> j & 1;
            if (!on && bg < 0)
                continue;
            uint32_t v = on ? fg : (uint32_t)bg;
            if (scale == 1)
                put(x + j, y + i, v);
            else
                for (int k = 0; k < scale; k++)
                    span(x + j * scale, x + j * scale + scale - 1, y + i * scale + k, v);
        }
}

static void string(int x, int y, const char *s, unsigned len, uint32_t fg, int scale)
{
    int x0 = x;
    if (scale < 1) scale = 1;
    if (scale > 16) scale = 16;
    for (unsigned i = 0; i < len && s[i]; i++) {
        if (s[i] == '\r') {
            x = x0;
        } else if (s[i] == '\n') {
            x = x0;
            y += FONT_HEIGHT * scale;
        } else {
            glyph((unsigned char)s[i], x, y, fg, (long)native(0), scale);     /* on black, as the QNX code */
            x += FONT_WIDTH * scale;
        }
    }
}

static void grey(int x, int y, int w, int h, const uint8_t *data)
{
    for (int r = 0; r < h; r++) {
        int yy = y + r;
        if (yy < 0 || yy >= height)
            continue;
        const uint8_t *row = data + (size_t)r * (size_t)w;
        int from = x < 0 ? -x : 0, to = x + w > width ? width - x : w;
        uint8_t *p = fb + (size_t)yy * (size_t)pitch + (size_t)(x + from) * (size_t)bytespp;
        if (bytespp == 4) {
            uint32_t *q = (void *)p;
            for (int c = from; c < to; c++)
                *q++ = (uint32_t)row[c] * 0x010101u;
        } else {
            uint16_t *q = (void *)p;
            for (int c = from; c < to; c++)
                *q++ = (uint16_t)((row[c] >> 3) << 11 | (row[c] >> 2) << 5 | row[c] >> 3);
        }
    }
}

/* ---- the console: the system log as scrolling text ----------------------
 * A grid of characters, and what of it is on the screen now; after a batch
 * of text only the cells that changed are drawn again. */

#define MAX_COLS    256
#define MAX_ROWS    160

static char cells[MAX_ROWS][MAX_COLS], shown[MAX_ROWS][MAX_COLS];
static int con_scale = 2, con_rows, con_cols, con_top;         /* con_top: the first pixel row */
static int con_row, con_col, con_esc;
static volatile int con_restart;                                /* show the log again, from its start */

/* lines: FB_CONSOLE_FULL, 0 (off), or that many at the bottom */
static void console_place(int lines)
{
    int ch = FONT_HEIGHT * con_scale, all = height / ch;
    if (all > MAX_ROWS)
        all = MAX_ROWS;
    con_rows = lines < 0 || lines > all ? all : lines;
    con_cols = width / (FONT_WIDTH * con_scale);
    if (con_cols > MAX_COLS)
        con_cols = MAX_COLS;
    con_top = height - con_rows * ch;
    memset(cells, ' ', sizeof(cells));
    memset(shown, 0, sizeof(shown));                            /* (nothing is as it should be) */
    con_row = con_col = con_esc = 0;
    con_restart = 1;
}

static void console_newline(void)
{
    con_col = 0;
    if (con_row + 1 < con_rows) {
        con_row++;
        return;
    }
    memmove(cells[0], cells[1], (size_t)(con_rows - 1) * MAX_COLS);
    memset(cells[con_rows - 1], ' ', MAX_COLS);
}

static void console_text(const char *s, long n)
{
    if (!con_rows)
        return;
    for (long i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (con_esc) {                                          /* an escape sequence: not shown */
            if (con_esc == 1)
                con_esc = c == '[' ? 2 : 0;
            else if (c >= 0x40 && c <= 0x7e)
                con_esc = 0;
            continue;
        }
        if (c == 27) {
            con_esc = 1;
        } else if (c == '\n') {
            console_newline();
        } else if (c == '\r') {
            con_col = 0;
        } else if (c == '\b') {
            if (con_col)
                con_col--;
        } else if (c == '\t') {
            do {
                if (con_col >= con_cols)
                    console_newline();
                cells[con_row][con_col++] = ' ';
            } while (con_col & 7);
        } else if (c >= 32) {
            if (con_col >= con_cols)
                console_newline();
            cells[con_row][con_col++] = (char)(c < FONT_NUMGLYPHS ? c : '?');
        }
    }
}

static void console_paint(void)
{
    uint32_t fg = native(vgapal[7]), bg = native(0);
    int cw = FONT_WIDTH * con_scale, ch = FONT_HEIGHT * con_scale;
    for (int r = 0; r < con_rows; r++)
        for (int c = 0; c < con_cols; c++)
            if (shown[r][c] != cells[r][c]) {
                shown[r][c] = cells[r][c];
                glyph((unsigned char)cells[r][c], c * cw, con_top + r * ch, fg, (long)bg, con_scale);
            }
}

static void *console(void *arg)
{
    static char buf[8192];
    uint64_t pos = 0;
    (void)arg;
    pthread_setname_np(0, "fb-console");
    for (;;) {
        pthread_mutex_lock(&lock);
        if (con_restart) {
            con_restart = 0;
            pos = 0;
        }
        long n = con_rows ? nsk_log_read(&pos, buf, sizeof(buf)) : 0;
        if (n > 0) {
            console_text(buf, n);
            if (n < (long)sizeof(buf))                          /* (more to come: draw when it is all in) */
                console_paint();
        }
        pthread_mutex_unlock(&lock);
        if (n <= 0)
            usleep(30000);
    }
    return 0;
}

/* ---- the framebuffer, from the board server ---- */

static int get_framebuffer(unsigned w, unsigned h, unsigned bits)
{
    char line[400], *p;
    unsigned long addr = 0, size = 0, pt = 0, fw = 0, fh = 0;
    int fd = -1;

    for (int tries = 0; tries < 20 && (fd = open("/dev/board", O_RDWR)) < 0; tries++)
        usleep(100000);
    if (fd < 0) {
        printf("nsk_fbdraw: no board server (/dev/board): the screen is the Raspberry Pi firmware's\n");
        return -1;
    }
    int n = snprintf(line, sizeof(line), "fb %u %u %u\n", w, h, bits);
    long r = write(fd, line, (size_t)n);
    close(fd);
    if (r < 0) {
        printf("nsk_fbdraw: no screen: no framebuffer of %u x %u from the firmware (error %d)\n", w, h, errno);
        return -1;
    }
    fd = open("/dev/board", O_RDONLY);
    r = fd < 0 ? -1 : read(fd, line, sizeof(line) - 1);
    if (fd >= 0)
        close(fd);
    line[r > 0 ? r : 0] = 0;
    if ((p = strstr(line, ", fb "))) {
        addr = strtoul(p + 5, &p, 16);
        size = strtoul(p, &p, 10);
        pt = strtoul(p, &p, 10);
        fw = strtoul(p, &p, 10);
        fh = strtoul(p, &p, 10);
    }
    bytespp = fw ? (int)(pt / fw) : 0;      /* from the pitch: the Pi 5's firmware gives 16 bits and says 32 */
    if (!addr || !size || (bytespp != 2 && bytespp != 4)) {
        printf("nsk_fbdraw: no usable framebuffer (address %lx, %lu bytes, pitch %lu, %lu x %lu)\n",
               addr, size, pt, fw, fh);
        return -1;
    }
    width = (int)fw;
    height = (int)fh;
    pitch = (int)pt;
    if ((unsigned long)height * pt > size)
        height = (int)(size / pt);
    size_t len = (size + 4095) & ~(size_t)4095;
    fb = mmap_device_memory(0, len, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, addr & ~4095ul);
    if (fb == MAP_FAILED) {
        printf("nsk_fbdraw: cannot map the framebuffer at %lx (not started with runio?)\n", addr);
        return -1;
    }
    fb += addr & 4095;
    printf("nsk_fbdraw: screen %d x %d, %d bits a pixel, framebuffer at %lx (%lu bytes)\n", width, height,
           bytespp * 8, addr, size);
    return 0;
}

int main(void)
{
    unsigned w = (unsigned)(__nsk_arg[0] >> 16) & 0xffff, h = (unsigned)__nsk_arg[0] & 0xffff;

    pthread_setname_np(0, "nsk_fbdraw");
    if ((__nsk_arg[1] & 0xff) >= 1 && (__nsk_arg[1] & 0xff) <= 8)
        con_scale = (int)(__nsk_arg[1] & 0xff);
    if (get_framebuffer(w ? w : 1920, h ? h : 1080, (__nsk_arg[1] >> 8) == 16 ? 16 : 32))
        return 1;
    int chid = ChannelCreate(0);
    if (chid < 0 || nsk_path_attach(FB_NAME, chid) < 0) {
        printf("nsk_fbdraw: cannot register %s\n", FB_NAME);
        return 2;
    }
    rect(0, 0, width - 1, height - 1, native(0), 1);
    console_place(FB_CONSOLE_FULL);
    pthread_t th;
    pthread_create(&th, 0, console, 0);

    static union {
        uint16_t type;
        struct { struct _io_fb h; uint8_t data[FB_DATA_MAX + 1]; } fb;
        struct { struct _io_write h; char data[IO_WRITE_MAX]; } wr;
    } msg;
    struct _msg_info mi;

    for (;;) {
        int rcvid = MsgReceive(chid, &msg, sizeof(msg), &mi);
        if (rcvid < 0)
            return 3;
        if (rcvid == 0)
            continue;
        if (msg.type == _IO_WRITE && msg.wr.h.nbytes <= IO_WRITE_MAX) {     /* text for the console */
            pthread_mutex_lock(&lock);
            console_text(msg.wr.data, msg.wr.h.nbytes);
            console_paint();
            pthread_mutex_unlock(&lock);
            MsgReply(rcvid, msg.wr.h.nbytes, 0, 0);
            continue;
        }
        if (msg.type == _IO_STAT) {
            struct _io_stat_reply st = { S_IFCHR | 0666, 0, 0 };
            MsgReply(rcvid, 0, &st, sizeof(st));
            continue;
        }
        if (msg.type == _IO_CONNECT || msg.type == _IO_CLOSE) {
            MsgReply(rcvid, 0, 0, 0);
            continue;
        }
        struct _io_fb *m = &msg.fb.h;
        unsigned got = mi.msglen > (int)sizeof(*m) ? (unsigned)mi.msglen - sizeof(*m) : 0;
        if (msg.type != _IO_FB || mi.msglen < (int)sizeof(*m) || m->len > got || m->len > FB_DATA_MAX) {
            MsgError(rcvid, msg.type == _IO_FB ? EINVAL : ENOSYS);
            continue;
        }
        int e = 0;
        pthread_mutex_lock(&lock);
        switch (m->op) {
        case FB_OP_INFO: {
            struct fb_info info = { (uint32_t)width, (uint32_t)height, (uint32_t)bytespp * 8,
                                    (uint32_t)con_rows, (uint32_t)con_cols, (uint32_t)con_scale };
            pthread_mutex_unlock(&lock);
            MsgReply(rcvid, 0, &info, sizeof(info));
            continue;
        }
        case FB_OP_CLEAR:
            rect(0, 0, width - 1, height - 1, colour(m->color), 1);
            memset(cells, ' ', sizeof(cells));
            memset(shown, m->color & 0x01ffffff ? 0 : ' ', sizeof(shown));
            con_row = con_col = 0;
            break;
        case FB_OP_RECT:
            rect(m->x, m->y, m->x2, m->y2, colour(m->color), m->arg);
            break;
        case FB_OP_CIRCLE:
            circle(m->x, m->y, m->x2, colour(m->color), m->arg);
            break;
        case FB_OP_LINE:
            line(m->x, m->y, m->x2, m->y2, colour(m->color));
            break;
        case FB_OP_STRING:
            string(m->x, m->y, (const char *)msg.fb.data, m->len, colour(m->color), m->arg);
            break;
        case FB_OP_GREY:
            if (m->x2 <= 0 || m->y2 <= 0 || (uint64_t)m->x2 * (uint64_t)m->y2 > m->len)
                e = EINVAL;
            else
                grey(m->x, m->y, m->x2, m->y2, msg.fb.data);
            break;
        case FB_OP_CONSOLE:
            if (con_rows)                                       /* what it had goes black */
                rect(0, con_top, width - 1, height - 1, native(0), 1);
            console_place(m->arg);
            break;
        default:
            e = ENOSYS;
        }
        pthread_mutex_unlock(&lock);
        if (e)
            MsgError(rcvid, e);
        else
            MsgReply(rcvid, 0, 0, 0);
    }
}
