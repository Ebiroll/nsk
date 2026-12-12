/*
 * skeleton: find people in the pictures of a USB camera, and show the
 * picture with a box around each and their skeleton in the terminal.
 *
 *     skeleton [--frames <n>] [--threshold <percent>] [--text] ...
 *
 * The model is a pose model (pose.h): by default PoseNet, TensorFlow's
 * open one (Apache 2.0), as /sd/posenet.tflite:
 *   https://storage.googleapis.com/download.tensorflow.org/models/tflite/posenet_mobilenet_v1_100_257x257_multi_kpt_stripped.tflite
 * An Ultralytics pose model with its selection step inside works as well
 * (--model). Both give COCO's 17 points for each person.
 *
 * They are float models: user/nn computes them on the CPU (nn_float.h); the
 * NPU of the ROCK 5B only does 8-bit models. Camera and terminal are as for
 * detect (campic.h): start the camera driver first, and use a terminal with
 * the kitty graphics protocol, or --text.
 *
 * The camera's 4 : 3 picture is put into the model's square one unsqueezed,
 * with grey bars above and below.
 *
 * santa.c is this program with another name and --hats on.
 */
#ifndef PROGRAM
#define PROGRAM "skeleton"
#define HATS 0
#ifdef __USAGE
%C - find people and their skeletons in the pictures of a USB camera; show them in the terminal

%C [--model <file.tflite>] [--frames <n>] [--threshold <percent>] [--points <percent>] [--hats]
   [--text] [--threads <n>] [--cols <n>] [--camera <address>] [--port <n>] [--file <picture>]
    --model       the pose model (default /sd/posenet.tflite: PoseNet; or an Ultralytics pose model)
    --frames      stop after this many pictures (default: run until "slay skeleton")
    --threshold   show the people the model is at least this sure of (default 25)
    --points      draw the points of a skeleton it is at least this sure of (default 40)
    --hats        a red hat on every head (see "use santa")
    --text        no picture, only the lines of text
    --threads     compute in this many threads (default 4, one for each core)
    --cols        width of the picture in the terminal, in characters (default 64)
    --show        draw at most this many pictures a second (default 4; 0: all)
    --camera, --port   where the camera driver serves pictures (default 127.0.0.1, 5151)
    --file        one picture from a file instead: 640 x 480 raw, 8 bit grey or YUY2
Start the camera driver first: runio /proc/boot/devusb 0xfc880000 6  (see "use devusb").
The picture needs a terminal with the kitty graphics protocol (kitty, Ghostty, WezTerm).
#endif
#endif
#include "pose.h"

static const uint8_t bones[][2] = {             /* COCO's 17 points */
    { 5, 7 }, { 7, 9 }, { 11, 13 }, { 13, 15 }, { 5, 11 }, { 1, 3 }, { 0, 1 },          /* the left side */
    { 6, 8 }, { 8, 10 }, { 12, 14 }, { 14, 16 }, { 6, 12 }, { 2, 4 }, { 0, 2 },         /* the right side */
    { 5, 6 }, { 11, 12 },                                                               /* across */
};

/* ---- the hat ---- */

static void fill_triangle(float x0, float y0, float x1, float y1, float x2, float y2, const uint8_t *colour)
{
    float lo_y = y0 < y1 ? (y0 < y2 ? y0 : y2) : (y1 < y2 ? y1 : y2), hi_y = y0 > y1 ? (y0 > y2 ? y0 : y2) : (y1 > y2 ? y1 : y2);
    float lo_x = x0 < x1 ? (x0 < x2 ? x0 : x2) : (x1 < x2 ? x1 : x2), hi_x = x0 > x1 ? (x0 > x2 ? x0 : x2) : (x1 > x2 ? x1 : x2);
    const float area = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
    if (area > -0.01f && area < 0.01f)
        return;
    lo_y = lo_y < 0 ? 0 : lo_y, hi_y = hi_y > OUT_H - 1 ? OUT_H - 1 : hi_y;
    lo_x = lo_x < 0 ? 0 : lo_x, hi_x = hi_x > OUT_W - 1 ? OUT_W - 1 : hi_x;
    for (int y = (int)lo_y; y <= (int)hi_y; y++)
        for (int x = (int)lo_x; x <= (int)hi_x; x++) {
            const float px = (float)x + 0.5f, py = (float)y + 0.5f;
            const float a = ((x1 - px) * (y2 - py) - (x2 - px) * (y1 - py)) / area;
            const float b = ((x2 - px) * (y0 - py) - (x0 - px) * (y2 - py)) / area;
            if (a >= 0 && b >= 0 && a + b <= 1)
                dot(x, y, colour);
        }
}

