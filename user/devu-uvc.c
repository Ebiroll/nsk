/*
 * devu-uvc: the driver for USB video cameras that stream over a bulk
 * endpoint (UVC), and for the Intel RealSense L515's depth stream, which is
 * one. A USB driver as in QNX: a process of its own without I/O privilege.
 * It never touches the controller: it asks io-usb, the USB server, for its
 * device through the calls in usbdi.h, and the server gives a device to one
 * driver only.
 *
 *   run devu-uvc 0      a camera: YUY2 640 x 480, pictures on TCP port 5151
 *   run devu-uvc 1      the L515: depth 640 x 480, frames on TCP port 5150
 *
 * or, from the shell, "usb camera" and "usb l515"; "usb stop" ends them.
 * On the PC: tools/uvcview.py and tools/l515view.py.
 *
 * To the client each frame is a 32 byte header (struct frame_header) and
 * then the picture. A second thread does the sending, so that reading the
 * camera never waits for the network: when the sender wants a frame it gets
 * the one just completed; frames that arrive meanwhile are not sent.
 */
#ifdef __USAGE
%C - USB video driver (UVC over bulk): a camera's pictures or the L515's depth frames over TCP

run %C 0      the first UVC camera: YUY2 640 x 480 on TCP port 5151 (PC: tools/uvcview.py)
run %C 1      Intel RealSense L515: depth 640 x 480 on TCP port 5150 (PC: tools/l515view.py)
Needs io-usb, the USB server. The shell's "usb camera", "usb l515" and "usb stop" do the same.
#endif
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <nsk.h>
#include <pthread.h>
#include <semaphore.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "usbdi.h"

#define L515_VENDOR     0x8086
#define L515_PRODUCT    0x0b64
#define L515_IF         2               /* the depth stream's VideoStreaming interface */
#define L515_EP         0x82
#define WIDTH           640
#define HEIGHT          480
#define FRAME_BYTES     (WIDTH * HEIGHT * 2)    /* both YUY2 and 16 bit depth */
#define FRAME_ROOM      (FRAME_BYTES + 65536)

struct frame_header {
    char        magic[4];               /* "L515" or "YUY2" */
    uint32_t    header_bytes;           /* 32 */
    uint16_t    width, height;
    uint32_t    number;                 /* counts the camera's frames: gaps are frames not sent */
    uint32_t    bytes;                  /* of picture after this header */
    uint32_t    damaged;                /* frames of a wrong size so far */
    uint64_t    time_us;                /* since boot, when the frame was complete */
};
_Static_assert(sizeof(struct frame_header) == 32, "the header the PC programs expect");

static const char *me;                  /* "uvc" or "l515", before each line printed */
static int l515;
static uint8_t frame1[FRAME_ROOM], frame2[FRAME_ROOM];
static uint8_t *volatile out_frame;     /* the frame the sender has */
static volatile unsigned out_number, out_damaged, want_frame;
static volatile uint64_t out_time;
static sem_t out_ready;

static unsigned le16(const uint8_t *p) { return p[0] | p[1] << 8; }
static unsigned le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (unsigned)p[3] << 24; }

