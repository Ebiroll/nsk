/*
 * devu-uvc: the driver for USB video cameras that stream over a bulk
 * endpoint (UVC), and for the Intel RealSense L515's depth stream, which is
 * one. A USB driver as in QNX: a process of its own without I/O privilege.
 * It never touches the controller: it asks io-usb, the USB server, for its
 * device through the calls in usbdi.h, and the server gives a device to one
 * driver only.
 *
 *   run devu-uvc 0      a camera: YUY2 640 x 480, pictures on TCP port 5151
 *   run devu-uvc 1      the L515: depth 640 x 480, frames on TCP port 5150,
 *                       and its colour camera, YUY2 640 x 360, on port 5151
 *   run devu-uvc 1 <n>  the colour pictures in the camera's frame size n:
 *                       1 1920 x 1080, 2 1280 x 720, 3 960 x 540,
 *                       4 640 x 480, 5 640 x 360; 9: depth only
 *
 * or, from the shell, "usb camera" and "usb l515"; "usb stop" ends them.
 * On the PC: tools/uvcview.py and tools/l515view.py.
 *
 * To the client each frame is a 32 byte header (struct frame_header) and
 * then the picture. Each stream has a thread that reads the camera and one
 * that sends, so that reading never waits for the network: when the sender
 * wants a frame it gets the one just completed; frames that arrive
 * meanwhile are not sent. The header's time is from one clock for both of
 * the L515's streams, so a client can pair a depth frame with the colour
 * picture nearest in time (tools/l515cloud.py does).
 */
#ifdef __USAGE
%C - USB video driver (UVC over bulk): a camera's pictures or the L515's depth frames over TCP

run %C 0      the first UVC camera: YUY2 640 x 480 on TCP port 5151 (PC: tools/uvcview.py)
run %C 1      Intel RealSense L515: depth 640 x 480 on TCP port 5150 (PC: tools/l515view.py)
              and its colour pictures, YUY2 640 x 360, on port 5151 (both: tools/l515cloud.py)
              and its calibration and motion sensor (accelerometer, gyro) on port 5152
run %C 1 <n>  the colour pictures in frame size n: 1 1920 x 1080, 2 1280 x 720, 3 960 x 540,
              4 640 x 480, 5 640 x 360 (default); 9: depth only
Needs io-usb, the USB server. The shell's "usb camera", "usb l515" and "usb stop" do the same.
#endif
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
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
#define L515_RGB_IF     5               /* the colour camera's */
#define L515_RGB_EP     0x85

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

/* One video stream: where it comes from, what it carries, and the frame
 * that its sender has. */
struct stream {
    const char *me;                     /* "uvc", "l515" or "l515 colour", before each line printed */
    const char *magic;
    int         port;
    unsigned    vs_if, ep, mps, burst;
    unsigned    frame_index;            /* the camera's number for the frame size */
    unsigned    width, height;          /* as sent */
    int         turn;                   /* the lidar's picture lies on its side: a quarter turn for the client */
    unsigned    frame_bytes, frame_room;
    uint8_t    *frame1, *frame2, *upright, *in;
    uint8_t *volatile out_frame;        /* the frame the sender has */
    volatile unsigned out_number, out_damaged, want_frame;
    volatile uint64_t out_time;
    sem_t       out_ready;
    int         usb, dev;
};

static unsigned le16(const uint8_t *p) { return p[0] | p[1] << 8; }
static unsigned le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (unsigned)p[3] << 24; }

