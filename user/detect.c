/*
 * detect: find people (and the other things an SSD model knows) in the
 * pictures of a USB camera, and show the picture with their boxes in the
 * terminal.
 *
 *     detect [--frames <n>] [--threshold <percent>] [--text] [--cpu] ...
 *
 * The pictures come from the camera driver over TCP, as tools/uvcview.py
 * gets them on a PC, here over the loopback interface: start the driver
 * first (ROCK 5B, a camera with a bulk stream in a USB 2 socket:
 * runio /proc/boot/devusb 0xfc880000 6). Each picture is 640 x 480, 8 bit
 * grey ("Y8  ") or YUY2.
 *
 * The model is an SSD MobileNet for 300 x 300 RGB pictures, as TensorFlow's
 * detect.tflite (coco_ssd_mobilenet_v1_1.0_quant): user/nn reads it, the
 * NPU of the ROCK 5B computes the convolutions it can (user/nn/rocket),
 * and the last step, which turns the network's numbers into boxes, runs on
 * the CPU. A grey picture is given to the model as R = G = B, after its
 * contrast has been stretched: such cameras are often dark indoors.
 *
 * The picture goes to the terminal with the kitty graphics protocol (as
 * user/kitty.c), half size, with a box drawn around each thing found, and
 * is drawn over the one before. Terminals that do not know the protocol
 * show nothing for it: use --text there.
 *
 * NSK has no signals: the program ends after --frames pictures, or with
 * "slay detect" from another shell.
 */
#ifdef __USAGE
%C - find people in the pictures of a USB camera; show picture and boxes in the terminal

%C [--model <file.tflite>] [--labels <file>] [--frames <n>] [--threshold <percent>]
   [--text] [--cpu] [--cols <n>] [--camera <address>] [--port <n>] [--file <picture>]
    --model       the SSD model (default /sd/detect.tflite)
    --labels      its class names, one a line (default /sd/labelmap.txt)
    --frames      stop after this many pictures (default: run until "slay detect")
    --threshold   show what the model is at least this sure of (default 50)
    --text        no picture, only the lines of text
    --cpu         do not use the NPU
    --cols        width of the picture in the terminal, in characters (default 64)
    --camera, --port   where the camera driver serves pictures (default 127.0.0.1, 5151)
    --file        one picture from a file instead: 640 x 480 raw, 8 bit grey or YUY2
Start the camera driver first: runio /proc/boot/devusb 0xfc880000 6  (see "use devusb").
The picture needs a terminal with the kitty graphics protocol (kitty, Ghostty, WezTerm).
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "nn/nn.h"
#include "nn/rocket/rocket.h"

#define CAM_W   640
#define CAM_H   480
#define OUT_W   (CAM_W / 2)             /* the picture for the terminal */
#define OUT_H   (CAM_H / 2)
#define LINES   6                       /* of text under the picture */

struct frame_header {                   /* as the camera driver sends it (user/devusb.c) */
    char        magic[4];               /* "Y8  " or "YUY2" */
    uint32_t    header_bytes;
    uint16_t    width, height;
    uint32_t    number, bytes, damaged;
    uint64_t    time_us;
};

static uint8_t raw[CAM_W * CAM_H * 2];
static uint8_t rgb[CAM_W * CAM_H * 3];
static uint8_t small[OUT_W * OUT_H * 3];

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000;
}

static void *read_file(const char *path, size_t *size)
{
    int fd = open(path, O_RDONLY);
    size_t room = 1 << 16, n = 0;
    char *buf = fd < 0 ? 0 : malloc(room);
    while (buf) {
        if (n + 1 >= room) {
            char *bigger = realloc(buf, room *= 2);
            if (!bigger) {
                free(buf);
                buf = 0;
                break;
            }
            buf = bigger;
        }
        long r = read(fd, buf + n, room - n - 1);
        if (r < 0) {
            free(buf);
            buf = 0;
        }
        if (r <= 0)
            break;
        n += (size_t)r;
    }
    if (fd >= 0)
        close(fd);
    if (buf)
        buf[n] = 0;
    *size = n;
    return buf;
}

static int read_all(int fd, void *buf, size_t size)
{
    size_t done = 0;
    while (done < size) {
        long r = recv(fd, (char *)buf + done, size - done, 0);
        if (r <= 0)
            return -1;
        done += (size_t)r;
    }
    return 0;
}

