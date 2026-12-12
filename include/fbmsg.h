/* What programs say to nsk_fbdraw, the process that owns the screen
 * (user/nsk_fbdraw.c): messages of type _IO_FB to the name /dev/fbdraw.
 * Any number of programs may draw; the server takes their requests one at
 * a time. Programs do not build these themselves: user/include/fbdraw.h. */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <stdint.h>

#define _IO_FB          0x1b0
#define FB_NAME         "/dev/fbdraw"

enum {
    FB_OP_INFO = 1,     /* reply: struct fb_info */
    FB_OP_CLEAR,        /* the whole screen to `color`; the console's text goes too */
    FB_OP_RECT,         /* x, y to x2, y2 inclusive; arg: filled */
    FB_OP_CIRCLE,       /* centre x, y; x2: radius; arg: filled */
    FB_OP_LINE,         /* x, y to x2, y2 */
    FB_OP_STRING,       /* text (len bytes after the header) from x, y; arg: scale, 0 = 1; \n: next line */
    FB_OP_GREY,         /* an 8-bit picture, or rows of one: x, y where; x2, y2: width and height
                           of this part; the pixels follow, row by row */
    FB_OP_CONSOLE,      /* where the console's text goes. arg: FB_CONSOLE_FULL, FB_CONSOLE_OFF, or
                           that many text lines at the bottom of the screen */
};

#define FB_CONSOLE_FULL (-1)
#define FB_CONSOLE_OFF  0

struct _io_fb {
    uint16_t    type;       /* _IO_FB */
    uint16_t    op;
    int32_t     x, y, x2, y2;
    uint32_t    color;      /* 0..15: the palette (fbdraw.h); 0x01rrggbb: that colour */
    int32_t     arg;
    uint32_t    len;        /* bytes after the header */
};
#define FB_RGB(r, g, b) (0x01000000u | (uint32_t)(r) << 16 | (uint32_t)(g) << 8 | (uint32_t)(b))

struct fb_info {
    uint32_t    width, height;          /* pixels */
    uint32_t    bits;                   /* per pixel: 16 or 32 */
    uint32_t    console_lines;          /* text lines the console has now; 0: off */
    uint32_t    console_cols;
    uint32_t    console_scale;          /* its characters are 8 x 8 times this */
};

#define FB_DATA_MAX     (256 * 1024)    /* most bytes after the header in one message */
#ifdef __cplusplus
}
#endif
