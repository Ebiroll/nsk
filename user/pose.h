/*
 * pose.h: people and the points of their skeletons in the camera's picture
 * (campic.h), for skeleton and santa. Two kinds of model are understood:
 *
 * PoseNet (the default, /sd/posenet.tflite): TensorFlow's
 * posenet_mobilenet_v1_100_257x257_multi_kpt_stripped.tflite, Apache 2.0,
 *   https://storage.googleapis.com/download.tensorflow.org/models/tflite/posenet_mobilenet_v1_100_257x257_multi_kpt_stripped.tflite
 * A MobileNet V1 that takes a float32 RGB picture with values -1..1 and
 * gives, for a grid of 9 x 9 places 32 pixels apart: how likely each of the
 * 17 points is near that place (before the logistic function), where
 * exactly (an offset in pixels), and for each of the 16 bones where its
 * other end is (a displacement, in both directions). Several people are
 * told apart as PoseNet's own decoder does: start at the surest points,
 * follow the bones from there, and do not start again where a person
 * already has that point.
 *
 * An Ultralytics pose model with its selection step inside (yolo..-pose):
 * a float32 RGB picture with values 0..1 in, and up to 300 candidates out,
 * each a box, a score, a class and x, y, score for every point.
 *
 * Both name COCO's 17 points: nose, eyes, ears, shoulders, elbows, wrists,
 * hips, knees, ankles, the person's left before the right.
 *
 * The model is computed by user/nn on the CPU. With POSE_RKNN defined
 * (santa_rknn) it is computed on the NPU instead, by Rockchip's RKNN
 * runtime: the same PoseNet as a .rknn file (/sd/rknn/posenet.rknn, see
 * docs/RKNN.md), the same decoder. The part between "---- RKNN ----" lines
 * is all there is to it: the model's picture goes in as float32, the four
 * outputs come back as float32.
 */
#pragma once
#include "campic.h"
#ifdef POSE_RKNN
#include "rknn_api.h"
#include "solib/rknn_nsk.h"
#else
#include "nn/nn.h"
#endif

#define POSE_POINTS 17
#define POSE_PEOPLE 8

enum { NOSE, LEFT_EYE, RIGHT_EYE, LEFT_EAR, RIGHT_EAR, LEFT_SHOULDER, RIGHT_SHOULDER };

struct person {
    float score;                        /* 0..1 */
    float box[4];                       /* top, left, bottom, right, as fractions of the camera's picture */
    float x[POSE_POINTS], y[POSE_POINTS], sure[POSE_POINTS];    /* the same fractions; how sure, 0..1 */
};

struct pose {
#ifndef POSE_RKNN
    nn_model *m;
#endif
    void *file;
    int posenet;                        /* or: an Ultralytics model */
    int w, h;                           /* the model's picture */
    int gw, gh, stride;                 /* PoseNet's grid */
    int heat, offset, forward, backward;        /* PoseNet's outputs */
    int candidates, width;              /* Ultralytics: the output's shape */
    unsigned long model_us;             /* the last picture: time in the model */
    unsigned long npu_us;               /* RKNN: of that, the run by the runtime's own count */
#ifdef POSE_RKNN
    rknn_context ctx;
    float *in;                          /* the model's picture */
    rknn_output outs[4];
    const float *out[4];                /* the outputs as the decoder reads them: rows, columns, channels */
    float *turned[4];                   /* an output the runtime gives channels first is turned into this */
    int out_chw[4], out_c[4];
#endif
};

/* The model's input and outputs, whoever computes it. */
#ifdef POSE_RKNN
#define POSE_IN(p)      ((p)->in)
#define POSE_OUT(p, i)  ((p)->out[i])
#else
#define POSE_IN(p)      ((float *)nn_input_data((p)->m, 0))
#define POSE_OUT(p, i)  ((const float *)nn_output_data((p)->m, i))
#endif

/* The camera's picture into the model's: as wide as it, the rows it does
 * not fill grey. Values lo..hi. Returns the first row of the picture;
 * *rows: how many. */
