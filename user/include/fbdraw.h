/* Drawing on the screen (HDMI). The screen belongs to one process,
 * nsk_fbdraw, and every program draws by sending it messages, so any
 * number of programs can draw at the same time, next to the console text
 * that nsk_fbdraw shows itself (the system log: the boot messages and all
 * console output).
 *
 * The functions are those of the QNX program's QNX_Draw.h, with the same
 * names and meaning, so code written for it compiles unchanged (there is a
 * <QNX_Draw.h> too). New here: fb_close(), fb_size(), fb_console(),
 * drawLine() with a colour, drawStringScaled(), drawGreyscaleAt().
 *
 * Coordinates are pixels from the top left; what falls outside the screen
 * is not drawn. Text is 8 x 8 pixels a character. user/lib/fbdraw.c. */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    COLOR_BLACK = 0,
    COLOR_BLUE,
    COLOR_GREEN,
    COLOR_LIGHT_CYAN,
    COLOR_RED,
    COLOR_MAGENTA,
    COLOR_ORANGE,
    COLOR_LIGHT_GRAY,
    COLOR_DARK_GRAY,
    COLOR_BROWN,
    COLOR_LIGHT_GREEN,
    COLOR_YELLOW,
    COLOR_LIGHT_BLUE,
    COLOR_LIGHT_MAGENTA,
    COLOR_CYAN,
    COLOR_WHITE
} t_color;

typedef enum {
    FB_BOARD_RPI5 = 0,
    FB_BOARD_RPI4
} t_board;

/* Connect to nsk_fbdraw. The board is not needed (the server knows) and is
 * ignored. 0, or -1: nsk_fbdraw is not running (start fbdraw). */
int  fb_init(t_board board);
void fb_close(void);
int  fb_size(int *width, int *height);                  /* of the screen; 0 or -1 */
/* The console text: FB_CONSOLE_FULL (-1) the whole screen, 0 none, or that
 * many lines at the bottom, to keep the rest for pictures. For everyone. */
int  fb_console(int lines);

void clearScreen(void);
void drawGreyscaleFromBuffer(const unsigned char *data);    /* 1600 x 1296 */
void drawGreyscaleImage(const unsigned char *data, int imageWidth, int imageHeight);   /* at the top left */
void drawGreyscaleAt(int x, int y, const unsigned char *data, int imageWidth, int imageHeight);
void drawString(int x, int y, const char *s, t_color color);
void drawStringScaled(int x, int y, const char *s, t_color color, int scale);
void drawCircle(int x0, int y0, int radius, t_color color, int fill);
void drawRect(int x1, int y1, int x2, int y2, t_color color, int fill);
void drawLine(int x1, int y1, int x2, int y2, t_color color);

#ifdef __cplusplus
}
#endif
