/*
 * A terminal line discipline: what turns keystrokes into lines. It lives
 * in the terminal's driver (the serial driver, the telnet server), not in
 * the programs, so every program gets the same editing and read() on a
 * terminal returns whole lines. (QNX does this in its io-char library.)
 *
 * With echo on, the driver shows what is typed and handles backspace,
 * Ctrl-U (erase the line) and Ctrl-C (drop the line), and the up and down
 * arrows step through the last ten lines entered on that terminal. With
 * echo off the other end does its own editing and sends finished lines.
 */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif

#define TTY_HISTORY     10          /* lines the up arrow can bring back */
#define TTY_HIST_LEN    128

struct tty {
    char        edit[256];          /* the line being typed */
    unsigned    edit_len;
    char        ready[1024];        /* finished lines, each ending in '\n' */
    unsigned    ready_head, ready_count;
    int         echo;
    int         last_cr;            /* to swallow the LF or NUL after a CR */
    int         esc;                /* inside an escape sequence: 1 after ESC, 2 after ESC [ */
    char        hist[TTY_HISTORY][TTY_HIST_LEN];   /* the last lines entered, oldest first */
    int         hist_count, hist_pos;              /* pos: 0 = the new line, 1 = the latest, ... */
    void      (*out)(void *ctx, const char *s, unsigned n);    /* for the echo */
    void       *ctx;
};

void     tty_init(struct tty *t, int echo, void (*out)(void *, const char *, unsigned), void *ctx);
void     tty_input(struct tty *t, char c);              /* one received character */
unsigned tty_read(struct tty *t, char *buf, unsigned n); /* 0 if no finished line is waiting */
#ifdef __cplusplus
}
#endif