static int pose_picture(float *out, int w, int h, float lo, float hi, int *rows)
{
    const int ph = w * CAM_H / CAM_W < h ? w * CAM_H / CAM_W : h, top = (h - ph) / 2;
    const float grey = lo + (hi - lo) * 114.0f / 255;
    for (int i = 0; i < w * h * 3; i++)
        out[i] = grey;
    for (int y = 0; y < ph; y++) {
        const int y0 = y * CAM_H / ph, y1 = (y + 1) * CAM_H / ph;
        for (int x = 0; x < w; x++) {
            const int x0 = x * CAM_W / w, x1 = (x + 1) * CAM_W / w;
            unsigned sum[3] = { 0, 0, 0 }, n = 0;
            for (int sy = y0; sy < y1; sy++)            /* the mean of the camera's pixels it covers */
                for (int sx = x0; sx < x1; sx++, n++)
                    for (int c = 0; c < 3; c++)
                        sum[c] += rgb[3 * (sy * CAM_W + sx) + c];
            for (int c = 0; c < 3; c++)
                out[3 * ((top + y) * w + x) + c] = lo + (hi - lo) * (float)sum[c] / (float)(n ? n : 1) / 255;
        }
    }
    *rows = ph;
    return top;
}

/* 1 / (1 + e^-x), near enough for a score: e^y as (1 + y / 4096)^4096 */
static float pose_logistic(float x)
{
    float e = 1 - (x > 16 ? 16 : x < -16 ? -16 : x) / 4096;
    for (int i = 0; i < 12; i++)
        e *= e;
    return 1 / (1 + e);
}

#ifdef POSE_RKNN
/* ---- RKNN ---- */

static void pose_close(struct pose *p);
static int pose_verbose;                /* say what the model's input and outputs are (--verbose) */

/* Open the model: a PoseNet as a .rknn file. cores: 1 to 3 NPU cores.
 * Returns 0, or -1 after saying why not. */
