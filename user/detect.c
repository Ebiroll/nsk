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
#include "campic.h"
#include "nn/nn.h"
#include "nn/rocket/rocket.h"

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
    if (!file && (sock = camera_open("detect", camera, port)) < 0)
        return 1;

    static const uint8_t green[3] = { 0, 255, 0 }, yellow[3] = { 255, 220, 0 };
    uint64_t started = now_us();
    int done = 0;
    for (; !frames || done < frames; done++) {
        unsigned number = (unsigned)done + 1;
        uint64_t t0 = now_us();
        const int grey = camera_read("detect", sock, file, &number);
        if (grey < 0)
            break;
        if (file)
            frames = 1;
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
                draw_box(boxes + 4 * i, person ? green : yellow),
                draw_label(boxes + 4 * i, label(labels, nlabels, cls), (int)(scores[i] * 100 + 0.5f),
                           person ? green : yellow);
            if (shown < LINES - 1)
                snprintf(lines[1 + shown], sizeof(lines[0]), "  %s%-12s\033[0m %3d %%   left %3d %%, top %3d %%, %3d %% wide, %3d %% high",
                         person ? "\033[32m" : "\033[33m", label(labels, nlabels, cls), (int)(scores[i] * 100 + 0.5f),
                         (int)(boxes[4 * i + 1] * 100), (int)(boxes[4 * i] * 100),
                         (int)((boxes[4 * i + 3] - boxes[4 * i + 1]) * 100), (int)((boxes[4 * i + 2] - boxes[4 * i]) * 100));
            shown++;
        }
        /* under the picture a short line, to fit a narrow window */
        snprintf(lines[0], sizeof(lines[0]), text ? "picture %u: %d %s, %d thing%s in all; model %lu ms, picture read in %lu ms, prepared in %lu ms"
                                                  : "picture %u: %d %s, %d thing%s in all; model %lu ms",
                 number, people, people == 1 ? "person" : "people", shown, shown == 1 ? "" : "s",
                 (unsigned long)((t3 - t2) / 1000), (unsigned long)((t1 - t0) / 1000), (unsigned long)((t2 - t1) / 1000));

        show(lines, 1 + (shown < LINES - 1 ? shown : LINES - 1), text, !done, cols, rows);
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