static void write_all(const char *buf, size_t size)
{
    while (size) {
        long r = write(1, buf, size > 4096 ? 4096 : size);
        if (r <= 0)
            return;
        buf += r;
        size -= (size_t)r;
    }
}

static int clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

/* The camera's picture as RGB. Grey: stretched so that the darkest and the
 * brightest hundredth of the pixels end at black and white. */
static void to_rgb(int grey)
{
    if (grey) {
        unsigned hist[256] = { 0 }, sum = 0, lo = 0, hi = 255;
        for (unsigned i = 0; i < CAM_W * CAM_H; i += 7)
            hist[raw[i]]++;
        const unsigned total = (CAM_W * CAM_H + 6) / 7;
        for (lo = 0, sum = 0; lo < 255 && (sum += hist[lo]) < total / 100; lo++)
            ;
        for (hi = 255, sum = 0; hi > lo && (sum += hist[hi]) < total / 100; hi--)
            ;
        if (hi < lo + 16)
            hi = lo + 16;
        uint8_t map[256];
        for (unsigned v = 0; v < 256; v++)
            map[v] = (uint8_t)clamp8(((int)v - (int)lo) * 255 / (int)(hi - lo));
        for (unsigned i = 0; i < CAM_W * CAM_H; i++)
            rgb[3 * i] = rgb[3 * i + 1] = rgb[3 * i + 2] = map[raw[i]];
        return;
    }
    for (unsigned i = 0; i < CAM_W * CAM_H / 2; i++) {          /* YUY2: Y0 U Y1 V, BT.601 */
        const int u = raw[4 * i + 1] - 128, v = raw[4 * i + 3] - 128;
        for (unsigned k = 0; k < 2; k++) {
            const int y = raw[4 * i + 2 * k];
            uint8_t *p = rgb + 3 * (2 * i + k);
            p[0] = (uint8_t)clamp8(y + (1436 * v >> 10));
            p[1] = (uint8_t)clamp8(y - ((352 * u + 731 * v) >> 10));
            p[2] = (uint8_t)clamp8(y + (1815 * u >> 10));
        }
    }
}

/* The picture at the model's size: every pixel the mean of the four camera
 * pixels around its place. The picture is squeezed, not cut: boxes come
 * back as fractions of the picture, so nothing has to be undone. */
static void to_model(uint8_t *out, int w, int h)
{
    for (int y = 0; y < h; y++) {
        int sy = y * CAM_H / h;
        if (sy > CAM_H - 2)
            sy = CAM_H - 2;
        for (int x = 0; x < w; x++) {
            int sx = x * CAM_W / w;
            if (sx > CAM_W - 2)
                sx = CAM_W - 2;
            const uint8_t *p = rgb + 3 * (sy * CAM_W + sx);
            for (int c = 0; c < 3; c++)
                out[3 * (y * w + x) + c] = (uint8_t)((p[c] + p[3 + c] + p[3 * CAM_W + c] + p[3 * CAM_W + 3 + c] + 2) >> 2);
        }
    }
}

static void to_small(void)
{
    for (int y = 0; y < OUT_H; y++)
        for (int x = 0; x < OUT_W; x++) {
            const uint8_t *p = rgb + 3 * (2 * y * CAM_W + 2 * x);
            for (int c = 0; c < 3; c++)
                small[3 * (y * OUT_W + x) + c] = (uint8_t)((p[c] + p[3 + c] + p[3 * CAM_W + c] + p[3 * CAM_W + 3 + c] + 2) >> 2);
        }
}

static void dot(int x, int y, const uint8_t *colour)
{
    if (x >= 0 && x < OUT_W && y >= 0 && y < OUT_H)
        memcpy(small + 3 * (y * OUT_W + x), colour, 3);
}

/* A frame two pixels thick; the corners are given as fractions of the picture. */
static void draw_box(const float *b, const uint8_t *colour)
{
    int y0 = (int)(b[0] * OUT_H), x0 = (int)(b[1] * OUT_W), y1 = (int)(b[2] * OUT_H), x1 = (int)(b[3] * OUT_W);
    y0 = y0 < 0 ? 0 : y0, x0 = x0 < 0 ? 0 : x0;
    y1 = y1 > OUT_H - 1 ? OUT_H - 1 : y1, x1 = x1 > OUT_W - 1 ? OUT_W - 1 : x1;
    for (int t = 0; t < 2; t++) {
        for (int x = x0; x <= x1; x++)
            dot(x, y0 + t, colour), dot(x, y1 - t, colour);
        for (int y = y0; y <= y1; y++)
            dot(x0 + t, y, colour), dot(x1 - t, y, colour);
    }
}

