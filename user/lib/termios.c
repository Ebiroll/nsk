/* <termios.h>: devctl()s to the serial driver behind the descriptor. */
#include <errno.h>
#include <termios.h>

static int result(int e)
{
    if (e) {
        errno = e;
        return -1;
    }
    return 0;
}

int tcgetattr(int fd, struct termios *t)
{
    return result(devctl(fd, DCMD_CHR_TCGETATTR, t, sizeof(*t), 0));
}

int tcsetattr(int fd, int actions, const struct termios *t)
{
    struct termios copy = *t;
    if (actions & TCSAFLUSH)
        tcflush(fd, TCIFLUSH);
    return result(devctl(fd, DCMD_CHR_TCSETATTR, &copy, sizeof(copy), 0));
}

int tcflush(int fd, int queue)
{
    return result(devctl(fd, DCMD_CHR_TCFLUSH, &queue, sizeof(queue), 0));
}

int tcdrain(int fd)             { (void)fd; return 0; }     /* a write returns when the bytes are out */

void cfmakeraw(struct termios *t)
{
    t->c_iflag &= ~(tcflag_t)(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    t->c_oflag &= ~(tcflag_t)OPOST;
    t->c_lflag &= ~(tcflag_t)(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    t->c_cflag &= ~(tcflag_t)(CSIZE | PARENB);
    t->c_cflag |= CS8;
    t->c_cc[VMIN] = 1;
    t->c_cc[VTIME] = 0;
}

int cfsetispeed(struct termios *t, speed_t speed)   { t->c_ispeed = speed; return 0; }
int cfsetospeed(struct termios *t, speed_t speed)   { t->c_ospeed = speed; return 0; }
speed_t cfgetispeed(const struct termios *t)        { return t->c_ispeed; }
speed_t cfgetospeed(const struct termios *t)        { return t->c_ospeed; }

int tcinject(int fd, const char *text, unsigned n)
{
    while (n) {
        struct _chr_inject in;
        in.n = n < sizeof(in.data) ? n : sizeof(in.data);
        for (unsigned i = 0; i < in.n; i++)
            in.data[i] = text[i];
        int e = devctl(fd, DCMD_CHR_INJECT, &in, sizeof(in), 0);
        if (e)
            return result(e);
        text += in.n;
        n -= in.n;
    }
    return 0;
}