static void fill_circle(float cx, float cy, float r, const uint8_t *colour)
{
    for (int y = (int)(cy - r); y <= (int)(cy + r) + 1; y++)
        for (int x = (int)(cx - r); x <= (int)(cx + r) + 1; x++) {
            const float dx = (float)x + 0.5f - cx, dy = (float)y + 0.5f - cy;
            if (dx * dx + dy * dy <= r * r && x >= 0 && x < OUT_W && y >= 0 && y < OUT_H)
                dot(x, y, colour);
        }
}

static float root(float v)                      /* the square root: Newton's steps from a guess */
{
    float r = v > 1 ? v / 2 : 1;
    if (v <= 0)
        return 0;
    for (int i = 0; i < 12; i++)
        r = (r + v / r) / 2;
    return r;
}

/* A Father Christmas hat on a head, drawn into the small picture: a white
 * band above the eyes, as wide as the head and turned as the head is, a red
 * cone that falls to one side, and a white ball at its end. Needs both
 * eyes. Returns 1 if it drew one. */
static int draw_hat(const struct person *p, float least)
{
    static const uint8_t red[3] = { 215, 20, 30 }, dark[3] = { 150, 10, 20 }, white[3] = { 250, 250, 250 }, shade[3] = { 205, 210, 220 };
    if (p->sure[LEFT_EYE] < least || p->sure[RIGHT_EYE] < least)
        return 0;
    const float lx = p->x[LEFT_EYE] * OUT_W, ly = p->y[LEFT_EYE] * OUT_H;
    const float rx = p->x[RIGHT_EYE] * OUT_W, ry = p->y[RIGHT_EYE] * OUT_H;
    const float cx = (lx + rx) / 2, cy = (ly + ry) / 2;
    float ux = lx - rx, uy = ly - ry;                   /* along the eyes */
    const float eyes = root(ux * ux + uy * uy);
    if (eyes < 1)
        return 0;
    ux /= eyes, uy /= eyes;
    float w = eyes * 2.6f;                              /* the head's width: between the ears if it sees them */
    if (p->sure[LEFT_EAR] >= least && p->sure[RIGHT_EAR] >= least) {
        const float ex = (p->x[LEFT_EAR] - p->x[RIGHT_EAR]) * OUT_W, ey = (p->y[LEFT_EAR] - p->y[RIGHT_EAR]) * OUT_H;
        const float ears = root(ex * ex + ey * ey);
        if (ears > w * 0.6f && ears < w * 1.8f)
            w = ears * 1.15f;
    }
    if (w < 10)
        w = 10;
    float vx = uy, vy = -ux;                            /* up: away from the nose, or up in the picture */
    if (p->sure[NOSE] >= least ? vx * (p->x[NOSE] * OUT_W - cx) + vy * (p->y[NOSE] * OUT_H - cy) > 0 : vy > 0)
        vx = -vx, vy = -vy;
    const float bx = cx + vx * w * 0.45f, by = cy + vy * w * 0.45f;     /* the band's middle: the forehead */
    const float half = w * 0.56f, thick = w * 0.12f;
    /* the cone: from the band up and over to one side */
    const float tx = bx + vx * w * 0.95f + ux * w * 0.62f, ty = by + vy * w * 0.95f + uy * w * 0.62f;
    const float mx = bx + vx * w * 0.80f - ux * w * 0.05f, my = by + vy * w * 0.80f - uy * w * 0.05f;
    fill_triangle(bx - ux * half * 0.92f, by - uy * half * 0.92f, bx + ux * half * 0.92f, by + uy * half * 0.92f, mx, my, red);
    fill_triangle(bx + ux * half * 0.92f, by + uy * half * 0.92f, mx, my, tx, ty, dark);
    fill_triangle(bx + ux * half * 0.2f, by + uy * half * 0.2f, mx, my, tx, ty, red);
    /* the band */
    const float ax = bx - ux * half, ay = by - uy * half, ex = bx + ux * half, ey = by + uy * half;
    fill_triangle(ax - vx * thick, ay - vy * thick, ex - vx * thick, ey - vy * thick, ex + vx * thick, ey + vy * thick, white);
    fill_triangle(ax - vx * thick, ay - vy * thick, ex + vx * thick, ey + vy * thick, ax + vx * thick, ay + vy * thick, white);
    fill_circle(ax, ay, thick, white);
    fill_circle(ex, ey, thick, white);
    fill_triangle(ax - vx * thick, ay - vy * thick, ex - vx * thick, ey - vy * thick, ex - vx * thick * 0.5f, ey - vy * thick * 0.5f, shade);
    fill_triangle(ax - vx * thick, ay - vy * thick, ex - vx * thick * 0.5f, ey - vy * thick * 0.5f, ax - vx * thick * 0.5f, ay - vy * thick * 0.5f, shade);
    /* the ball */
    fill_circle(tx, ty, w * 0.17f, shade);
    fill_circle(tx - w * 0.02f, ty - w * 0.02f, w * 0.14f, white);
    return 1;
}