/* The small picture to the terminal: kitty graphics protocol, raw RGB in
 * base64, in chunks. Image 1, placement 1: it takes the place of the one
 * before. C=1: the cursor stays; q=2: the terminal sends no answer (it
 * would arrive as typing). */
static void send_picture(int cols, int rows)
{
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static char out[OUT_W * OUT_H * 4 + OUT_W * OUT_H / 16 + 4096];
    size_t n = 0;
    const size_t total = sizeof(small);
    for (size_t at = 0; at < total; at += 3072) {
        const size_t len = total - at > 3072 ? 3072 : total - at;
        const int more = at + len < total;
        if (!at)
            n += (size_t)snprintf(out + n, 128, "\033_Ga=T,f=24,s=%d,v=%d,i=1,p=1,c=%d,r=%d,C=1,q=2,m=%d;",
                                  OUT_W, OUT_H, cols, rows, more);
        else
            n += (size_t)snprintf(out + n, 32, "\033_Gm=%d;", more);
        for (size_t i = 0; i < len; i += 3) {
            const uint8_t *p = small + at + i;
            const unsigned v = (unsigned)p[0] << 16 | (unsigned)p[1] << 8 | p[2];      /* the size is a multiple of 3 */
            out[n++] = b64[v >> 18];
            out[n++] = b64[(v >> 12) & 63];
            out[n++] = b64[(v >> 6) & 63];
            out[n++] = b64[v & 63];
        }
        out[n++] = '\033';
        out[n++] = '\\';
    }
    write_all(out, n);
}

static const char *label(char **labels, int nlabels, int cls)
{
    /* the label file starts with a line for "nothing" ("???"), class 0 is the line after */
    return cls + 1 >= 0 && cls + 1 < nlabels ? labels[cls + 1] : "?";
}