static int pose_open(struct pose *p, const char *who, const char *path, int cores)
{
    size_t size;
    memset(p, 0, sizeof(*p));
    p->file = read_file(path, &size);
    if (!p->file) {
        printf("%s: cannot read the model %s\n", who, path);
        return -1;
    }
    const uint64_t t = now_us();
    int r = rknn_init(&p->ctx, p->file, (uint32_t)size, 0, 0);
    if (r != RKNN_SUCC) {
        printf("%s: rknn_init() = %d for %s. Is devrknpu running (\"slay devrocket\", \"runio devrknpu\"),\n"
               "          and was this started with runio?\n", who, r, path);
        p->ctx = 0;
        return -1;
    }
    rknn_set_core_mask(p->ctx, cores >= 3 ? RKNN_NPU_CORE_0_1_2 : cores == 2 ? RKNN_NPU_CORE_0_1 : RKNN_NPU_CORE_0);

    rknn_input_output_num io = { 0, 0 };
    rknn_tensor_attr in;
    rknn_sdk_version version;
    memset(&in, 0, sizeof(in));
    memset(&version, 0, sizeof(version));
    rknn_query(p->ctx, RKNN_QUERY_IN_OUT_NUM, &io, sizeof(io));
    rknn_query(p->ctx, RKNN_QUERY_INPUT_ATTR, &in, sizeof(in));
    rknn_query(p->ctx, RKNN_QUERY_SDK_VERSION, &version, sizeof(version));
    int ok = io.n_input == 1 && io.n_output == 4 && in.n_dims == 4 && in.fmt == RKNN_TENSOR_NHWC && in.dims[3] == 3;
    if (!ok || pose_verbose)
        printf("%s: %u input%s, %u outputs; input \"%s\": %u dimensions, %u x %u x %u x %u, %s\n", who, io.n_input,
               io.n_input == 1 ? "" : "s", io.n_output, in.name, in.n_dims, in.dims[0], in.dims[1], in.dims[2], in.dims[3],
               get_format_string(in.fmt));
    p->h = ok ? (int)in.dims[1] : 0, p->w = ok ? (int)in.dims[2] : 0;
    p->posenet = 1;
    p->heat = p->offset = p->forward = p->backward = -1;
    for (int i = 0; i < 4 && ok; i++) {
        rknn_tensor_attr o;
        memset(&o, 0, sizeof(o));
        o.index = (uint32_t)i;
        if (rknn_query(p->ctx, RKNN_QUERY_OUTPUT_ATTR, &o, sizeof(o)) != RKNN_SUCC || o.n_dims != 4) {
            ok = 0;
            break;
        }
        if (pose_verbose)
            printf("%s: output %d \"%s\": %u x %u x %u x %u, %s\n", who, i, o.name, o.dims[0], o.dims[1], o.dims[2],
                   o.dims[3], get_format_string(o.fmt));
        /* Channels last, as the decoder wants them, or first: told by the
         * dimensions (17, 34 or 32 channels on a grid of at most 64 x 64
         * that is not one of those), not by o.fmt, which says NCHW for
         * outputs that come channels last. */
        p->out_chw[i] = (o.dims[1] == 17 || o.dims[1] == 34 || o.dims[1] == 32) &&
                        !(o.dims[3] == 17 || o.dims[3] == 34 || o.dims[3] == 32);
        const int c = (int)(p->out_chw[i] ? o.dims[1] : o.dims[3]);
        const int gh = (int)(p->out_chw[i] ? o.dims[2] : o.dims[1]), gw = (int)(p->out_chw[i] ? o.dims[3] : o.dims[2]);
        p->out_c[i] = c;
        if (c == POSE_POINTS)
            p->heat = i, p->gh = gh, p->gw = gw;
        else if (c == 2 * POSE_POINTS)
            p->offset = i;
        else if (c == 32 && (strstr(o.name, "bwd") || (p->forward >= 0 && !strstr(o.name, "fwd"))))
            p->backward = i;
        else if (c == 32)
            p->forward = i;
    }
    ok = ok && p->heat >= 0 && p->offset >= 0 && p->forward >= 0 && p->backward >= 0 && p->gw > 1 && p->gh > 1 &&
         p->gw <= 64 && p->gh <= 64;
    if (ok) {
        p->stride = (p->w - 1) / (p->gw - 1);
        p->in = malloc((size_t)p->w * (size_t)p->h * 3 * sizeof(float));
        for (int i = 0; i < 4; i++)
            if (p->out_chw[i] && !(p->turned[i] = malloc((size_t)p->gw * (size_t)p->gh * (size_t)p->out_c[i] * sizeof(float))))
                ok = 0;
        ok = ok && p->in;
    }
    if (!ok) {
        printf("%s: %s is not a PoseNet this program knows (one picture in; four outputs: 17 heat maps,\n"
               "          offsets, two of displacements)\n", who, path);
        pose_close(p);
        return -1;
    }
    printf("%s: %s (PoseNet on the NPU, %d core%s), %d x %d; RKNN runtime %s, driver %s; read in %lu ms\n", who, path,
           cores >= 3 ? 3 : cores == 2 ? 2 : 1, cores >= 2 ? "s" : "", p->w, p->h, version.api_version, version.drv_version,
           (unsigned long)((now_us() - t) / 1000));
    return 0;
}

static void pose_close(struct pose *p)
{
    if (p->ctx)
        rknn_destroy(p->ctx);
    for (int i = 0; i < 4; i++)
        free(p->turned[i]);
    free(p->in);
    free(p->file);
    memset(p, 0, sizeof(*p));
}

/* One inference: POSE_IN() in, POSE_OUT() out. 0, or -1 after saying what
 * went wrong. */
