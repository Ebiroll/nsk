/* <fbdraw.h>: each call is a message to nsk_fbdraw (include/fbmsg.h). */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <fbdraw.h>
#include <nsk.h>
#include "fbmsg.h"

static int fb = -1;

static long call(int op, int x, int y, int x2, int y2, unsigned color, int arg, void *reply, size_t rbytes)
{
    struct _io_fb m = { _IO_FB, (uint16_t)op, x, y, x2, y2, color, arg, 0 };
    return fb < 0 ? -EBADF : MsgSend(fb, &m, sizeof(m), reply, rbytes);
}

/* A request with data after the header */
static long call_data(int op, int x, int y, int x2, int y2, unsigned color, int arg, const void *data, size_t len)
{
    struct both { struct _io_fb h; unsigned char data[512]; } small, *m = &small;
    if (fb < 0)
        return -EBADF;
    if (len > sizeof(small.data) && !(m = malloc(sizeof(m->h) + len)))
        return -ENOMEM;
    m->h = (struct _io_fb){ _IO_FB, (uint16_t)op, x, y, x2, y2, color, arg, (uint32_t)len };
    memcpy(m->data, data, len);
    long r = MsgSend(fb, m, sizeof(m->h) + len, 0, 0);
    if (m != &small)
        free(m);
    return r;
}

int fb_init(t_board board)
{
    struct fb_info info;
    (void)board;
    if (fb >= 0)
        return 0;
    fb = nsk_path_open(FB_NAME);
    if (fb >= 0 && call(FB_OP_INFO, 0, 0, 0, 0, 0, 0, &info, sizeof(info)) < 0) {
        ConnectDetach(fb);              /* the name is not there: another server took the open */
        fb = -1;
    }
    return fb < 0 ? -1 : 0;
}

void fb_close(void)
{
    if (fb >= 0)
        ConnectDetach(fb);
    fb = -1;
}

int fb_size(int *width, int *height)
{
    struct fb_info info;
    if (call(FB_OP_INFO, 0, 0, 0, 0, 0, 0, &info, sizeof(info)) < 0)
        return -1;
    *width = (int)info.width;
    *height = (int)info.height;
    return 0;
}

int fb_console(int lines)       { return call(FB_OP_CONSOLE, 0, 0, 0, 0, 0, lines, 0, 0) < 0 ? -1 : 0; }
void clearScreen(void)          { call(FB_OP_CLEAR, 0, 0, 0, 0, COLOR_BLACK, 0, 0, 0); }

void drawRect(int x1, int y1, int x2, int y2, t_color color, int fill)
{
    call(FB_OP_RECT, x1, y1, x2, y2, (unsigned)color & 15, fill, 0, 0);
}

void drawCircle(int x0, int y0, int radius, t_color color, int fill)
{
    call(FB_OP_CIRCLE, x0, y0, radius, 0, (unsigned)color & 15, fill, 0, 0);
}

void drawLine(int x1, int y1, int x2, int y2, t_color color)
{
    call(FB_OP_LINE, x1, y1, x2, y2, (unsigned)color & 15, 0, 0, 0);
}

void drawStringScaled(int x, int y, const char *s, t_color color, int scale)
{
    size_t len = strlen(s);
    call_data(FB_OP_STRING, x, y, 0, 0, (unsigned)color & 15, scale, s, len > FB_DATA_MAX ? FB_DATA_MAX : len);
}

void drawString(int x, int y, const char *s, t_color color)     { drawStringScaled(x, y, s, color, 1); }

/* A picture goes in parts of whole rows, each a message. */
void drawGreyscaleAt(int x, int y, const unsigned char *data, int width, int height)
{
    if (!data || width <= 0 || height <= 0 || width > FB_DATA_MAX)
        return;
    int rows = FB_DATA_MAX / width;
    for (int at = 0; at < height; at += rows) {
        int n = height - at < rows ? height - at : rows;
        if (call_data(FB_OP_GREY, x, y + at, width, n, 0, 0, data + (size_t)at * (size_t)width,
                      (size_t)n * (size_t)width) < 0)
            return;
    }
}

void drawGreyscaleImage(const unsigned char *data, int imageWidth, int imageHeight)
{
    drawGreyscaleAt(0, 0, data, imageWidth, imageHeight);
}

void drawGreyscaleFromBuffer(const unsigned char *data)         { drawGreyscaleImage(data, 1600, 1296); }