static int detect(int argc, char **argv)
{
    const char *model_path = "/sd/detect.tflite", *labels_path = "/sd/labelmap.txt", *camera = "127.0.0.1";
    const char *file = 0;
    int frames = 0, threshold = 50, text = 0, cpu = 0, cols = 64, port = 5151;
    for (int i = 1; i < argc; i++) {
        const char *value = i + 1 < argc ? argv[i + 1] : 0;
        if (!strcmp(argv[i], "--model") && value) model_path = value, i++;
        else if (!strcmp(argv[i], "--labels") && value) labels_path = value, i++;
        else if (!strcmp(argv[i], "--camera") && value) camera = value, i++;
        else if (!strcmp(argv[i], "--file") && value) file = value, i++;
        else if (!strcmp(argv[i], "--port") && value) port = atoi(value), i++;
        else if (!strcmp(argv[i], "--frames") && value) frames = atoi(value), i++;
        else if (!strcmp(argv[i], "--threshold") && value) threshold = atoi(value), i++;
        else if (!strcmp(argv[i], "--cols") && value) cols = atoi(value), i++;
        else if (!strcmp(argv[i], "--text")) text = 1;
        else if (!strcmp(argv[i], "--cpu")) cpu = 1;
        else {
            printf("usage: detect [--model <file.tflite>] [--labels <file>] [--frames <n>] [--threshold <percent>]\n"
                   "              [--text] [--cpu] [--cols <n>] [--camera <address>] [--port <n>] [--file <picture>]\n");
            return 1;
        }
    }
    if (cols < 16 || cols > 200)
        cols = 64;
    const int rows = cols * 3 / 8;              /* 4 : 3, in cells twice as high as wide */

    size_t size, labels_size;
    char error[160];
    void *model_file = read_file(model_path, &size);
    if (!model_file) {
        printf("detect: cannot read the model %s\n", model_path);
        return 1;
    }
    nn_model *m = nn_load(model_file, size, error, sizeof(error));
    if (!m) {
        printf("detect: %s: %s\n", model_path, error);
        return 1;
    }
    const struct nn_tensor_info *in = nn_input(m, 0);
    if (nn_input_count(m) != 1 || in->type != NN_UINT8 || in->ndims != 4 || in->dims[3] != 3 ||
        nn_output_count(m) != 4 || nn_output(m, 0)->type != NN_FLOAT32) {
        printf("detect: %s is not an SSD model for uint8 RGB pictures with the detection step at its end\n", model_path);
        return 1;
    }
    const int most = (int)(nn_output(m, 1)->bytes / 4);
    char *labels_text = read_file(labels_path, &labels_size), *labels[128];
    int nlabels = 0;
    for (char *line = labels_text ? strtok(labels_text, "\r\n") : 0; line && nlabels < 128; line = strtok(0, "\r\n"))
        labels[nlabels++] = line;
    if (!labels_text)
        printf("detect: no class names (%s cannot be read): numbers instead\n", labels_path);

    /* The NPU: with the plan next to the model (see rocket.h), or, when
     * there is none yet, after one made from the first picture. */
    int npu = 0, planned = 0;
    char plan_path[256];
    snprintf(plan_path, sizeof(plan_path), "%s.npu", model_path);
    if (!cpu) {
        const char *bad = rocket_open();
        if (bad) {
            printf("detect: the NPU cannot be used (%s): computing on the CPU\n", bad);
        } else {
            size_t n;
            char *plan = read_file(plan_path, &n);
            planned = plan && rocket_plan_parse(plan, size, nn_operation_count(m)) == 0;
            free(plan);
            npu = 1;
        }
    }
    printf("detect: %s, %d x %d%s\n", model_path, in->dims[2], in->dims[1],
           !npu ? ", on the CPU" : planned ? "" : "; the first picture sets up the NPU, some seconds");

    int sock = -1;
    if (!file) {
        struct sockaddr_in to;
        memset(&to, 0, sizeof(to));
        to.sin_family = AF_INET;
        to.sin_port = htons((uint16_t)port);
        to.sin_addr.s_addr = inet_addr(camera);
        sock = socket(AF_INET, SOCK_STREAM, 0);
        if (sock < 0 || connect(sock, (struct sockaddr *)&to, sizeof(to)) < 0) {
            printf("detect: no camera driver at %s port %d (error %d). Start it first:\n"
                   "        runio /proc/boot/devusb 0xfc880000 6\n", camera, port, errno);
            return 1;
        }
    }

    static const uint8_t green[3] = { 0, 255, 0 }, yellow[3] = { 255, 220, 0 };
    uint64_t started = now_us();
    int done = 0;
    for (; !frames || done < frames; done++) {
        int grey;
        unsigned number = (unsigned)done + 1;
        uint64_t t0 = now_us();
        if (file) {
            size_t n;
            uint8_t *data = read_file(file, &n);
            if (!data || (n != CAM_W * CAM_H && n != CAM_W * CAM_H * 2)) {
                printf("detect: %s is not a raw %d x %d picture (8 bit grey or YUY2)\n", file, CAM_W, CAM_H);
                return 1;
            }
            grey = n == CAM_W * CAM_H;
            memcpy(raw, data, n);
            free(data);
            frames = 1;
        } else {
            struct frame_header h;
            if (read_all(sock, &h, sizeof(h))) {
                printf("detect: the camera driver closed the connection\n");
                break;
            }
            grey = !memcmp(h.magic, "Y8  ", 4);
            if ((!grey && memcmp(h.magic, "YUY2", 4)) || h.width != CAM_W || h.height != CAM_H ||
                h.header_bytes != sizeof(h) || h.bytes != (grey ? 1u : 2u) * CAM_W * CAM_H) {
                printf("detect: not a %d x %d grey or YUY2 picture from the camera driver\n", CAM_W, CAM_H);
                break;
            }
            if (read_all(sock, raw, h.bytes)) {
                printf("detect: the camera driver closed the connection\n");
                break;
            }
            number = h.number;
        }
        uint64_t t1 = now_us();
        to_rgb(grey);
        to_model(nn_input_data(m, 0), in->dims[2], in->dims[1]);
        if (npu == 1) {                         /* first picture: the NPU takes its part of the model */
            if (!planned) {
                nn_model *reference = nn_load(model_file, size, error, sizeof(error));
                const char *bad = "no memory";
                if (reference) {
                    memcpy(nn_input_data(reference, 0), nn_input_data(m, 0), in->bytes);
                    bad = nn_invoke(reference) ? nn_error(reference) : rocket_calibrate(model_file, size, reference, 0);
                }
                static char plan[ROCKET_PLAN_MAX * 8 + 128];
                int n = bad ? -1 : rocket_plan_text(plan, sizeof(plan), size, nn_operation_count(m));
                FILE *f = n > 0 ? fopen(plan_path, "w") : 0;
                if (bad)
                    printf("detect: NPU: %s\n", bad);
                else if (!f || fwrite(plan, 1, (size_t)n, f) != (size_t)n)
                    printf("detect: cannot write %s: the NPU is set up again next time\n", plan_path);
                if (f)
                    fclose(f);
                if (reference)
                    nn_free(reference);
            }
            int taken = nn_set_delegate(m, rocket_delegate(), 0);
            if (taken < 0 || *nn_error(m))
                printf("detect: NPU: %s\n", nn_error(m));
            printf("detect: %d of %d operations on the NPU\n", taken < 0 ? 0 : taken, nn_operation_count(m));
            npu = 2;
        }
        uint64_t t2 = now_us();
        if (nn_invoke(m)) {
            printf("detect: %s\n", nn_error(m));
            break;
        }
        uint64_t t3 = now_us();
        const float *boxes = nn_output_data(m, 0), *classes = nn_output_data(m, 1), *scores = nn_output_data(m, 2);
        int count = (int)*(const float *)nn_output_data(m, 3), shown = 0, people = 0;
        if (count > most)
            count = most;

        static char lines[LINES][160];
        memset(lines, 0, sizeof(lines));
        if (!text)
            to_small();
        for (int i = 0; i < count; i++) {
            if (scores[i] * 100 < (float)threshold)
                continue;
            const int cls = (int)classes[i], person = cls == 0;
            people += person;
            if (!text)
                draw_box(boxes + 4 * i, person ? green : yellow);
            if (shown < LINES - 1)
                snprintf(lines[1 + shown], sizeof(lines[0]), "  %s%-12s\033[0m %3d %%   left %3d %%, top %3d %%, %3d %% wide, %3d %% high",
                         person ? "\033[32m" : "\033[33m", label(labels, nlabels, cls), (int)(scores[i] * 100 + 0.5f),
                         (int)(boxes[4 * i + 1] * 100), (int)(boxes[4 * i] * 100),
                         (int)((boxes[4 * i + 3] - boxes[4 * i + 1]) * 100), (int)((boxes[4 * i + 2] - boxes[4 * i]) * 100));
            shown++;
        }
        snprintf(lines[0], sizeof(lines[0]), "picture %u: %d %s, %d thing%s in all; model %lu ms, picture read in %lu ms, prepared in %lu ms",
                 number, people, people == 1 ? "person" : "people", shown, shown == 1 ? "" : "s",
                 (unsigned long)((t3 - t2) / 1000), (unsigned long)((t1 - t0) / 1000), (unsigned long)((t2 - t1) / 1000));

        /* Room for the picture and the text is made once; after that the
         * cursor goes back up to it and everything is drawn over. */
        char move[64];
        int n = 0;
        if (!text) {
            if (!done) {
                for (int i = 0; i < rows + LINES; i++)
                    write_all("\n", 1);
            }
            n = snprintf(move, sizeof(move), "\033[%dA\r", rows + LINES);
            write_all(move, (size_t)n);
            send_picture(cols, rows);
            n = snprintf(move, sizeof(move), "\033[%dB\r", rows);
            write_all(move, (size_t)n);
        }
        for (int i = 0; i < (text ? 1 + (shown < LINES - 1 ? shown : LINES - 1) : LINES); i++) {
            if (!text)
                write_all("\033[2K", 4);
            write_all(lines[i], strlen(lines[i]));
            write_all("\n", 1);
        }
    }
    if (sock >= 0)
        close(sock);
    const uint64_t took = now_us() - started;
    if (done)
        printf("detect: %d picture%s in %lu ms, %lu ms each\n", done, done == 1 ? "" : "s",
               (unsigned long)(took / 1000), (unsigned long)(took / 1000 / (unsigned)done));
    nn_free(m);
    free(model_file);
    return 0;
}

#ifdef NN_HOST
int main(int argc, char **argv)
{
    return detect(argc, argv);
}
#else
#include <nsk.h>
#include "neutrino.h"

int main(void)
{
    static char line[256];
    static char *argv[24];
    int argc = 0;
    if (nsk_cmdline(line, sizeof(line)) < 0)
        line[0] = 0;
    for (char *word = strtok(line, " \t"); word && argc < 23; word = strtok(0, " \t"))
        argv[argc++] = word;
    if (!argc)
        argv[argc++] = "detect";
    return detect(argc, argv);
}
#endif