static void *sender(void *arg)
{
    (void)arg;
    int port = l515 ? 5150 : 5151;
    const char *magic = l515 ? "L515" : "YUY2";
    struct sockaddr_in any = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    int l = socket(AF_INET, SOCK_STREAM, 0);
    if (l < 0 || bind(l, (struct sockaddr *)&any, sizeof(any)) < 0 || listen(l, 1) < 0) {
        printf("%s: cannot listen on port %d (error %d)\n", me, port, errno);
        return 0;
    }
    printf("%s: %s frames, %u x %u, on TCP port %d\n", me, magic, WIDTH, HEIGHT, port);
    for (;;) {
        int c = accept(l, 0, 0);
        if (c < 0) {
            usleep(100000);
            continue;
        }
        unsigned sent = 0, first = 0;
        uint64_t start = ClockTime();
        for (;;) {
            want_frame = 1;
            sem_wait(&out_ready);
            static uint16_t upright[WIDTH * HEIGHT];
            const uint8_t *picture = out_frame;
            if (l515) {                 /* the lidar's picture lies on its side, 480 wide: a quarter turn */
                const uint16_t *in = (const uint16_t *)(const void *)out_frame;
                for (unsigned y = 0; y < HEIGHT; y++)
                    for (unsigned x = 0; x < WIDTH; x++)
                        upright[y * WIDTH + x] = in[x * HEIGHT + (HEIGHT - 1 - y)];
                picture = (const uint8_t *)upright;
            }
            struct frame_header h = { { magic[0], magic[1], magic[2], magic[3] }, sizeof(h), WIDTH, HEIGHT,
                                      out_number, FRAME_BYTES, out_damaged, out_time / 1000 };
            if (send(c, &h, sizeof(h), 0) != (long)sizeof(h) ||
                send(c, picture, FRAME_BYTES, 0) != (long)FRAME_BYTES)
                break;
            if (!sent++)
                first = out_number;
        }
        close(c);
        unsigned long ms = (unsigned long)((ClockTime() - start) / 1000000);
        printf("%s: client gone: %u frames sent of %u in %lu ms\n", me, sent, out_number - first + 1, ms);
    }
}

/* Find the device on any controller and make it ours. */
static int find(int *usb_out, int *controller_out, struct usb_device_info *found)
{
    int servers = 0, busy = 0;
    for (int c = 0; c < USBD_CONTROLLERS; c++) {
        int usb = usbd_connect(c);
        if (usb < 0)
            continue;
        servers++;
        struct usb_device_info list[16];
        int n = usbd_list(usb, list, 16);
        for (int i = 0; i < n; i++) {
            int is_l515 = list[i].vendor == L515_VENDOR && list[i].product == L515_PRODUCT;
            if (l515 ? !is_l515 : is_l515 || list[i].cls != 0xef || list[i].sub != 2)
                continue;               /* a camera says "miscellaneous, interface association" */
            if (usbd_attach(usb, list[i].dev) < 0) {
                busy = list[i].owner_pid ? list[i].owner_pid : -1;
                continue;               /* another driver has it: perhaps there is a second camera */
            }
            *usb_out = usb;
            *controller_out = c;
            *found = list[i];
            return 0;
        }
        usbd_disconnect(usb);
    }
    if (!servers)
        printf("%s: no USB server (io-usb) is running\n", me);
    else if (busy)
        printf("%s: the %s is in use by another driver (pid %d): usb stop ends it\n", me,
               l515 ? "L515" : "camera", busy);
    else
        printf("%s: no %s found (usb lists the devices)\n", me, l515 ? "L515" : "UVC camera");
    return -1;
}

/* Open the endpoint, negotiate the stream (UVC: the probe control, then
 * commit; the control's size depends on the UVC version, so ask: GET_LEN)
 * and have the server start reading. Returns the payload size, or -1. */