static int pose_run(struct pose *p, const char *who)
{
    rknn_input in;
    int r;
    if (p->outs[0].buf)                         /* the outputs of the picture before */
        rknn_outputs_release(p->ctx, 4, p->outs);
    memset(&in, 0, sizeof(in));
    in.index = 0;
    in.type = RKNN_TENSOR_FLOAT32;              /* the runtime turns it into what the NPU computes with */
    in.fmt = RKNN_TENSOR_NHWC;
    in.buf = p->in;
    in.size = (uint32_t)((size_t)p->w * (size_t)p->h * 3 * sizeof(float));
    memset(p->outs, 0, sizeof(p->outs));
    for (uint32_t i = 0; i < 4; i++) {
        p->outs[i].index = i;
        p->outs[i].want_float = 1;
    }
    if ((r = rknn_inputs_set(p->ctx, 1, &in)) != RKNN_SUCC || (r = rknn_run(p->ctx, 0)) != RKNN_SUCC ||
        (r = rknn_outputs_get(p->ctx, 4, p->outs, 0)) != RKNN_SUCC) {
        printf("%s: the model did not run: RKNN error %d\n", who, r);
        memset(p->outs, 0, sizeof(p->outs));
        return -1;
    }
    rknn_perf_run perf = { 0 };
    if (rknn_query(p->ctx, RKNN_QUERY_PERF_RUN, &perf, sizeof(perf)) == RKNN_SUCC)
        p->npu_us = (unsigned long)perf.run_duration;
    for (int i = 0; i < 4; i++) {
        const float *v = p->outs[i].buf;
        p->out[i] = v;
        if (!p->out_chw[i])
            continue;
        const int cells = p->gw * p->gh, c = p->out_c[i];
        for (int k = 0; k < c; k++)
            for (int at = 0; at < cells; at++)
                p->turned[i][at * c + k] = v[k * cells + at];
        p->out[i] = p->turned[i];
    }
    return 0;
}
/* ---- RKNN ---- */
#else
/* Open the model. Returns 0, or -1 after saying why not. */
static int pose_open(struct pose *p, const char *who, const char *path, int threads)
{
    size_t size;
    char error[160];
    memset(p, 0, sizeof(*p));
    p->file = read_file(path, &size);
    if (!p->file) {
        printf("%s: cannot read the model %s\n", who, path);
        return -1;
    }
    const uint64_t t = now_us();
    p->m = nn_load_lean(p->file, size, error, sizeof(error));
    if (!p->m) {
        printf("%s: %s: %s\n", who, path, error);
        return -1;
    }
    const struct nn_tensor_info *in = nn_input(p->m, 0), *out = nn_output(p->m, 0);
    int ok = nn_input_count(p->m) == 1 && in->type == NN_FLOAT32 && in->ndims == 4 && in->dims[3] == 3;
    p->w = ok ? in->dims[2] : 0, p->h = ok ? in->dims[1] : 0;
    if (ok && nn_output_count(p->m) == 4) {
        p->posenet = 1;
        p->heat = p->offset = p->forward = p->backward = -1;
        for (int i = 0; i < 4; i++) {
            const struct nn_tensor_info *o = nn_output(p->m, i);
            if (o->type != NN_FLOAT32 || o->ndims != 4)
                ok = 0;
            else if (o->dims[3] == POSE_POINTS)
                p->heat = i, p->gh = o->dims[1], p->gw = o->dims[2];
            else if (o->dims[3] == 2 * POSE_POINTS)
                p->offset = i;
            else if (o->dims[3] == 32 && p->forward < 0)
                p->forward = i;
            else if (o->dims[3] == 32)
                p->backward = i;
        }
        ok = ok && p->heat >= 0 && p->offset >= 0 && p->forward >= 0 && p->backward >= 0 && p->gw > 1 && p->gh > 1 &&
             p->gw <= 64 && p->gh <= 64;
        if (ok)
            p->stride = (p->w - 1) / (p->gw - 1);
    } else if (ok && nn_output_count(p->m) == 1) {
        ok = out->type == NN_FLOAT32 && out->ndims == 3 && out->dims[2] == 6 + 3 * POSE_POINTS;
        p->candidates = ok ? out->dims[1] : 0, p->width = ok ? out->dims[2] : 0;
    } else {
        ok = 0;
    }
    if (!ok) {
        printf("%s: %s is not a pose model this program knows: PoseNet (four outputs: 17 heat maps, offsets,\n"
               "          two of displacements) or an Ultralytics pose model with 17 points and its selection step inside\n",
               who, path);
        return -1;
    }
    threads = nn_set_threads(threads);
    printf("%s: %s (%s), %d x %d, %d operations; read in %lu ms; %d thread%s\n", who, path,
           p->posenet ? "PoseNet" : "Ultralytics pose", p->w, p->h, nn_operation_count(p->m),
           (unsigned long)((now_us() - t) / 1000), threads, threads == 1 ? "" : "s");
    return 0;
}

static void pose_close(struct pose *p)
{
    if (p->m)
        nn_free(p->m);
    free(p->file);
}

/* One inference: POSE_IN() in, POSE_OUT() out. 0, or -1 after saying what
 * went wrong. */
static int pose_run(struct pose *p, const char *who)
{
    if (nn_invoke(p->m)) {
        printf("%s: %s\n", who, nn_error(p->m));
        return -1;
    }
    return 0;
}
#endif

