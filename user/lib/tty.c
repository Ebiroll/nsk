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

/* Remember the line just entered, unless it is empty, too long, or the
 * same as the one before. */
static void remember(struct tty *t)
{
    unsigned n = t->edit_len;
    t->hist_pos = 0;
    if (!n || n >= TTY_HIST_LEN)
        return;
    if (t->hist_count && strlen(t->hist[t->hist_count - 1]) == n &&
        !memcmp(t->hist[t->hist_count - 1], t->edit, n))
        return;
    if (t->hist_count == TTY_HISTORY) {
        memmove(t->hist[0], t->hist[1], (TTY_HISTORY - 1) * TTY_HIST_LEN);
        t->hist_count--;
    }
    memcpy(t->hist[t->hist_count], t->edit, n);
    t->hist[t->hist_count++][n] = 0;
}

static void erase_line(struct tty *t)
{
    while (t->edit_len) {
        t->edit_len--;
        echo(t, "\b \b", 3);
    }
}

/* Up (step 1) or down (step -1) through the remembered lines: the line on
 * the screen is replaced by the one stepped to. */
static void recall(struct tty *t, int step)
{
    int pos = t->hist_pos + step;
    if (pos < 0 || pos > t->hist_count)
        return;
    t->hist_pos = pos;
    erase_line(t);
    if (pos) {
        const char *line = t->hist[t->hist_count - pos];
        t->edit_len = (unsigned)strlen(line);
        memcpy(t->edit, line, t->edit_len);
        echo(t, line, t->edit_len);
    }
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

    /* Escape sequences from the keyboard: ESC [ ... letter. With echo on,
     * the arrows work; everything else is swallowed whole rather than
     * typed into the line. */
    if (t->echo && (t->esc || c == 0x1b)) {
        if (c == 0x1b)
            t->esc = 1;
        else if (t->esc == 1)
            t->esc = c == '[' || c == 'O' ? 2 : 0;
        else if ((unsigned char)c >= 0x40) {            /* the final byte */
            t->esc = 0;
            if (c == 'A')
                recall(t, 1);
            else if (c == 'B')
                recall(t, -1);
        }
        return;
    }

    if (c == '\r' || c == '\n') {
        echo(t, "\r\n", 2);
        remember(t);
        finish_line(t);
    } else if (c == 0x7f || c == 0x08) {    /* backspace */
        if (t->edit_len) {
            t->edit_len--;
            echo(t, "\b \b", 3);
        }
    } else if (c == 0x15) {                 /* Ctrl-U: erase the line */
        erase_line(t);
    } else if (c == 0x03) {                 /* Ctrl-C: drop the line, give an empty one */
        echo(t, "^C\r\n", 4);
        t->edit_len = 0;
        t->hist_pos = 0;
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