static long start_stream(int usb, int dev, unsigned vs_if, unsigned ep, unsigned mps, unsigned burst)
{
    unsigned plen = 26;
    int r = usbd_open_pipe(usb, dev, (uint8_t)ep, mps, burst);
    if (r < 0) {
        printf("%s: cannot open endpoint %02x (error %d)\n", me, ep, -r);
        return -1;
    }
    uint8_t pc[48], l2[2] = { 0, 0 };
    if (usbd_control(usb, dev, 0xa1, 0x85, 1 << 8, (uint16_t)vs_if, l2, 2) >= 0 &&
        (le16(l2) == 26 || le16(l2) == 34 || le16(l2) == 48))
        plen = le16(l2);
    memset(pc, 0, sizeof(pc));
    int r1 = usbd_control(usb, dev, 0xa1, 0x81, 1 << 8, (uint16_t)vs_if, pc, (uint16_t)plen);   /* GET_CUR */
    pc[0] = 1; pc[1] = 0;                                       /* keep the frame interval */
    pc[2] = 1;                                                  /* format 1: YUY2, or the L515's Z16 */
    pc[3] = 1;                                                  /* frame 1: 640 x 480 */
    pc[4] = 0x15; pc[5] = 0x16; pc[6] = 0x05; pc[7] = 0;        /* 333333 x 100 ns: 30 a second */
    int r2 = usbd_control(usb, dev, 0x21, 0x01, 1 << 8, (uint16_t)vs_if, pc, (uint16_t)plen);   /* SET_CUR */
    int r3 = usbd_control(usb, dev, 0xa1, 0x81, 1 << 8, (uint16_t)vs_if, pc, (uint16_t)plen);
    unsigned frame_size = le32(pc + 18), payload = le32(pc + 22);
    printf("%s: interface %u, endpoint %02x; probe (%u bytes) %d %d %d: format %u frame %u, interval %u, "
           "frame size %u, payload size %u\n", me, vs_if, ep, plen, r1, r2, r3, pc[2], pc[3], le32(pc + 4),
           frame_size, payload);
    if (frame_size != FRAME_BYTES) {
        printf("%s: not %u x %u at 16 bits a pixel: giving up\n", me, WIDTH, HEIGHT);
        return -1;
    }
    if (usbd_control(usb, dev, 0x21, 0x01, 2 << 8, (uint16_t)vs_if, pc, (uint16_t)plen) < 0) {  /* commit */
        printf("%s: commit failed\n", me);
        return -1;
    }
    if ((r = usbd_stream_start(usb, dev, (uint8_t)ep)) < 0) {
        printf("%s: cannot start the stream (error %d)\n", me, -r);
        return -1;
    }
    return payload;
}