/* ---- PoseNet's decoder ---- */

static const uint8_t pose_chain[16][2] = {      /* the bones, as the displacement outputs number them */
    { 0, 1 }, { 1, 3 }, { 0, 2 }, { 2, 4 }, { 0, 5 }, { 5, 7 }, { 7, 9 }, { 5, 11 }, { 11, 13 }, { 13, 15 },
    { 0, 6 }, { 6, 8 }, { 8, 10 }, { 6, 12 }, { 12, 14 }, { 14, 16 },
};

struct pose_point { float x, y, score; int known; };   /* in the model's pixels */

static int pose_cell(float v, int stride, int n)
{
    const int c = (int)(v / (float)stride + 0.5f);
    return c < 0 ? 0 : c >= n ? n - 1 : c;
}

/* From one end of a bone to the other: the displacement says about where,
 * the offset of the place there says exactly. */
static void pose_follow(const struct pose *p, const float *heat, const float *offset, const float *disp, int edge,
                        const struct pose_point *from, int to, struct pose_point *out)
{
    const int cy = pose_cell(from->y, p->stride, p->gh), cx = pose_cell(from->x, p->stride, p->gw);
    const float *d = disp + (size_t)(cy * p->gw + cx) * 32;
    const float y = from->y + d[edge], x = from->x + d[16 + edge];
    const int ty = pose_cell(y, p->stride, p->gh), tx = pose_cell(x, p->stride, p->gw);
    const float *o = offset + (size_t)(ty * p->gw + tx) * 2 * POSE_POINTS;
    out->y = (float)(ty * p->stride) + o[to];
    out->x = (float)(tx * p->stride) + o[POSE_POINTS + to];
    out->score = pose_logistic(heat[(size_t)(ty * p->gw + tx) * POSE_POINTS + to]);
    out->known = 1;
}

static int pose_decode(const struct pose *p, struct pose_point found[POSE_PEOPLE][POSE_POINTS], float *scores, int max,
                       float least)
{
    const float *heat = POSE_OUT(p, p->heat), *offset = POSE_OUT(p, p->offset);
    const float *forward = POSE_OUT(p, p->forward), *backward = POSE_OUT(p, p->backward);
    static struct { float score; short y, x, k; } start[64 * 64];
    int nstart = 0, people = 0;
    /* where to start: places where a point is likelier than at the places around */
    for (int y = 0; y < p->gh; y++)
        for (int x = 0; x < p->gw; x++)
            for (int k = 0; k < POSE_POINTS; k++) {
                const float v = heat[(size_t)(y * p->gw + x) * POSE_POINTS + k];
                int best = v > 0;                       /* the logistic of 0 is a half */
                for (int dy = -1; dy <= 1 && best; dy++)
                    for (int dx = -1; dx <= 1 && best; dx++)
                        if (y + dy >= 0 && y + dy < p->gh && x + dx >= 0 && x + dx < p->gw &&
                            heat[(size_t)((y + dy) * p->gw + x + dx) * POSE_POINTS + k] > v)
                            best = 0;
                if (best && nstart < (int)(sizeof(start) / sizeof(start[0]))) {
                    start[nstart].score = v, start[nstart].y = (short)y, start[nstart].x = (short)x;
                    start[nstart++].k = (short)k;
                }
            }
    const float near2 = 20.0f * 20.0f;                  /* pixels, squared: the same point of the same person */
    while (people < max) {
        int best = -1;
        for (int i = 0; i < nstart; i++)
            if (start[i].score > -1e30f && (best < 0 || start[i].score > start[best].score))
                best = i;
        if (best < 0)
            break;
        const int k = start[best].k, cell = start[best].y * p->gw + start[best].x;
        struct pose_point *q = found[people];
        struct pose_point root;
        root.y = (float)(start[best].y * p->stride) + offset[(size_t)cell * 2 * POSE_POINTS + k];
        root.x = (float)(start[best].x * p->stride) + offset[(size_t)cell * 2 * POSE_POINTS + POSE_POINTS + k];
        root.score = pose_logistic(start[best].score);
        root.known = 1;
        start[best].score = -1e30f;
        int taken = 0;
        for (int i = 0; i < people && !taken; i++) {
            const float dx = found[i][k].x - root.x, dy = found[i][k].y - root.y;
            taken = dx * dx + dy * dy <= near2;
        }
        if (taken)
            continue;
        memset(q, 0, sizeof(found[0]));
        q[k] = root;
        for (int e = 15; e >= 0; e--)                   /* towards the nose */
            if (q[pose_chain[e][1]].known && !q[pose_chain[e][0]].known)
                pose_follow(p, heat, offset, backward, e, &q[pose_chain[e][1]], pose_chain[e][0], &q[pose_chain[e][0]]);
        for (int e = 0; e < 16; e++)                    /* and out again */
            if (q[pose_chain[e][0]].known && !q[pose_chain[e][1]].known)
                pose_follow(p, heat, offset, forward, e, &q[pose_chain[e][0]], pose_chain[e][1], &q[pose_chain[e][1]]);
        float sum = 0;                                  /* the points nobody else has */
        for (int j = 0; j < POSE_POINTS; j++) {
            int shared = 0;
            for (int i = 0; i < people && !shared; i++) {
                const float dx = found[i][j].x - q[j].x, dy = found[i][j].y - q[j].y;
                shared = dx * dx + dy * dy <= near2;
            }
            if (!shared)
                sum += q[j].score;
        }
        if (sum / POSE_POINTS >= least)
            scores[people++] = sum / POSE_POINTS;
    }
    return people;
}