static void *sender(void *arg)
{
    struct stream *s = arg;
    struct sockaddr_in any = { .sin_family = AF_INET, .sin_port = htons((uint16_t)s->port) };
    int l = socket(AF_INET, SOCK_STREAM, 0);
    if (l < 0 || bind(l, (struct sockaddr *)&any, sizeof(any)) < 0 || listen(l, 1) < 0) {
        printf("%s: cannot listen on port %d (error %d)\n", s->me, s->port, errno);
        return 0;
    }
    printf("%s: %s frames, %u x %u, on TCP port %d\n", s->me, s->magic, s->width, s->height, s->port);
    for (;;) {
        int c = accept(l, 0, 0);
        if (c < 0) {
            usleep(100000);
            continue;
        }
        unsigned sent = 0, first = 0;
        uint64_t start = ClockTime();
        for (;;) {
            s->want_frame = 1;
            sem_wait(&s->out_ready);
            const uint8_t *picture = s->out_frame;
            if (s->turn) {              /* 480 wide and 640 high as it comes: turned and mirrored, so that it
                                           is the picture the camera's calibration and its colour camera see */
                const uint16_t *in = (const uint16_t *)(const void *)s->out_frame;
                uint16_t *up = (uint16_t *)(void *)s->upright;
                const unsigned w = s->width, h = s->height;
                for (unsigned y = 0; y < h; y++)
                    for (unsigned x = 0; x < w; x++)
                        up[y * w + x] = in[(w - 1 - x) * h + (h - 1 - y)];
                picture = s->upright;
            }
            struct frame_header h = { { s->magic[0], s->magic[1], s->magic[2], s->magic[3] }, sizeof(h),
                                      (uint16_t)s->width, (uint16_t)s->height, s->out_number, s->frame_bytes,
                                      s->out_damaged, s->out_time / 1000 };
            if (send(c, &h, sizeof(h), 0) != (long)sizeof(h) ||
                send(c, picture, s->frame_bytes, 0) != (long)s->frame_bytes)
                break;
            if (!sent++)
                first = s->out_number;
        }
        close(c);
        unsigned long ms = (unsigned long)((ClockTime() - start) / 1000000);
        printf("%s: client gone: %u frames sent of %u in %lu ms\n", s->me, sent, s->out_number - first + 1, ms);
    }
}