int main(void)
{
    l515 = __nsk_arg[0] == 1;
    me = l515 ? "l515" : "uvc";
    pthread_setname_np(0, "devu-uvc");
    sem_init(&out_ready, 0, 0);

    int usb, controller;
    struct usb_device_info info;
    if (find(&usb, &controller, &info))
        return 1;
    int dev = info.dev;
    printf("%s: %04x:%04x %s, controller %d\n", me, info.vendor, info.product, info.name, controller);

    /* where the stream is: the L515's is known, a camera's is in its descriptors */
    unsigned vs_if = L515_IF, ep = L515_EP, mps = 1024, burst = 16;
    if (!l515) {
        static uint8_t cfg[IO_USB_DATA_MAX];
        unsigned total;
        ep = 0;
        burst = 1;
        if (usbd_control(usb, dev, 0x80, 6, 2 << 8, 0, cfg, 9) < 0 || (total = le16(cfg + 2)) > sizeof(cfg) ||
            usbd_control(usb, dev, 0x80, 6, 2 << 8, 0, cfg, (uint16_t)total) < 0) {
            printf("uvc: cannot read the configuration descriptor\n");
            return 1;
        }
        int in_vs = 0;
        for (unsigned at = 9; at + 2 <= total && !ep; at += cfg[at]) {
            const uint8_t *p = cfg + at;
            if (p[0] < 2 || at + p[0] > total)
                break;
            if (p[1] == 4 && p[0] >= 9) {
                in_vs = p[5] == 0x0e && p[6] == 2;              /* video, streaming */
                if (in_vs)
                    vs_if = p[2];
            } else if (p[1] == 5 && p[0] >= 7 && in_vs && (p[3] & 3) == 2 && (p[2] & 0x80)) {
                ep = p[2];
                mps = le16(p + 4) & 0x7ff;
            }
        }
        if (!ep) {
            printf("uvc: no video stream on a bulk endpoint in this device\n");
            return 1;
        }
    }
    if (usbd_control(usb, dev, 0x00, 9, 1, 0, 0, 0) < 0) {      /* SET_CONFIGURATION 1 */
        printf("%s: SET_CONFIGURATION failed\n", me);
        return 1;
    }
    pthread_t th;
    if (pthread_create(&th, 0, sender, 0)) {
        printf("%s: cannot start the sender thread\n", me);
        return 1;
    }
    long payload = start_stream(usb, dev, vs_if, ep, mps, burst);
    if (payload < 0)
        return 1;

    /* The stream is a row of payloads: a header (its length; flags: bit 0
     * toggles with every frame, bit 1 marks the frame's end), then data. A
     * payload ends with a short transfer or at `payload` bytes. The server
     * hands over the transfers as they came, many in one message. */
    static uint8_t in[USB_STREAM_MAX];
    uint8_t *frame = frame1;
    unsigned in_payload = 0, got = 0, frames = 0, payloads = 0, flags = 0, damaged = 0, dropped = 0;
    unsigned fid = 2, said = 0, reads = 0, restarts = 0;
    uint64_t start = ClockTime(), last_frame = start, total_bytes = 0;
    for (;;) {
        long n = usbd_stream_read(usb, dev, (uint8_t)ep, in, sizeof(in));
        if (n < (long)sizeof(struct usb_stream_head)) {
            printf("%s: the stream ended (%ld)\n", me, n);
            break;
        }
        reads++;
        dropped = ((struct usb_stream_head *)(void *)in)->dropped;
        for (size_t at = sizeof(struct usb_stream_head); at + sizeof(struct usb_chunk) <= (size_t)n; ) {
            struct usb_chunk c;
            memcpy(&c, in + at, sizeof(c));
            const uint8_t *p = in + at + sizeof(c);
            unsigned len = c.len, hl = 0;
            at += sizeof(c) + ((len + 3) & ~3u);
            if (at > (size_t)n)
                break;
            total_bytes += len;
            if (!in_payload && len >= 2) {                      /* a payload starts: its header */
                hl = p[0] > len ? len : p[0];
                flags = p[1];
                payloads++;
                if (fid != 2 && (flags & 1u) != fid && got) {   /* a new frame, and the last never ended */
                    damaged++;
                    got = 0;
                }
                fid = flags & 1u;
            }
            if (got + (len - hl) <= FRAME_ROOM)
                memcpy(frame + got, p + hl, len - hl);
            got += len - hl;
            in_payload += len;
            if (!(c.flags & USB_CHUNK_SHORT) && !(payload && in_payload >= (unsigned long)payload) && len)
                continue;
            in_payload = 0;                                     /* the payload is complete */
            if (!(flags & 2))
                continue;
            frames++;                                           /* and with it the frame */
            last_frame = ClockTime();
            if (got != FRAME_BYTES) {
                damaged++;
            } else if (want_frame) {                            /* the sender takes this one */
                want_frame = 0;
                out_frame = frame;
                out_number = frames;
                out_damaged = damaged;
                out_time = last_frame;
                frame = frame == frame1 ? frame2 : frame1;
                sem_post(&out_ready);
            }
            got = 0;
            unsigned sec = (unsigned)((last_frame - start) / 1000000000ull);
            if (sec >= said + 10 || frames == 1) {              /* a line now and then */
                said = sec;
                printf("%s: %u frames (%u damaged), %u payloads, %lu KiB in %u s; %u reads, %u transfers lost\n",
                       me, frames, damaged, payloads, (unsigned long)(total_bytes / 1024), sec, reads, dropped);
            }
        }
        /* The L515's first start after power-on brings nothing; stopped and
         * started again it streams, as on every later start. Why is not known. */
        if (!total_bytes && restarts < 2 && ClockTime() - last_frame > 3000000000ull) {
            printf("%s: nothing after 3 s: starting the stream again\n", me);
            restarts++;
            usbd_stream_stop(usb, dev, (uint8_t)ep);
            if ((payload = start_stream(usb, dev, vs_if, ep, mps, burst)) < 0)
                break;
            last_frame = ClockTime();
            continue;
        }
        unsigned patience = frames ? 5 : 10;
        if (ClockTime() - last_frame > patience * 1000000000ull) {
            printf("%s: no frame for %u s, giving up (%u payloads, %lu bytes)\n", me, patience, payloads,
                   (unsigned long)total_bytes);
            break;
        }
    }
    usbd_stream_stop(usb, dev, (uint8_t)ep);
    usbd_detach(usb, dev);
    return 1;
}
