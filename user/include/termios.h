/* Terminal settings, as far as NSK's serial drivers have any: devc-serusb
 * keeps a struct termios and sets the line's speed and format from it. It
 * always works raw (no echo, no line editing), whatever the flags say. The
 * console (devc-ser) has none of this: tcgetattr() fails with ENOSYS there.
 * Layout and the speeds-are-plain-numbers rule as in QNX; the devctl
 * numbers are NSK's own. */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <stdint.h>
#include <devctl.h>

typedef uint32_t tcflag_t;
typedef uint8_t  cc_t;
typedef int32_t  speed_t;
#define NCCS    40

struct termios {
    tcflag_t    c_iflag, c_oflag, c_cflag, c_lflag;
    cc_t        c_cc[NCCS];
    uint32_t    reserved[3];
    speed_t     c_ispeed, c_ospeed;
};

/* c_cc */
#define VINTR   0
#define VQUIT   1
#define VERASE  2
#define VKILL   3
#define VEOF    4
#define VEOL    5
#define VMIN    16
#define VTIME   17
/* c_iflag */
#define IGNBRK  0x0001
#define BRKINT  0x0002
#define IGNPAR  0x0004
#define PARMRK  0x0008
#define INPCK   0x0010
#define ISTRIP  0x0020
#define INLCR   0x0040
#define IGNCR   0x0080
#define ICRNL   0x0100
#define IXON    0x0400
#define IXOFF   0x1000
/* c_oflag */
#define OPOST   0x0001
/* c_cflag */
#define CSIZE   0x0030
#define CS5     0x0000
#define CS6     0x0010
#define CS7     0x0020
#define CS8     0x0030
#define CSTOPB  0x0040
#define CREAD   0x0080
#define PARENB  0x0100
#define PARODD  0x0200
#define HUPCL   0x0400
#define CLOCAL  0x0800
/* c_lflag */
#define ISIG    0x0001
#define ICANON  0x0002
#define ECHO    0x0008
#define ECHOE   0x0010
#define ECHOK   0x0020
#define ECHONL  0x0040
#define IEXTEN  0x8000

#define B0      0
#define B1200   1200
#define B2400   2400
#define B4800   4800
#define B9600   9600
#define B19200  19200
#define B38400  38400
#define B57600  57600
#define B115200 115200
#define B230400 230400
#define B460800 460800
#define B921600 921600

#define TCSANOW   0x0001
#define TCSADRAIN 0x0002
#define TCSAFLUSH 0x0004
#define TCIFLUSH  0
#define TCOFLUSH  1
#define TCIOFLUSH 2

#define _DCMD_CHR           0x02
#define DCMD_CHR_TCSETATTR  __DIOT(_DCMD_CHR, 0x10, struct termios)
#define DCMD_CHR_TCGETATTR  __DIOF(_DCMD_CHR, 0x12, struct termios)
#define DCMD_CHR_TCFLUSH    __DIOT(_DCMD_CHR, 0x15, int)        /* throw away what has come in */

/* NSK: characters handed to a terminal as if they had been typed on it
 * (BSD's TIOCSTI). The console, /dev/ser1, takes it: the USB keyboard driver
 * types this way. */
struct _chr_inject { uint32_t n; char data[60]; };
#define DCMD_CHR_INJECT     __DIOT(_DCMD_CHR, 0x40, struct _chr_inject)
int  tcinject(int fd, const char *text, unsigned n);            /* 0, or -1 and errno */

int  tcgetattr(int fd, struct termios *t);                      /* 0, or -1 and errno */
int  tcsetattr(int fd, int actions, const struct termios *t);
int  tcflush(int fd, int queue);
int  tcdrain(int fd);
void cfmakeraw(struct termios *t);
int  cfsetispeed(struct termios *t, speed_t speed);
int  cfsetospeed(struct termios *t, speed_t speed);
speed_t cfgetispeed(const struct termios *t);
speed_t cfgetospeed(const struct termios *t);
#ifdef __cplusplus
}
#endif