/* Find the people in the camera's picture (rgb[] of campic.h): up to max,
 * the surest first. threshold: percent. Returns how many, or -1 after
 * saying what went wrong. */
static int pose_find(struct pose *p, const char *who, struct person *out, int max, int threshold)
{
    int used, people = 0;
    const int top = pose_picture(POSE_IN(p), p->w, p->h, p->posenet ? -1 : 0, 1, &used);
    const uint64_t t = now_us();
    if (pose_run(p, who))
        return -1;
    p->model_us = (unsigned long)(now_us() - t);
    max = max > POSE_PEOPLE ? POSE_PEOPLE : max;
    if (p->posenet) {
        static struct pose_point found[POSE_PEOPLE][POSE_POINTS];
        float scores[POSE_PEOPLE];
        people = pose_decode(p, found, scores, max, (float)threshold / 100);
        for (int i = 0; i < people; i++) {
            struct person *o = &out[i];
            o->score = scores[i];
            for (int k = 0; k < POSE_POINTS; k++) {
                o->x[k] = found[i][k].x / (float)(p->w - 1);
                o->y[k] = (found[i][k].y - (float)top) / (float)used;
                o->sure[k] = found[i][k].score;
            }
        }
    } else {
        const float *found = POSE_OUT(p, 0);
        const float fy = (float)p->h / (float)used, oy = (float)top / (float)used;
        for (int i = 0; i < p->candidates && people < max; i++) {
            const float *c = found + (size_t)i * (size_t)p->width;
            if (c[4] * 100 < (float)threshold)
                continue;
            struct person *o = &out[people++];
            o->score = c[4];
            for (int k = 0; k < POSE_POINTS; k++) {
                o->x[k] = c[6 + 3 * k];
                o->y[k] = c[6 + 3 * k + 1] * fy - oy;
                o->sure[k] = c[6 + 3 * k + 2];
            }
            o->box[0] = c[1] * fy - oy, o->box[1] = c[0], o->box[2] = c[3] * fy - oy, o->box[3] = c[2];
        }
    }
    for (int i = 0; i < people && p->posenet; i++) {            /* the box: around the points it is fairly sure of */
        struct person *o = &out[i];
        float b[4] = { 1, 1, 0, 0 };
        for (int k = 0; k < POSE_POINTS; k++)
            if (o->sure[k] >= 0.3f) {
                if (o->y[k] < b[0]) b[0] = o->y[k];
                if (o->x[k] < b[1]) b[1] = o->x[k];
                if (o->y[k] > b[2]) b[2] = o->y[k];
                if (o->x[k] > b[3]) b[3] = o->x[k];
            }
        for (int k = 0; k < 4; k++)
            o->box[k] = b[k] < 0 ? 0 : b[k] > 1 ? 1 : b[k];
    }
    return people;
}
