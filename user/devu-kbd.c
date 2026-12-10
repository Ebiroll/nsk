/*
 * devu-kbd: the driver for a USB keyboard (or number pad): what is typed on
 * it is typed on the console, /dev/ser1, as if it had come over the serial
 * line. With nsk_fbdraw showing the console on the screen, that makes the
 * board usable with a keyboard and a screen alone.
 *
 * A USB driver as in QNX: a process of its own without I/O privilege, which
 * gets its device from io-usb (usbdi.h). It takes the first HID keyboard,
 * switches it to the boot protocol (8 byte reports: modifiers, then up to
 * six keys held), reads the reports from the interrupt endpoint as a stream,
 * turns key presses into characters and hands them to the console driver
 * with tcinject(). A second thread repeats a key that is held.
 *
 * Layouts: US (default) and Swedish; the letters a-ring, a and o with dots
 * are left out (the console is ASCII). Caps Lock and Num Lock work and
 * light their LEDs if the keyboard has them.
 */
#ifdef __USAGE
%C - USB keyboard driver: what is typed goes to the console (/dev/ser1)

run %C [layout [quiet]]    layout 0: US, 1: Swedish
Needs io-usb, the USB server (start usb). The shell's "start kbd" and "start kbd se" do the same.
With nsk_fbdraw (start fbdraw) the console is then on the HDMI screen and this keyboard.
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <nsk.h>
#include <pthread.h>
#include <termios.h>
#include "usbdi.h"

static int usb, dev, console = -1;
static unsigned kbd_if, ep_in, mps_in, interval;
static struct usb_device_info info;
static int swedish;

#define MOD_CTRL    0x11
#define MOD_SHIFT   0x22
#define MOD_ALT     0x04
#define MOD_ALTGR   0x40