/* Find the device on any controller and make it ours. */
static int find(int l515, const char *me, int *usb_out, int *controller_out, struct usb_device_info *found)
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
static long start_stream(struct stream *s, int open_pipe)
{
    const int usb = s->usb, dev = s->dev;
    const unsigned vs_if = s->vs_if, ep = s->ep;
    unsigned plen = 26;
    int r = open_pipe ? usbd_open_pipe(usb, dev, (uint8_t)ep, s->mps, s->burst) : 0;
    if (r < 0) {
        printf("%s: cannot open endpoint %02x (error %d)\n", s->me, ep, -r);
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
    pc[3] = (uint8_t)s->frame_index;
    pc[4] = 0x15; pc[5] = 0x16; pc[6] = 0x05; pc[7] = 0;        /* 333333 x 100 ns: 30 a second */
    int r2 = usbd_control(usb, dev, 0x21, 0x01, 1 << 8, (uint16_t)vs_if, pc, (uint16_t)plen);   /* SET_CUR */
    int r3 = usbd_control(usb, dev, 0xa1, 0x81, 1 << 8, (uint16_t)vs_if, pc, (uint16_t)plen);
    unsigned frame_size = le32(pc + 18), payload = le32(pc + 22);
    printf("%s: interface %u, endpoint %02x; probe (%u bytes) %d %d %d: format %u frame %u, interval %u, "
           "frame size %u, payload size %u\n", s->me, vs_if, ep, plen, r1, r2, r3, pc[2], pc[3], le32(pc + 4),
           frame_size, payload);
    if (frame_size != s->frame_bytes) {
        printf("%s: not %u x %u at 16 bits a pixel: giving up\n", s->me, s->width, s->height);
        return -1;
    }
    if (usbd_control(usb, dev, 0x21, 0x01, 2 << 8, (uint16_t)vs_if, pc, (uint16_t)plen) < 0) {  /* commit */
        printf("%s: commit failed\n", s->me);
        return -1;
    }
    if ((r = usbd_stream_start(usb, dev, (uint8_t)ep)) < 0) {
        printf("%s: cannot start the stream (error %d)\n", s->me, -r);
        return -1;
    }
    return payload;
}

/* Read one stream for as long as it runs, and hand each complete frame to
 * its sender when that wants one. */
static void *capture(void *arg)
{
    struct stream *s = arg;
    const char *me = s->me;
    const int usb = s->usb, dev = s->dev;
    const unsigned ep = s->ep;

    s->frame_bytes = s->width * s->height * 2;      /* both YUY2 and 16 bit depth */
    s->frame_room = s->frame_bytes + 65536;
    s->frame1 = malloc(s->frame_room);
    s->frame2 = malloc(s->frame_room);
    s->in = malloc(USB_STREAM_MAX);
    s->upright = s->turn ? malloc(s->frame_bytes) : 0;
    if (!s->frame1 || !s->frame2 || !s->in || (s->turn && !s->upright)) {
        printf("%s: no memory for the frames\n", me);
        return 0;
    }
    sem_init(&s->out_ready, 0, 0);
    pthread_t th;
    if (pthread_create(&th, 0, sender, s)) {
        printf("%s: cannot start the sender thread\n", me);
        return 0;
    }
    long payload = start_stream(s, 1);
    if (payload < 0)
        return 0;

    /* The stream is a row of payloads: a header (its length; flags: bit 0
     * toggles with every frame, bit 1 marks the frame's end), then data. A
     * payload ends with a short transfer or at `payload` bytes. The server
     * hands over the transfers as they came, many in one message. */
    uint8_t *in = s->in;
    uint8_t *frame = s->frame1;
    unsigned in_payload = 0, got = 0, frames = 0, payloads = 0, flags = 0, damaged = 0, dropped = 0;
    unsigned fid = 2, said = 0, reads = 0, restarts = 0;
    uint64_t start = ClockTime(), last_frame = start, total_bytes = 0;
    for (;;) {
        long n = usbd_stream_read(usb, dev, (uint8_t)ep, in, USB_STREAM_MAX);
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
            if (got + (len - hl) <= s->frame_room)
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
            if (got != s->frame_bytes) {
                damaged++;
            } else if (s->want_frame) {                         /* the sender takes this one */
                s->want_frame = 0;
                s->out_frame = frame;
                s->out_number = frames;
                s->out_damaged = damaged;
                s->out_time = last_frame;
                frame = frame == s->frame1 ? s->frame2 : s->frame1;
                sem_post(&s->out_ready);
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
            if ((payload = start_stream(s, 0)) < 0)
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
    return 0;
}

/* The L515's command channel ("hardware monitor", interface 6): 24 bytes
 * out on endpoint 0x01 (length, magic, opcode, four parameters), the answer
 * in on 0x81. The answer starts with the opcode again. */
/* Configuration 1, unless the device has it already. The L515 must not be
 * configured a second time: after that its motion sensor sends nothing
 * until the camera is reset. What a second SET_CONFIGURATION would do for
 * the endpoints (both ends start counting packets from zero) is done for
 * each endpoint where it is opened. */
static int configure(int usb, int dev)
{
    uint8_t now = 0;
    if (usbd_control(usb, dev, 0x80, 8, 0, 0, &now, 1) >= 0 && now == 1)
        return 0;
    return usbd_control(usb, dev, 0x00, 9, 1, 0, 0, 0);
}

static int hwm_open;
static long hwm(int usb, int dev, unsigned opcode, uint32_t p1, uint32_t p2, uint8_t *reply, unsigned max)
{
    if (!hwm_open) {
        usbd_control(usb, dev, 0x02, 1, 0, 0x01, 0, 0);         /* CLEAR_FEATURE(halt): packets count from zero */
        usbd_control(usb, dev, 0x02, 1, 0, 0x81, 0, 0);
        if (usbd_open_pipe(usb, dev, 0x01, 1024, 16) < 0 || usbd_open_pipe(usb, dev, 0x81, 1024, 16) < 0)
            return -1;
        hwm_open = 1;
    }
    uint8_t cmd[24] = { 20, 0, 0xab, 0xcd };
    memcpy(cmd + 4, &opcode, 4);
    memcpy(cmd + 8, &p1, 4);
    memcpy(cmd + 12, &p2, 4);
    long n = usbd_bulk(usb, dev, 0x01, cmd, sizeof(cmd), 1000);
    if (n < 0)
        return n;
    return usbd_bulk(usb, dev, 0x81, reply, max, 1000);
}

static void dump(const char *what, const uint8_t *p, long n)
{
    printf("%s: %ld bytes", what, n);
    for (long i = 0; i < n; i++)
        printf("%s%02x", i % 32 ? " " : "\n  ", p[i]);
    printf("\n");
}

/* The camera's own calibration, as its three tables come: depth intrinsics
 * (0x7f), colour intrinsics (0x81), depth to colour (0x82). Each is stored
 * as its length in four bytes and then the answer, opcode included. The PC
 * reads the numbers out (tools/l515cloud.py): they are floats. */
static uint8_t calib[1024];
static unsigned calib_len;

static void read_calibration(int usb, int dev)
{
    static const uint8_t table[3] = { 0x7f, 0x81, 0x82 };
    static uint8_t r[IO_USB_DATA_MAX];
    for (unsigned i = 0; i < 3; i++) {
        long n = hwm(usb, dev, table[i], 0, 0, r, sizeof(r));
        if (n < 8 || le32(r) != table[i] || calib_len + 4 + (unsigned)n > sizeof(calib)) {
            printf("l515: no calibration table 0x%02x (%ld)\n", table[i], n);
            n = 0;
        }
        uint32_t len = (uint32_t)n;
        memcpy(calib + calib_len, &len, 4);
        memcpy(calib + calib_len + 4, r, len);
        calib_len += 4 + len;
    }
    printf("l515: calibration read, %u bytes\n", calib_len);
}

/* The motion sensor: HID interface 7, reports on interrupt endpoint 0x8b.
 * Report 1 is the accelerometer (0.001 g a step), report 2 the gyro (0.1
 * degrees a second a step); 32 bytes each: id, state, the sensor's own time
 * in eight bytes, then x, y and z in 16 bits. A feature report switches a
 * sensor on (power state 2) and sets its interval in ms.
 *
 * Port 5152: first one record with the calibration (a frame header, magic
 * "CALB"), then these samples for as long as the client stays. */
#define IMU_IF      7
#define IMU_EP      0x8b
#define IMU_PORT    5152
struct imu_sample {
    uint8_t     kind;                   /* 1 accelerometer, 2 gyro */
    uint8_t     state;
    int16_t     x, y, z;
    uint64_t    time_us;                /* since boot, when the report was read */
    uint64_t    sensor_time;            /* the camera's own clock */
};
_Static_assert(sizeof(struct imu_sample) == 24, "the sample the PC programs expect");

static volatile int imu_client = -1;
static int imu_usb, imu_dev;

static int imu_power(int id, int on, unsigned hz)
{
    uint8_t f[9] = { (uint8_t)id };
    usbd_control(imu_usb, imu_dev, 0xa1, 0x01, (uint16_t)(0x0300 | id), IMU_IF, f, sizeof(f));   /* GET_REPORT */
    f[0] = (uint8_t)id;
    f[3] = on ? 2 : 6;                                  /* power state: D0 or D4 */
    f[5] = (uint8_t)(1000 / hz);
    f[6] = 0;
    int r = usbd_control(imu_usb, imu_dev, 0x21, 0x09, (uint16_t)(0x0300 | id), IMU_IF, f, sizeof(f));
    uint8_t g[9] = { 0 };
    usbd_control(imu_usb, imu_dev, 0xa1, 0x01, (uint16_t)(0x0300 | id), IMU_IF, g, sizeof(g));
    if (r < 0 || g[3] != (on ? 2 : 6))
        printf("l515: motion sensor %d: cannot switch it %s (%d, power state %u)\n", id, on ? "on" : "off", r, g[3]);
    return r;
}

static void *imu_accept(void *arg)
{
    (void)arg;
    struct sockaddr_in any = { .sin_family = AF_INET, .sin_port = htons(IMU_PORT) };
    int l = socket(AF_INET, SOCK_STREAM, 0);
    if (l < 0 || bind(l, (struct sockaddr *)&any, sizeof(any)) < 0 || listen(l, 1) < 0) {
        printf("l515: cannot listen on port %d (error %d)\n", IMU_PORT, errno);
        return 0;
    }
    printf("l515: calibration and motion samples on TCP port %d\n", IMU_PORT);
    for (;;) {
        int c = accept(l, 0, 0);
        if (c < 0) {
            usleep(100000);
            continue;
        }
        struct frame_header h = { { 'C', 'A', 'L', 'B' }, sizeof(h), 0, 0, 0, calib_len, 0, ClockTime() / 1000 };
        if (send(c, &h, sizeof(h), 0) != (long)sizeof(h) || send(c, calib, calib_len, 0) != (long)calib_len) {
            close(c);
            continue;
        }
        int old = imu_client;
        imu_client = c;
        if (old >= 0)
            close(old);
    }
}

static void *imu_read(void *arg)
{
    (void)arg;
    sleep(3);                           /* the video streams first */
    if (usbd_open_interrupt_pipe(imu_usb, imu_dev, IMU_EP, 64, 2) < 0 ||
        usbd_stream_start(imu_usb, imu_dev, IMU_EP) < 0) {
        printf("l515: cannot read the motion sensor's endpoint\n");
        return 0;
    }
    imu_power(1, 1, 100);
    imu_power(2, 1, 200);
    static uint8_t in[4096];
    unsigned long seen[3] = { 0, 0, 0 };
    for (;;) {
        long n = usbd_stream_read(imu_usb, imu_dev, IMU_EP, in, sizeof(in));
        if (n < (long)sizeof(struct usb_stream_head)) {
            usleep(100000);
            continue;
        }
        uint64_t now = ClockTime() / 1000;
        static struct imu_sample out[sizeof(in) / 32];
        unsigned k = 0;
        for (size_t at = sizeof(struct usb_stream_head); at + sizeof(struct usb_chunk) <= (size_t)n; ) {
            struct usb_chunk ch;
            memcpy(&ch, in + at, sizeof(ch));
            const uint8_t *p = in + at + sizeof(ch);
            at += sizeof(ch) + ((ch.len + 3) & ~3u);
            if (at > (size_t)n)
                break;
            if (ch.len < 16 || (p[0] != 1 && p[0] != 2) || k == sizeof(out) / sizeof(out[0]))
                continue;
            struct imu_sample *o = &out[k++];
            o->kind = p[0];
            o->state = p[1];
            memcpy(&o->sensor_time, p + 2, 8);
            o->x = (int16_t)le16(p + 10);
            o->y = (int16_t)le16(p + 12);
            o->z = (int16_t)le16(p + 14);
            o->time_us = now;
            if (seen[p[0]]++ == 0)
                printf("l515: first %s sample: %d %d %d\n", p[0] == 1 ? "accelerometer" : "gyro", o->x, o->y, o->z);
        }
        int c = imu_client;
        if (c >= 0 && k && send(c, out, k * sizeof(out[0]), 0) != (long)(k * sizeof(out[0]))) {
            if (imu_client == c)
                imu_client = -1;
            close(c);
        }
    }
}

/* devu-uvc 2 <opcode>: one command, its answer in hex.
 * devu-uvc 3: the motion sensor's HID report descriptor. */
static int probe(int usb, int dev)
{
    static uint8_t r[IO_USB_DATA_MAX];
    if (configure(usb, dev) < 0)
        printf("l515: SET_CONFIGURATION failed\n");
    if (__nsk_arg[0] == 2) {
        long n = hwm(usb, dev, (unsigned)__nsk_arg[1], 0, 0, r, sizeof(r));
        printf("l515: opcode 0x%x\n", (unsigned)__nsk_arg[1]);
        if (n < 0)
            printf("l515: no answer (%ld)\n", n);
        else
            dump("answer", r, n);
    } else {
        int n = usbd_control(usb, dev, 0x81, 6, 0x22 << 8, 7, r, 1000);
        if (n < 0)
            printf("l515: no report descriptor (%d)\n", n);
        else
            dump("report descriptor", r, n > 0 ? n : 1000);
    }
    usbd_detach(usb, dev);
    return 0;
}

int main(void)
{
    const int l515 = __nsk_arg[0] >= 1 && __nsk_arg[0] <= 3;
    const char *me = l515 ? "l515" : "uvc";
    pthread_setname_np(0, "devu-uvc");

    int usb, controller;
    struct usb_device_info info;
    if (find(l515, me, &usb, &controller, &info))
        return 1;
    int dev = info.dev;
    printf("%s: %04x:%04x %s, controller %d\n", me, info.vendor, info.product, info.name, controller);
    if (__nsk_arg[0] >= 2)
        return probe(usb, dev);

    /* where the stream is: the L515's is known, a camera's is in its descriptors */
    static struct stream main_stream, colour;
    struct stream *s = &main_stream;
    *s = (struct stream){ .me = me, .magic = l515 ? "L515" : "YUY2", .port = l515 ? 5150 : 5151,
                          .vs_if = L515_IF, .ep = L515_EP, .mps = 1024, .burst = 16, .frame_index = 1,
                          .width = 640, .height = 480, .turn = l515, .usb = usb, .dev = dev };
    if (!l515) {
        static uint8_t cfg[IO_USB_DATA_MAX];
        unsigned total;
        s->ep = 0;
        s->burst = 1;
        if (usbd_control(usb, dev, 0x80, 6, 2 << 8, 0, cfg, 9) < 0 || (total = le16(cfg + 2)) > sizeof(cfg) ||
            usbd_control(usb, dev, 0x80, 6, 2 << 8, 0, cfg, (uint16_t)total) < 0) {
            printf("uvc: cannot read the configuration descriptor\n");
            return 1;
        }
        int in_vs = 0;
        for (unsigned at = 9; at + 2 <= total && !s->ep; at += cfg[at]) {
            const uint8_t *p = cfg + at;
            if (p[0] < 2 || at + p[0] > total)
                break;
            if (p[1] == 4 && p[0] >= 9) {
                in_vs = p[5] == 0x0e && p[6] == 2;              /* video, streaming */
                if (in_vs)
                    s->vs_if = p[2];
            } else if (p[1] == 5 && p[0] >= 7 && in_vs && (p[3] & 3) == 2 && (p[2] & 0x80)) {
                s->ep = p[2];
                s->mps = le16(p + 4) & 0x7ff;
            }
        }
        if (!s->ep) {
            printf("uvc: no video stream on a bulk endpoint in this device\n");
            return 1;
        }
    }
    if (l515) {
        /* A driver that was stopped left the motion sensors on: off, until
         * the video streams run. On a camera that is not configured yet
         * this fails, and does not matter. */
        imu_usb = usb;
        imu_dev = dev;
        imu_power(1, 0, 100);
        imu_power(2, 0, 200);
    }
    if (configure(usb, dev) < 0) {
        printf("%s: SET_CONFIGURATION failed\n", me);
        return 1;
    }
    /* The L515's colour camera, a stream of its own with a thread of its own.
     * If it does not start, the depth frames come all the same. */
    static const uint16_t rgb_size[6][2] = { { 0, 0 }, { 1920, 1080 }, { 1280, 720 }, { 960, 540 },
                                             { 640, 480 }, { 640, 360 } };
    unsigned n = __nsk_arg[1] >= 1 && __nsk_arg[1] <= 5 ? (unsigned)__nsk_arg[1] : 5;
    if (l515) {
        read_calibration(usb, dev);
        imu_usb = usb;
        imu_dev = dev;
        pthread_t th;
        if (pthread_create(&th, 0, imu_accept, 0) || pthread_create(&th, 0, imu_read, 0))
            printf("l515: cannot start the motion sensor's threads\n");
    }
    if (l515 && __nsk_arg[1] != 9) {
        colour = (struct stream){ .me = "l515 colour", .magic = "YUY2", .port = 5151, .vs_if = L515_RGB_IF,
                                  .ep = L515_RGB_EP, .mps = 1024, .burst = 16, .frame_index = n,
                                  .width = rgb_size[n][0], .height = rgb_size[n][1], .usb = usb, .dev = dev };
        pthread_t th;
        if (pthread_create(&th, 0, capture, &colour))
            printf("l515: cannot start the colour stream's thread\n");
    }
    capture(s);
    usbd_detach(usb, dev);
    return 1;
}
