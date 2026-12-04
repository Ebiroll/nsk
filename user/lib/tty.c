#include <string.h>
#include <nsk_tty.h>

void tty_init(struct tty *t, int echo, void (*out)(void *, const char *, unsigned), void *ctx)
{
    memset(t, 0, sizeof(*t));
    t->echo = echo;
    t->out = out;
    t->ctx = ctx;
}

static void echo(struct tty *t, const char *s, unsigned n)
{
    if (t->echo && t->out)
        t->out(t->ctx, s, n);
}

static void finish_line(struct tty *t)
{
    t->edit[t->edit_len++] = '\n';
    for (unsigned i = 0; i < t->edit_len && t->ready_count < sizeof(t->ready); i++)
        t->ready[(t->ready_head + t->ready_count++) % sizeof(t->ready)] = t->edit[i];
    t->edit_len = 0;
}

void tty_input(struct tty *t, char c)
{
    int after_cr = t->last_cr;
    t->last_cr = c == '\r';
    if (after_cr && (c == '\n' || c == 0))
        return;                             /* CR LF and CR NUL count as one Enter */

    if (c == '\r' || c == '\n') {
        echo(t, "\r\n", 2);
        finish_line(t);
    } else if (c == 0x7f || c == 0x08) {    /* backspace */
        if (t->edit_len) {
            t->edit_len--;
            echo(t, "\b \b", 3);
        }
    } else if (c == 0x15) {                 /* Ctrl-U: erase the line */
        while (t->edit_len) {
            t->edit_len--;
            echo(t, "\b \b", 3);
        }
    } else if (c == 0x03) {                 /* Ctrl-C: drop the line, give an empty one */
        echo(t, "^C\r\n", 4);
        t->edit_len = 0;
        finish_line(t);
    } else if ((unsigned char)c >= 0x20 && t->edit_len < sizeof(t->edit) - 2) {
        t->edit[t->edit_len++] = c;
        echo(t, &c, 1);
    }
}

unsigned tty_read(struct tty *t, char *buf, unsigned n)
{
    unsigned got = 0;
    while (t->ready_count && got < n) {
        char c = t->ready[t->ready_head];
        t->ready_head = (t->ready_head + 1) % sizeof(t->ready);
        t->ready_count--;
        buf[got++] = c;
        if (c == '\n')
            break;                          /* one line per read */
    }
    return got;
}