static int skeleton(int argc, char **argv)
{
#ifdef POSE_RKNN
    const char *model_path = "/sd/rknn/posenet.rknn", *camera = "127.0.0.1", *file = 0;
    int frames = 0, threshold = 25, sure = 40, text = 0, cols = 64, port = 5151, threads = 3, hats = HATS, lines_on = !HATS;
#else
    const char *model_path = "/sd/posenet.tflite", *camera = "127.0.0.1", *file = 0;
    int frames = 0, threshold = 25, sure = 40, text = 0, cols = 64, port = 5151, threads = 4, hats = HATS, lines_on = !HATS;
#endif
    unsigned long model_sum = 0, npu_sum = 0;
    int show_rate = 4, shown = 0;               /* pictures a second to the terminal */
    uint64_t last_shown = 0;
    for (int i = 1; i < argc; i++) {
        const char *value = i + 1 < argc ? argv[i + 1] : 0;
        if (!strcmp(argv[i], "--model") && value) model_path = value, i++;
        else if (!strcmp(argv[i], "--camera") && value) camera = value, i++;
        else if (!strcmp(argv[i], "--file") && value) file = value, i++;
        else if (!strcmp(argv[i], "--port") && value) port = atoi(value), i++;
        else if (!strcmp(argv[i], "--frames") && value) frames = atoi(value), i++;
        else if (!strcmp(argv[i], "--threshold") && value) threshold = atoi(value), i++;
        else if (!strcmp(argv[i], "--points") && value) sure = atoi(value), i++;
        else if (!strcmp(argv[i], "--cols") && value) cols = atoi(value), i++;
        else if (!strcmp(argv[i], "--text")) text = 1;
        else if (!strcmp(argv[i], "--hats")) hats = 1;
        else if (!strcmp(argv[i], "--skeleton")) lines_on = 1;
        else if (!strcmp(argv[i], "--threads") && value) threads = atoi(value), i++;
#ifdef POSE_RKNN
        else if (!strcmp(argv[i], "--verbose")) pose_verbose = 1;
#endif
        else if (!strcmp(argv[i], "--show") && value) show_rate = atoi(value), i++;
        else if (!strcmp(argv[i], "--cores") && value) threads = atoi(value), i++;      /* santa_rknn: NPU cores */
        else {
            printf("usage: " PROGRAM " [--model <file.tflite>] [--frames <n>] [--threshold <percent>] [--points <percent>] [--hats]\n"
                   "                [--skeleton] [--text] [--threads <n>] [--cols <n>] [--camera <address>] [--port <n>] [--file <picture>]\n");
            return 1;
        }
    }
    if (cols < 16 || cols > 200)
        cols = 64;
    const int rows = cols * 3 / 8;              /* 4 : 3, in cells twice as high as wide */

    static struct pose pose;
    if (pose_open(&pose, PROGRAM, model_path, threads))
        return 1;
    int sock = -1;
    if (!file && (sock = camera_open(PROGRAM, camera, port)) < 0)
        return 1;

    static const uint8_t green[3] = { 0, 255, 0 }, left[3] = { 255, 160, 0 }, right[3] = { 0, 200, 255 };
    static const uint8_t across[3] = { 255, 255, 255 }, spot[3] = { 255, 0, 80 };
    uint64_t started = now_us();
    int done = 0;
    for (; !frames || done < frames; done++) {
        unsigned number = (unsigned)done + 1;
        const int grey = camera_read(PROGRAM, sock, file, &number);
        if (grey < 0)
            break;
        if (file)
            frames = 1;
        to_rgb(grey);
        static struct person found[POSE_PEOPLE];
        const int people = pose_find(&pose, PROGRAM, found, POSE_PEOPLE, threshold);
        if (people < 0)
            break;
        model_sum += pose.model_us, npu_sum += pose.npu_us;
        /* A picture is 300 KiB of text for the terminal: with a fast model
         * not every one is drawn, or the terminal falls behind and shows
         * nothing. People are looked for in all of them. */
        if (!text && shown && show_rate > 0 && now_us() - last_shown < 1000000u / (unsigned)show_rate)
            continue;
        last_shown = now_us();

        static char lines[LINES][160];
        memset(lines, 0, sizeof(lines));
        if (!text)
            to_small();
        int hatted = 0;
        for (int i = 0; i < people; i++) {
            const struct person *p = &found[i];
            int seen = 0, px[POSE_POINTS], py[POSE_POINTS], ok[POSE_POINTS];
            for (int k = 0; k < POSE_POINTS; k++) {
                px[k] = (int)(p->x[k] * OUT_W);
                py[k] = (int)(p->y[k] * OUT_H);
                ok[k] = p->sure[k] * 100 >= (float)sure;
                seen += ok[k];
            }
            if (!text && lines_on) {
                draw_box(p->box, green);
                for (unsigned b = 0; b < sizeof(bones) / sizeof(bones[0]); b++)
                    if (ok[bones[b][0]] && ok[bones[b][1]])
                        draw_line(px[bones[b][0]], py[bones[b][0]], px[bones[b][1]], py[bones[b][1]],
                                  b < 7 ? left : b < 14 ? right : across);
                for (int k = 0; k < POSE_POINTS; k++)
                    if (ok[k])
                        draw_spot(px[k], py[k], spot);
                draw_label(p->box, "person", (int)(p->score * 100 + 0.5f), green);
            }
            const int hat = hats && (text ? p->sure[LEFT_EYE] * 100 >= (float)sure && p->sure[RIGHT_EYE] * 100 >= (float)sure
                                          : draw_hat(p, (float)sure / 100));
            hatted += hat;
            if (i < LINES - 1)
                snprintf(lines[1 + i], sizeof(lines[0]),
                         "  \033[32mperson\033[0m %3d %%   left %3d %%, top %3d %%, %3d %% wide, %3d %% high; %d of %d points%s",
                         (int)(p->score * 100 + 0.5f), (int)(p->box[1] * 100), (int)(p->box[0] * 100),
                         (int)((p->box[3] - p->box[1]) * 100), (int)((p->box[2] - p->box[0]) * 100), seen, POSE_POINTS,
                         hat ? "; \033[31mhat\033[0m at eyes " : "");
            if (hat && i < LINES - 1) {
                const size_t n = strlen(lines[1 + i]);
                snprintf(lines[1 + i] + n, sizeof(lines[0]) - n, "%d %%, %d %%", (int)((p->x[LEFT_EYE] + p->x[RIGHT_EYE]) * 50),
                         (int)((p->y[LEFT_EYE] + p->y[RIGHT_EYE]) * 50));
            }
        }
        if (hats)
            snprintf(lines[0], sizeof(lines[0]), "picture %u: %d %s, %d hat%s; model %lu.%lu ms%s", number, people,
                     people == 1 ? "person" : "people", hatted, hatted == 1 ? "" : "s", pose.model_us / 1000,
                     pose.model_us % 1000 / 100, hatted ? "   \033[31mGod Jul!\033[0m" : "");
        else
            snprintf(lines[0], sizeof(lines[0]), "picture %u: %d %s; model %lu ms", number, people,
                     people == 1 ? "person" : "people", pose.model_us / 1000);
        show(lines, 1 + (people < LINES - 1 ? people : LINES - 1), text, !shown, cols, rows);
        shown++;
    }
    if (sock >= 0)
        close(sock);
    const uint64_t took = now_us() - started;
    if (done) {
        printf(PROGRAM ": %d picture%s in %lu ms, %lu ms each; of that the model %lu us each", done, done == 1 ? "" : "s",
               (unsigned long)(took / 1000), (unsigned long)(took / 1000 / (unsigned)done), model_sum / (unsigned)done);
        if (!text && shown != done)
            printf("; %d shown", shown);
        if (npu_sum)
            printf(" (the run on the NPU, by the runtime's own count: %lu us)", npu_sum / (unsigned)done);
        printf("\n");
    }
    pose_close(&pose);
    return 0;
}

#ifdef NN_HOST
int main(int argc, char **argv)
{
    return skeleton(argc, argv);
}
#else
#include <nsk.h>
#include "neutrino.h"

#ifdef POSE_RKNN
static int main_argc;
static char **main_argv;
static int skeleton_call(void *arg)
{
    (void)arg;
    return skeleton(main_argc, main_argv);
}
#endif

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
        argv[argc++] = PROGRAM;
#ifdef POSE_RKNN
    /* Load Rockchip's runtime, then go on in a thread with a stack deep
     * enough for it. */
    if (rknn_nsk_load(0) != 0) {
        printf(PROGRAM ": %s\n", rknn_nsk_error());
        return 1;
    }
    main_argc = argc, main_argv = argv;
    return rknn_nsk_call(skeleton_call, 0);
#else
    return skeleton(argc, argv);
#endif
}
#endif