/* Usage 0x04 .. 0x38 without and with Shift, US layout */
static const char us_plain[] = "abcdefghijklmnopqrstuvwxyz1234567890\r\033\b\t -=[]\\\\;'`,./";
static const char us_shift[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ!@#$%^&*()\r\033\b\t _+{}||:\"~<>?";
/* Swedish: 0 where the key gives no ASCII character */
static const char se_plain[] = "abcdefghijklmnopqrstuvwxyz1234567890\r\033\b\t +\0\0\0''\0\0\0,.-";
static const char se_shift[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ!\"#$%&/()=\r\033\b\t ?`\0^**\0\0\0;:_";
static const char keypad[]   = "/*-+\r1234567890.";                   /* usage 0x54 .. 0x63, Num Lock on */
_Static_assert(sizeof(us_plain) == 54 && sizeof(us_shift) == 54 && sizeof(se_plain) == 54 &&
               sizeof(se_shift) == 54 && sizeof(keypad) == 17, "a character for each key");

static int caps, numlock = 1;

static void leds(void)
{
    uint8_t v = (uint8_t)((numlock ? 1 : 0) | (caps ? 2 : 0));
    usbd_control(usb, dev, 0x21, 0x09, 0x0200, (uint16_t)kbd_if, &v, 1);      /* SET_REPORT, output */
}

/* What a key gives with these modifiers: the characters into out, how many. */
static unsigned translate(unsigned key, unsigned mod, char *out)
{
    int shift = (mod & MOD_SHIFT) != 0, ctrl = (mod & MOD_CTRL) != 0, altgr = (mod & MOD_ALTGR) != 0;
    char c = 0;
    const char *seq = 0;

    if (key >= 0x04 && key <= 0x38) {
        unsigned i = key - 4;
        if (swedish && altgr) {
            static const struct { uint8_t key; char c; } gr[] = {
                { 0x1f, '@' }, { 0x21, '$' }, { 0x24, '{' }, { 0x25, '[' }, { 0x26, ']' }, { 0x27, '}' },
                { 0x2d, '\\' }, { 0x30, '~' },
            };
            for (unsigned k = 0; k < sizeof(gr) / sizeof(gr[0]); k++)
                if (gr[k].key == key)
                    c = gr[k].c;
        } else {
            c = swedish ? (shift ? se_shift : se_plain)[i] : (shift ? us_shift : us_plain)[i];
        }
        if (key <= 0x1d && caps)                            /* a letter: Caps Lock turns Shift round */
            c = (char)(c ^ 0x20);
        if (ctrl && c >= '@' && c <= '~')
            c &= 0x1f;                                      /* Ctrl-C is 3 */
    } else if (key == 0x64) {                               /* the key left of Z on European keyboards */
        c = swedish && altgr ? '|' : shift ? '>' : '<';
        if (!swedish)
            c = shift ? '|' : '\\';
    } else if (key >= 0x54 && key <= 0x63) {
        static const char *const nav[] = { "\033[F", "\033[B", "\033[6~", "\033[D", 0, "\033[C", "\033[H",
                                           "\033[A", "\033[5~", "\033[2~", "\033[3~" };    /* 1 .. 9, 0, . */
        if (numlock || key <= 0x58)
            c = keypad[key - 0x54];
        else
            seq = nav[key - 0x59];
    } else {
        switch (key) {
        case 0x4f: seq = "\033[C"; break;                   /* arrows */
        case 0x50: seq = "\033[D"; break;
        case 0x51: seq = "\033[B"; break;
        case 0x52: seq = "\033[A"; break;
        case 0x4a: seq = "\033[H"; break;                   /* Home, End, Page Up and Down, Insert */
        case 0x4d: seq = "\033[F"; break;
        case 0x4b: seq = "\033[5~"; break;
        case 0x4e: seq = "\033[6~"; break;
        case 0x49: seq = "\033[2~"; break;
        case 0x4c: c = 0x7f; break;                         /* Delete */
        }
    }
    if (seq) {
        unsigned n = (unsigned)strlen(seq);
        memcpy(out, seq, n);
        return n;
    }
    if (!c)
        return 0;
    out[0] = c;
    return 1;
}

/* ---- typing, and repeating a key that is held ---- */

static pthread_mutex_t lock;
static unsigned held_key, held_mod;         /* the key that repeats; 0: none */
static uint64_t held_next;                  /* when it is typed next */
static unsigned long typed;

static void type(unsigned key, unsigned mod)
{
    char out[8];
    unsigned n = translate(key, mod, out);
    if (n && tcinject(console, out, n) == 0)
        typed += n;
}

static void *repeater(void *arg)
{
    (void)arg;
    pthread_setname_np(0, "kbd-repeat");
    for (;;) {
        usleep(20000);
        pthread_mutex_lock(&lock);
        if (held_key && ClockTime() >= held_next) {
            type(held_key, held_mod);
            held_next += 40000000ull;                       /* 25 a second */
        }
        pthread_mutex_unlock(&lock);
    }
    return 0;
}

/* A report: the modifiers, a reserved byte, the keys held (0: none, 1: too many). */
static void report(const uint8_t *r, unsigned len)
{
    static uint8_t before[6];
    if (len < 8 || r[2] == 1)
        return;
    pthread_mutex_lock(&lock);
    for (int i = 2; i < 8; i++) {
        unsigned key = r[i];
        if (key < 4 || memchr(before, (int)key, sizeof(before)))
            continue;                                       /* was held already */
        if (key == 0x39) {
            caps = !caps;
            leds();
        } else if (key == 0x53) {
            numlock = !numlock;
            leds();
        } else {
            type(key, r[0]);
            held_key = key;
            held_mod = r[0];
            held_next = ClockTime() + 400000000ull;         /* repeats after 0.4 s */
        }
    }
    if (held_key && !memchr(r + 2, (int)held_key, 6))
        held_key = 0;                                       /* released */
    memcpy(before, r + 2, sizeof(before));
    pthread_mutex_unlock(&lock);
}

static unsigned le16(const uint8_t *p) { return p[0] | p[1] << 8; }

/* Has this device a keyboard interface (HID, boot protocol, keyboard)? */
static int look(void)
{
    static uint8_t cfg[IO_USB_DATA_MAX];
    unsigned total;
    int in_kbd = 0;

    if (usbd_control(usb, dev, 0x80, 6, 2 << 8, 0, cfg, 9) < 0 || (total = le16(cfg + 2)) > sizeof(cfg) ||
        usbd_control(usb, dev, 0x80, 6, 2 << 8, 0, cfg, (uint16_t)total) < 0)
        return -1;
    ep_in = 0;
    for (unsigned at = 9; at + 2 <= total && !ep_in; at += cfg[at]) {
        const uint8_t *p = cfg + at;
        if (p[0] < 2 || at + p[0] > total)
            break;
        if (p[1] == 4 && p[0] >= 9) {
            in_kbd = p[5] == 0x03 && p[6] == 0x01 && p[7] == 0x01;
            if (in_kbd)
                kbd_if = p[2];
        } else if (p[1] == 5 && p[0] >= 7 && in_kbd && (p[3] & 3) == 3 && (p[2] & 0x80)) {
            ep_in = p[2];
            mps_in = le16(p + 4) & 0x7ff;
            interval = p[6];
        }
    }
    return ep_in ? 0 : -1;
}

static int find(int *controller_out)
{
    int servers = 0;
    for (int c = 0; c < USBD_CONTROLLERS; c++) {
        if ((usb = usbd_connect(c)) < 0)
            continue;
        servers++;
        struct usb_device_info list[16];
        int n = usbd_list(usb, list, 16);
        for (int i = 0; i < n; i++) {
            if ((list[i].cls != 0x00 && list[i].cls != 0x03 && list[i].cls != 0xef) || list[i].owner_pid)
                continue;                                   /* (00: the class is per interface) */
            dev = list[i].dev;
            if (usbd_attach(usb, dev) < 0)
                continue;
            if (look() == 0) {
                info = list[i];
                *controller_out = c;
                return 0;
            }
            usbd_detach(usb, dev);
        }
        usbd_disconnect(usb);
    }
    return servers ? -1 : -2;
}

int main(void)
{
    int quiet = __nsk_arg[1] == 1, controller = 0, r = -2;

    swedish = __nsk_arg[0] == 1;
    pthread_setname_np(0, "devu-kbd");
    /* At boot the USB servers have only just been started: give them time. */
    for (int tries = 0; tries < 30 && (r = find(&controller)) < 0; tries++)
        usleep(200000);
    if (r < 0) {
        if (!quiet)
            printf(r == -2 ? "devu-kbd: no USB server (io-usb) is running: start usb\n" :
                   "devu-kbd: no USB keyboard found (usb lists the devices)\n");
        return 1;
    }
    if ((console = open("/dev/ser1", O_RDWR)) < 0) {
        printf("devu-kbd: no console (/dev/ser1) to type on\n");
        return 1;
    }
    int e1 = usbd_control(usb, dev, 0x00, 9, 1, 0, 0, 0);                       /* SET_CONFIGURATION 1 */
    int e2 = usbd_control(usb, dev, 0x21, 0x0b, 0, (uint16_t)kbd_if, 0, 0);     /* SET_PROTOCOL: boot */
    usbd_control(usb, dev, 0x21, 0x0a, 0, (uint16_t)kbd_if, 0, 0);              /* SET_IDLE: only changes */
    int e3 = usbd_open_interrupt_pipe(usb, dev, (uint8_t)ep_in, mps_in, interval);
    int e4 = e3 < 0 ? e3 : usbd_stream_start(usb, dev, (uint8_t)ep_in);
    if (e1 < 0 || e3 < 0 || e4 < 0) {
        printf("devu-kbd: cannot set up %04x:%04x (configuration %d, endpoint %d, stream %d)\n", info.vendor,
               info.product, e1, e3, e4);
        return 1;
    }
    leds();
    pthread_t th;
    pthread_create(&th, 0, repeater, 0);
    printf("devu-kbd: %04x:%04x %s, controller %d, types on the console (%s layout%s)\n", info.vendor,
           info.product, info.name, controller, swedish ? "Swedish" : "US",
           e2 < 0 ? "; it refused the boot protocol" : "");

    static uint8_t in[USB_STREAM_MAX];
    for (;;) {
        long n = usbd_stream_read(usb, dev, (uint8_t)ep_in, in, sizeof(in));
        if (n < (long)sizeof(struct usb_stream_head)) {
            printf("devu-kbd: the keyboard is gone (%ld)\n", n);
            return 1;
        }
        for (size_t at = sizeof(struct usb_stream_head); at + sizeof(struct usb_chunk) <= (size_t)n; ) {
            struct usb_chunk c;
            memcpy(&c, in + at, sizeof(c));
            const uint8_t *p = in + at + sizeof(c);
            at += sizeof(c) + ((c.len + 3) & ~3u);
            if (at > (size_t)n)
                break;
            report(p, c.len);
        }
    }
}
