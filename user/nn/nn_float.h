/* nn_float.h -- the kernels for float models, a part of nn.c.
 *
 * A float model computes in float32; its weights are float32 too, or (a
 * "dynamic range" model) int8 with a scale for each output channel, which
 * are made float when the model is loaded. TensorFlow Lite's own kernels
 * for such weights quantise each convolution's input to 8 bits first; that
 * is not done here, so the results differ a little from its and are nearer
 * to the float model's.
 *
 * Besides the arithmetic there is what an exported detector with its
 * selection step carries: slicing, transposing, gathering, the best k of a
 * row, and index arithmetic in int64.
 */

/* The dimensions as four numbers, ones in front. */
static void dims4(const struct tensor *t, int d[4])
{
    const int n = t->info.ndims;
    for (int i = 0; i < 4; i++)
        d[i] = i < 4 - n ? 1 : t->info.dims[i - (4 - n)];
}

static size_t count_of(const struct tensor *t)
{
    const size_t es = element_size_of(t);
    return es ? t->info.bytes / es : 0;
}

static int constant(nn_model *m, int tensor)
{
    return tensor >= 0 && T(m, tensor)->data && !T(m, tensor)->owned;
}

/* Element i of a constant list of int32 or int64. */
static int64_t list_item(const struct tensor *t, size_t i)
{
    if (t->info.type == NN_INT64) {
        int64_t v;
        memcpy(&v, (const uint8_t *)t->data + 8 * i, 8);
        return v;
    }
    int32_t v;
    memcpy(&v, (const uint8_t *)t->data + 4 * i, 4);
    return v;
}

static int is_list(const struct tensor *t)
{
    return t->info.type == NN_INT32 || t->info.type == NN_INT64;
}

static float exp_f(float x)
{
    if (x < -87.0f)
        return 0;
    if (x > 88.0f)
        x = 88.0f;
    const float k = (float)(int)(x * 1.44269504f + (x < 0 ? -0.5f : 0.5f));
    const double r = (double)x - (double)k * 0.6931471805599453;
    const double p = 1 + r * (1 + r * (0.5 + r * (1.0 / 6 + r * (1.0 / 24 + r * (1.0 / 120 + r * (1.0 / 720 +
                     r * (1.0 / 5040)))))));
    uint64_t bits = (uint64_t)((int)k + 1023) << 52;    /* 2^k */
    double scale;
    memcpy(&scale, &bits, 8);
    return (float)(p * scale);
}

static void float_range(int activation, float *lo, float *hi)
{
    *lo = activation == ACT_RELU || activation == ACT_RELU6 ? 0 : activation == ACT_RELU_N1_TO_1 ? -1 : -3.4e38f;
    *hi = activation == ACT_RELU6 ? 6 : activation == ACT_RELU_N1_TO_1 ? 1 : 3.4e38f;
}

static void clamp_floats(float *v, size_t n, int activation)
{
    if (activation == ACT_NONE)
        return;
    float lo, hi;
    float_range(activation, &lo, &hi);
    for (size_t i = 0; i < n; i++)
        v[i] = v[i] < lo ? lo : v[i] > hi ? hi : v[i];
}

/* ---- threads ----
 *
 * nn_set_threads(n) starts n - 1 threads that wait for work; the large
 * loops below (convolution, logistic) then run as n parts, one in the
 * calling thread. The threads belong to the program, not to a model, and
 * stay until it ends. Only one thread may call nn_invoke() at a time. */
#define NN_MAX_THREADS 8
static struct {
    int     n;                      /* parts; 0 or 1: none */
    int     started;
    sem_t   go[NN_MAX_THREADS], done;
    void  (*fn)(void *arg, int part, int parts);
    void   *arg;
} workers;

static void *worker(void *v)
{
    const int i = (int)(intptr_t)v;
    for (;;) {
        sem_wait(&workers.go[i]);
        workers.fn(workers.arg, i, workers.n);
        sem_post(&workers.done);
    }
    return 0;
}

int nn_set_threads(int n)
{
    n = n < 1 ? 1 : n > NN_MAX_THREADS ? NN_MAX_THREADS : n;
    if (!workers.started) {
        sem_init(&workers.done, 0, 0);
        workers.started = 1;
    }
    while (workers.started < n) {
        pthread_t thread;
        sem_init(&workers.go[workers.started], 0, 0);
        if (pthread_create(&thread, 0, worker, (void *)(intptr_t)workers.started))
            break;
        workers.started++;
    }
    workers.n = n < workers.started ? n : workers.started;
    return workers.n;
}

static void in_parts(void (*fn)(void *arg, int part, int parts), void *arg, int worth_it)
{
    if (workers.n < 2 || !worth_it) {
        fn(arg, 0, 1);
        return;
    }
    workers.fn = fn;
    workers.arg = arg;
    for (int i = 1; i < workers.n; i++)
        sem_post(&workers.go[i]);
    fn(arg, 0, workers.n);
    for (int i = 1; i < workers.n; i++)
        sem_wait(&workers.done);
}

struct part_of { nn_model *m; struct op *o; };

/* ---- convolution ----
 *
 * The weights are kept as [filter row][filter column][input channel][output
 * channel], so the innermost loop runs along the output channels of one
 * picture element, over memory in a row: the compiler makes it SIMD.
 * A grouped convolution (p[0] groups: each reads its own share of the input
 * channels) has such a block of weights for each group. */
#if defined(__GNUC__) && !defined(__clang__)
#define NN_FAST __attribute__((optimize("O3")))
#else
#define NN_FAST
#endif

NN_FAST static void conv_part(void *arg, int part, int parts)
{
    nn_model *m = ((struct part_of *)arg)->m;
    struct op *o = ((struct part_of *)arg)->o;
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);
    const int ih = in->info.dims[1], iw = in->info.dims[2], ic = in->info.dims[3];
    const int oh = out->info.dims[1], ow = out->info.dims[2], oc = out->info.dims[3];
    const int groups = o->p[0], icg = ic / groups, ocg = oc / groups;
    const float *restrict x = in->data, *restrict w = o->fw, *bias = o->in[2] >= 0 ? T(m, o->in[2])->data : 0;
    const int first = oh * part / parts, end = oh * (part + 1) / parts;         /* this part's rows */
    for (int b = 0; b < in->info.dims[0]; b++, x += (size_t)ih * iw * ic)
        for (int oy = first; oy < end; oy++) {
            float *restrict y = (float *)out->data + (((size_t)b * oh + oy) * ow) * oc;
            for (int ox = 0; ox < ow; ox++, y += oc) {
                if (bias)
                    memcpy(y, bias, sizeof(float) * (size_t)oc);
                else
                    memset(y, 0, sizeof(float) * (size_t)oc);
                for (int ky = 0; ky < o->filter_h; ky++) {
                    const int iy = oy * o->stride_h - o->pad_h + ky * o->dilation_h;
                    if (iy < 0 || iy >= ih)
                        continue;
                    for (int kx = 0; kx < o->filter_w; kx++) {
                        const int ix = ox * o->stride_w - o->pad_w + kx * o->dilation_w;
                        if (ix < 0 || ix >= iw)
                            continue;
                        const float *restrict px = x + ((size_t)iy * iw + ix) * ic;
                        for (int g = 0; g < groups; g++) {
                            const float *restrict pw = w + ((size_t)g * o->filter_h * o->filter_w +
                                                           (size_t)(ky * o->filter_w + kx)) * icg * ocg;
                            float *restrict yg = y + g * ocg;
                            for (int c = 0; c < icg; c++, pw += ocg) {
                                const float v = px[g * icg + c];
                                for (int k = 0; k < ocg; k++)
                                    yg[k] += v * pw[k];
                            }
                        }
                    }
                }
            }
            clamp_floats(y - (size_t)ow * oc, (size_t)ow * oc, o->activation);
        }
}

static const char *conv_f(nn_model *m, struct op *o)
{
    struct part_of work = { m, o };
    const struct tensor *out = T(m, o->out);
    in_parts(conv_part, &work, out->info.dims[1] >= 4 && count_of(T(m, o->in[1])) * (size_t)out->info.dims[1] *
                               (size_t)out->info.dims[2] / (size_t)o->p[0] >= 100000);
    return 0;
}

/* Depthwise: the weights as [filter row][filter column][output channel]. */
NN_FAST static const char *depthwise_f(nn_model *m, struct op *o)
{
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);
    const int ih = in->info.dims[1], iw = in->info.dims[2], ic = in->info.dims[3];
    const int oh = out->info.dims[1], ow = out->info.dims[2], oc = out->info.dims[3], mult = o->depth_multiplier;
    const float *restrict x = in->data, *restrict w = o->fw, *bias = o->in[2] >= 0 ? T(m, o->in[2])->data : 0;
    float *restrict y = out->data;
    for (int b = 0; b < in->info.dims[0]; b++, x += (size_t)ih * iw * ic)
        for (int oy = 0; oy < oh; oy++)
            for (int ox = 0; ox < ow; ox++, y += oc) {
                if (bias)
                    memcpy(y, bias, sizeof(float) * (size_t)oc);
                else
                    memset(y, 0, sizeof(float) * (size_t)oc);
                for (int ky = 0; ky < o->filter_h; ky++) {
                    const int iy = oy * o->stride_h - o->pad_h + ky * o->dilation_h;
                    if (iy < 0 || iy >= ih)
                        continue;
                    for (int kx = 0; kx < o->filter_w; kx++) {
                        const int ix = ox * o->stride_w - o->pad_w + kx * o->dilation_w;
                        if (ix < 0 || ix >= iw)
                            continue;
                        const float *restrict px = x + ((size_t)iy * iw + ix) * ic;
                        const float *restrict pw = w + (size_t)(ky * o->filter_w + kx) * oc;
                        if (mult == 1)
                            for (int k = 0; k < oc; k++)
                                y[k] += px[k] * pw[k];
                        else
                            for (int k = 0; k < oc; k++)
                                y[k] += px[k / mult] * pw[k];
                    }
                }
            }
    clamp_floats(out->data, count_of(out), o->activation);
    return 0;
}

static const char *prepare_conv_f(nn_model *m, struct op *o, uint32_t options, int depthwise)
{
    const struct tensor *in = T(m, o->in[0]), *f = o->in[1] >= 0 ? T(m, o->in[1]) : 0, *out = T(m, o->out);
    if (!f || in->info.ndims != 4 || f->info.ndims != 4 || out->info.ndims != 4)
        return "its tensors are not four-dimensional";
    if (!constant(m, o->in[1]) || (o->in[2] >= 0 && !constant(m, o->in[2])))
        return "its filter or bias is not a constant";
    if (in->info.type != NN_FLOAT32 || out->info.type != NN_FLOAT32)
        return "float input with another kind of output";
    const int oc = out->info.dims[3], ic = in->info.dims[3], kh = f->info.dims[1], kw = f->info.dims[2];
    if (f->info.type != NN_FLOAT32 && !(f->info.type == NN_INT8 && f->info.zero_point == 0 &&
                                        (f->nscales == 1 || f->nscales == (unsigned)oc)))
        return "its weights are not float32, nor int8 with a scale for each output channel";
    if (o->in[2] >= 0 && (T(m, o->in[2])->info.type != NN_FLOAT32 || count_of(T(m, o->in[2])) != (size_t)oc))
        return "its bias is not a float32 for each output channel";

    const int padding = (int)field_u8(m, options, 0, PAD_SAME);
    o->stride_w = (int)field_u32(m, options, 1, 1);
    o->stride_h = (int)field_u32(m, options, 2, 1);
    if (depthwise) {
        o->depth_multiplier = (int)field_u32(m, options, 3, 1);
        o->activation = (int)field_u8(m, options, 4, ACT_NONE);
        o->dilation_w = (int)field_u32(m, options, 5, 1);
        o->dilation_h = (int)field_u32(m, options, 6, 1);
        if (f->info.dims[0] != 1 || f->info.dims[3] != oc || o->depth_multiplier < 1 ||
            oc != ic * o->depth_multiplier)
            return "a depthwise filter that does not fit its tensors";
    } else {
        o->activation = (int)field_u8(m, options, 3, ACT_NONE);
        o->dilation_w = (int)field_u32(m, options, 4, 1);
        o->dilation_h = (int)field_u32(m, options, 5, 1);
        const int icg = f->info.dims[3];
        if (f->info.dims[0] != oc || icg < 1 || ic % icg || oc % (ic / icg))
            return "a filter that does not fit its tensors";
        o->p[0] = ic / icg;
    }
    if (o->stride_w < 1 || o->stride_h < 1 || o->dilation_w < 1 || o->dilation_h < 1 || o->activation > ACT_RELU6)
        return "strides, dilation or activation function not provided";
    o->filter_h = kh, o->filter_w = kw;
    const int ih = in->info.dims[1], iw = in->info.dims[2], oh = out->info.dims[1], ow = out->info.dims[2];
    const int eh = (kh - 1) * o->dilation_h + 1, ew = (kw - 1) * o->dilation_w + 1;
    const int want_h = padding == PAD_SAME ? (ih + o->stride_h - 1) / o->stride_h : (ih - eh) / o->stride_h + 1;
    const int want_w = padding == PAD_SAME ? (iw + o->stride_w - 1) / o->stride_w : (iw - ew) / o->stride_w + 1;
    if (oh != want_h || ow != want_w || in->info.dims[0] != out->info.dims[0] || ih < 1 ||
        (padding == PAD_VALID && (ih < eh || iw < ew)))
        return "an output of a size that does not follow from its input";
    same_padding(ih, oh, o->stride_h, kh, o->dilation_h, padding, &o->pad_h);
    same_padding(iw, ow, o->stride_w, kw, o->dilation_w, padding, &o->pad_w);

    /* the weights, as float and in the order of the loops above */
    const size_t n = count_of(f), per = (size_t)kh * kw * (depthwise ? 1 : f->info.dims[3]);
    const int ocg = depthwise ? oc : oc / o->p[0];
    o->fw = malloc(sizeof(float) * (n ? n : 1));
    if (!o->fw)
        return "out of memory";
    for (int k = 0; k < oc; k++) {
        float scale = 1;
        if (f->info.type == NN_INT8)
            memcpy(&scale, f->scales + 4 * (f->nscales > 1 ? (size_t)k : 0), 4);
        for (size_t i = 0; i < per; i++) {              /* i: row, column (, input channel) */
            const size_t from = depthwise ? i * (size_t)oc + (size_t)k : (size_t)k * per + i;
            float v;
            if (f->info.type == NN_INT8)
                v = scale * (float)((const int8_t *)f->data)[from];
            else
                memcpy(&v, (const uint8_t *)f->data + 4 * from, 4);
            o->fw[(size_t)(k / ocg) * per * (size_t)ocg + i * (size_t)ocg + (size_t)(k % ocg)] = v;
        }
    }
    o->run = depthwise ? depthwise_f : conv_f;
    return 0;
}

/* ---- pooling, resizing ---- */

static const char *max_pool_f(nn_model *m, struct op *o)
{
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);
    const int ih = in->info.dims[1], iw = in->info.dims[2], c = in->info.dims[3];
    const int oh = out->info.dims[1], ow = out->info.dims[2];
    const float *x = in->data;
    float *y = out->data;
    for (int b = 0; b < in->info.dims[0]; b++, x += (size_t)ih * iw * c)
        for (int oy = 0; oy < oh; oy++)
            for (int ox = 0; ox < ow; ox++, y += c) {
                for (int k = 0; k < c; k++)
                    y[k] = -3.4e38f;
                for (int ky = 0; ky < o->filter_h; ky++) {
                    const int iy = oy * o->stride_h - o->pad_h + ky;
                    if (iy < 0 || iy >= ih)
                        continue;
                    for (int kx = 0; kx < o->filter_w; kx++) {
                        const int ix = ox * o->stride_w - o->pad_w + kx;
                        if (ix < 0 || ix >= iw)
                            continue;
                        const float *px = x + ((size_t)iy * iw + ix) * c;
                        for (int k = 0; k < c; k++)
                            if (px[k] > y[k])
                                y[k] = px[k];
                    }
                }
            }
    clamp_floats(out->data, count_of(out), o->activation);
    return 0;
}

static const char *prepare_max_pool_f(nn_model *m, struct op *o, uint32_t options)
{
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);
    if (in->info.ndims != 4 || out->info.ndims != 4 || in->info.type != NN_FLOAT32 || out->info.type != NN_FLOAT32)
        return "max pooling is provided for four-dimensional float32 only";
    const int padding = (int)field_u8(m, options, 0, PAD_SAME);
    o->stride_w = (int)field_u32(m, options, 1, 1);
    o->stride_h = (int)field_u32(m, options, 2, 1);
    o->filter_w = (int)field_u32(m, options, 3, 1);
    o->filter_h = (int)field_u32(m, options, 4, 1);
    o->activation = (int)field_u8(m, options, 5, ACT_NONE);
    const int ih = in->info.dims[1], iw = in->info.dims[2], oh = out->info.dims[1], ow = out->info.dims[2];
    if (o->stride_w < 1 || o->stride_h < 1 || o->filter_w < 1 || o->filter_h < 1 || o->activation > ACT_RELU6)
        return "strides, window or activation function not provided";
    const int want_h = padding == PAD_SAME ? (ih + o->stride_h - 1) / o->stride_h : (ih - o->filter_h) / o->stride_h + 1;
    const int want_w = padding == PAD_SAME ? (iw + o->stride_w - 1) / o->stride_w : (iw - o->filter_w) / o->stride_w + 1;
    if (oh != want_h || ow != want_w || in->info.dims[0] != out->info.dims[0] || in->info.dims[3] != out->info.dims[3] ||
        (padding == PAD_VALID && (ih < o->filter_h || iw < o->filter_w)))
        return "an output of a size that does not follow from its input";
    same_padding(ih, oh, o->stride_h, o->filter_h, 1, padding, &o->pad_h);
    same_padding(iw, ow, o->stride_w, o->filter_w, 1, padding, &o->pad_w);
    o->run = max_pool_f;
    return 0;
}

/* p[0]: align corners, p[1]: half pixel centres */
static const char *resize_nearest(nn_model *m, struct op *o)
{
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);
    const int ih = in->info.dims[1], iw = in->info.dims[2], oh = out->info.dims[1], ow = out->info.dims[2];
    const size_t cell = (size_t)in->info.dims[3] * element_size_of(in);
    const float sy = o->p[0] && oh > 1 ? (float)(ih - 1) / (float)(oh - 1) : (float)ih / (float)oh;
    const float sx = o->p[0] && ow > 1 ? (float)(iw - 1) / (float)(ow - 1) : (float)iw / (float)ow;
    const float offset = o->p[1] ? 0.5f : 0;
    const uint8_t *x = in->data;
    uint8_t *y = out->data;
    for (int b = 0; b < in->info.dims[0]; b++, x += (size_t)ih * iw * cell)
        for (int oy = 0; oy < oh; oy++) {
            int iy = (int)(((float)oy + offset) * sy + (o->p[0] ? 0.5f : 0));
            iy = iy > ih - 1 ? ih - 1 : iy;
            for (int ox = 0; ox < ow; ox++, y += cell) {
                int ix = (int)(((float)ox + offset) * sx + (o->p[0] ? 0.5f : 0));
                ix = ix > iw - 1 ? iw - 1 : ix;
                memcpy(y, x + ((size_t)iy * iw + ix) * cell, cell);
            }
        }
    return 0;
}

static const char *prepare_resize_nearest(nn_model *m, struct op *o, uint32_t options)
{
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);
    if (in->info.ndims != 4 || out->info.ndims != 4 || in->info.type != out->info.type || !element_size_of(in) ||
        in->info.dims[0] != out->info.dims[0] || in->info.dims[3] != out->info.dims[3])
        return "resizing is provided for four-dimensional tensors, the channels kept";
    o->p[0] = (int)field_u8(m, options, 0, 0);
    o->p[1] = (int)field_u8(m, options, 1, 0);
    o->run = resize_nearest;
    return 0;
}

/* ---- one value at a time ---- */

static void logistic_part(void *arg, int part, int parts)
{
    nn_model *m = ((struct part_of *)arg)->m;
    struct op *o = ((struct part_of *)arg)->o;
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);
    const float *x = in->data;
    float *y = out->data;
    const size_t n = count_of(out);
    for (size_t i = n * (size_t)part / (size_t)parts, end = n * ((size_t)part + 1) / (size_t)parts; i < end; i++)
        y[i] = 1.0f / (1.0f + exp_f(-x[i]));
}

static const char *logistic_f(nn_model *m, struct op *o)
{
    struct part_of work = { m, o };
    in_parts(logistic_part, &work, count_of(T(m, o->out)) >= 4096);
    return 0;
}

/* Along the last dimension; p[0]: its length. */
static const char *softmax_f(nn_model *m, struct op *o)
{
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);
    const float *x = in->data;
    float *y = out->data;
    const size_t depth = (size_t)o->p[0], rows = count_of(out) / depth;
    for (size_t r = 0; r < rows; r++, x += depth, y += depth) {
        float most = x[0], sum = 0;
        for (size_t i = 1; i < depth; i++)
            most = x[i] > most ? x[i] : most;
        for (size_t i = 0; i < depth; i++)
            sum += y[i] = exp_f((x[i] - most) * o->beta);
        for (size_t i = 0; i < depth; i++)
            y[i] /= sum;
    }
    return 0;
}

static double get_number(const struct tensor *t, size_t i)
{
    const uint8_t *p = (const uint8_t *)t->data + i * element_size_of(t);
    switch (t->info.type) {
    case NN_FLOAT32: { float v; memcpy(&v, p, 4); return (double)v; }
    case NN_INT32:   { int32_t v; memcpy(&v, p, 4); return (double)v; }
    case NN_INT64:   { int64_t v; memcpy(&v, p, 8); return (double)v; }
    case NN_INT8:    return (double)(int8_t)*p;
    default:         return (double)*p;         /* uint8, bool */
    }
}

static const char *cast(nn_model *m, struct op *o)
{
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);
    uint8_t *y = out->data;
    for (size_t i = 0, n = count_of(out); i < n; i++) {
        const double v = in->info.type == NN_BOOL ? (double)(get_number(in, i) != 0) : get_number(in, i);
        switch (out->info.type) {
        case NN_FLOAT32: { float w = (float)v; memcpy(y + 4 * i, &w, 4); break; }
        case NN_INT32:   { int32_t w = (int32_t)v; memcpy(y + 4 * i, &w, 4); break; }
        case NN_INT64:   { int64_t w = (int64_t)v; memcpy(y + 8 * i, &w, 8); break; }
        case NN_BOOL:    y[i] = v != 0; break;
        default:         y[i] = (uint8_t)(int)v; break;
        }
    }
    return 0;
}

/* ---- two inputs, the smaller one repeated (broadcasting) ---- */

NN_FAST static const char *binary(nn_model *m, struct op *o)
{
    const struct tensor *a = T(m, o->in[0]), *b = T(m, o->in[1]), *out = T(m, o->out);
    int da[4], db[4], d[4];
    dims4(a, da), dims4(b, db), dims4(out, d);
    if (a->info.type == NN_FLOAT32 && a->info.bytes == out->info.bytes && b->info.bytes == out->info.bytes) {
        const float *restrict x = a->data, *restrict z = b->data;
        float *restrict y = out->data;
        const size_t n = count_of(out);
        if (o->code == OP_MUL)
            for (size_t i = 0; i < n; i++) y[i] = x[i] * z[i];
        else if (o->code == OP_ADD)
            for (size_t i = 0; i < n; i++) y[i] = x[i] + z[i];
        else
            for (size_t i = 0; i < n; i++) y[i] = x[i] - z[i];
        clamp_floats(y, n, o->activation);
        return 0;
    }
    const size_t sa[4] = { (size_t)da[1] * da[2] * da[3], (size_t)da[2] * da[3], (size_t)da[3], 1 };
    const size_t sb[4] = { (size_t)db[1] * db[2] * db[3], (size_t)db[2] * db[3], (size_t)db[3], 1 };
    size_t at = 0;
    for (int i0 = 0; i0 < d[0]; i0++)
        for (int i1 = 0; i1 < d[1]; i1++)
            for (int i2 = 0; i2 < d[2]; i2++)
                for (int i3 = 0; i3 < d[3]; i3++, at++) {
                    const size_t ia = (da[0] > 1 ? i0 : 0) * sa[0] + (da[1] > 1 ? i1 : 0) * sa[1] +
                                      (da[2] > 1 ? i2 : 0) * sa[2] + (da[3] > 1 ? i3 : 0);
                    const size_t ib = (db[0] > 1 ? i0 : 0) * sb[0] + (db[1] > 1 ? i1 : 0) * sb[1] +
                                      (db[2] > 1 ? i2 : 0) * sb[2] + (db[3] > 1 ? i3 : 0);
                    if (a->info.type == NN_FLOAT32) {
                        float x, z;
                        memcpy(&x, (const uint8_t *)a->data + 4 * ia, 4);
                        memcpy(&z, (const uint8_t *)b->data + 4 * ib, 4);
                        ((float *)out->data)[at] = o->code == OP_MUL ? x * z : o->code == OP_ADD ? x + z : x - z;
                    } else {
                        int64_t x, z, r;                /* constants in the file need not be aligned */
                        memcpy(&x, (const uint8_t *)a->data + 8 * ia, 8);
                        memcpy(&z, (const uint8_t *)b->data + 8 * ib, 8);
                        switch (o->code) {
                        case OP_MUL:    r = (int64_t)((uint64_t)x * (uint64_t)z); break;
                        case OP_ADD:    r = (int64_t)((uint64_t)x + (uint64_t)z); break;
                        case OP_SUB:    r = (int64_t)((uint64_t)x - (uint64_t)z); break;
                        case OP_LESS:   ((uint8_t *)out->data)[at] = x < z; continue;
                        default:                        /* FLOOR_MOD: the sign of the divisor */
                            if (z == 0 || (x == INT64_MIN && z == -1))
                                return "a division by zero";
                            r = x % z;
                            if (r && (r < 0) != (z < 0))
                                r += z;
                        }
                        memcpy((uint8_t *)out->data + 8 * at, &r, 8);
                    }
                }
    if (a->info.type == NN_FLOAT32)
        clamp_floats(out->data, count_of(out), o->activation);
    return 0;
}

static const char *prepare_binary(nn_model *m, struct op *o, uint32_t options)
{
    if (o->in[1] < 0 || !T(m, o->in[1])->data)
        return "needs two inputs";
    const struct tensor *a = T(m, o->in[0]), *b = T(m, o->in[1]), *out = T(m, o->out);
    const int type = a->info.type;
    if (b->info.type != type || (type != NN_FLOAT32 && type != NN_INT64) ||
        out->info.type != (o->code == OP_LESS ? NN_BOOL : type) ||
        (type == NN_FLOAT32 && (o->code == OP_LESS || o->code == OP_FLOOR_MOD)))
        return "provided for two float32 (add, subtract, multiply) or two int64 only";
    int da[4], db[4], d[4];
    dims4(a, da), dims4(b, db), dims4(out, d);
    for (int i = 0; i < 4; i++)
        if ((da[i] != d[i] && da[i] != 1) || (db[i] != d[i] && db[i] != 1) || (da[i] != d[i] && db[i] != d[i]))
            return "inputs whose shapes do not fit the output";
    o->activation = o->code == OP_ADD || o->code == OP_SUB || o->code == OP_MUL ? (int)field_u8(m, options, 0, ACT_NONE)
                                                                                 : ACT_NONE;
    if (o->activation > ACT_RELU6 || (type != NN_FLOAT32 && o->activation))
        return "an activation function not provided";
    o->run = binary;
    return 0;
}

/* ---- moving values about: any element type ---- */

static const char *concat_any(nn_model *m, struct op *o)
{
    const struct tensor *out = T(m, o->out);
    uint8_t *y = out->data;
    const size_t outer = (size_t)o->p[0];
    for (size_t r = 0; r < outer; r++)
        for (unsigned i = 0; i < o->nins; i++) {
            const struct tensor *in = T(m, o->ins[i]);
            const size_t chunk = in->info.bytes / outer;
            memcpy(y, (const uint8_t *)in->data + r * chunk, chunk);
            y += chunk;
        }
    return 0;
}

static const char *prepare_concat_any(nn_model *m, struct op *o, uint32_t options)
{
    const struct tensor *out = T(m, o->out);
    int axis = (int)field_u32(m, options, 0, 0);
    if (axis < 0)
        axis += out->info.ndims;
    if (axis < 0 || axis >= out->info.ndims || field_u8(m, options, 1, 0) || !element_size_of(out))
        return "concatenation with an activation function, or along a dimension the output does not have";
    size_t outer = 1, total = 0;
    for (int d = 0; d < axis; d++)
        outer *= (size_t)out->info.dims[d];
    for (unsigned i = 0; i < o->nins; i++) {
        const struct tensor *in = T(m, o->ins[i]);
        if (in->info.type != out->info.type || in->info.ndims != out->info.ndims || in->info.bytes % outer)
            return "inputs of another type or shape than the output";
        for (int d = 0; d < out->info.ndims; d++)
            if (d != axis && in->info.dims[d] != out->info.dims[d])
                return "inputs of another type or shape than the output";
        total += in->info.bytes;
    }
    if (total != out->info.bytes)
        return "inputs that do not add up to the output";
    o->p[0] = (int)outer;
    o->run = concat_any;
    return 0;
}

/* The output's element (i0, i1, i2, i3) is the input's element
 * p[d] + i_d * p[4 + d] in each dimension d. */
static const char *strided_slice(nn_model *m, struct op *o)
{
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);
    int di[4];
    dims4(in, di);
    const size_t es = element_size_of(in);
    const size_t s[4] = { (size_t)di[1] * di[2] * di[3], (size_t)di[2] * di[3], (size_t)di[3], 1 };
    const uint8_t *x = in->data;
    uint8_t *y = out->data;
    const int *begin = o->p, *step = o->p + 4, *count = o->p + 8;
    for (int i0 = 0; i0 < count[0]; i0++)
        for (int i1 = 0; i1 < count[1]; i1++)
            for (int i2 = 0; i2 < count[2]; i2++) {
                const size_t row = (size_t)(begin[0] + i0 * step[0]) * s[0] + (size_t)(begin[1] + i1 * step[1]) * s[1] +
                                   (size_t)(begin[2] + i2 * step[2]) * s[2] + (size_t)begin[3];
                if (step[3] == 1) {
                    memcpy(y, x + row * es, (size_t)count[3] * es);
                    y += (size_t)count[3] * es;
                } else
                    for (int i3 = 0; i3 < count[3]; i3++, y += es)
                        memcpy(y, x + (row + (size_t)i3 * (size_t)step[3]) * es, es);
            }
    return 0;
}

static const char *prepare_strided_slice(nn_model *m, struct op *o, uint32_t options)
{
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);
    const int n = in->info.ndims, lead = 4 - n;
    if (o->nins != 4 || !constant(m, o->ins[1]) || !constant(m, o->ins[2]) || !constant(m, o->ins[3]))
        return "begin, end and strides are not constants";
    const struct tensor *tb = T(m, o->ins[1]), *te = T(m, o->ins[2]), *ts = T(m, o->ins[3]);
    if (!is_list(tb) || !is_list(te) || !is_list(ts) || count_of(tb) != (size_t)n || count_of(te) != (size_t)n ||
        count_of(ts) != (size_t)n || in->info.type != out->info.type || !element_size_of(in))
        return "begin, end and strides do not fit the input";
    const uint32_t begin_mask = field_u32(m, options, 0, 0), end_mask = field_u32(m, options, 1, 0);
    const uint32_t shrink = field_u32(m, options, 4, 0);
    if (field_u32(m, options, 2, 0) || field_u32(m, options, 3, 0))
        return "ellipsis and new-axis masks are not provided";
    const int offset = (int)field_u8(m, options, 5, 0);
    size_t total = 1;
    for (int d = 0; d < 4; d++)
        o->p[d] = 0, o->p[4 + d] = 1, o->p[8 + d] = 1;
    for (int d = 0; d < n; d++) {
        const int64_t dim = in->info.dims[d], step = list_item(ts, (size_t)d);
        int64_t b = list_item(tb, (size_t)d), e = list_item(te, (size_t)d);
        if (step < 1 || step > dim)
            return "a stride below one (backwards slices are not provided)";
        if (offset)
            e += b;
        b = b < 0 ? b + dim : b;
        e = e < 0 ? e + dim : e;
        if (begin_mask >> d & 1)
            b = 0;
        if (end_mask >> d & 1)
            e = dim;
        b = b < 0 ? 0 : b > dim ? dim : b;
        if (shrink >> d & 1)
            e = b + 1;
        e = e < b ? b : e > dim ? dim : e;
        const int64_t count = (e - b + step - 1) / step;
        if (count < 1)
            return "an empty slice";
        o->p[lead + d] = (int)b, o->p[4 + lead + d] = (int)step, o->p[8 + lead + d] = (int)count;
        total *= (size_t)count;
    }
    if (total != count_of(out))
        return "an output of a size that does not follow from its input";
    o->run = strided_slice;
    return 0;
}

/* p[k]: the input dimension that becomes the output's dimension k. */
static const char *transpose(nn_model *m, struct op *o)
{
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);
    int di[4], d[4], i[4];
    dims4(in, di), dims4(out, d);
    const size_t es = element_size_of(in);
    const size_t s[4] = { (size_t)di[1] * di[2] * di[3], (size_t)di[2] * di[3], (size_t)di[3], 1 };
    const size_t s0 = s[o->p[0]], s1 = s[o->p[1]], s2 = s[o->p[2]], s3 = s[o->p[3]];
    const uint8_t *x = in->data;
    uint8_t *y = out->data;
    for (i[0] = 0; i[0] < d[0]; i[0]++)
        for (i[1] = 0; i[1] < d[1]; i[1]++)
            for (i[2] = 0; i[2] < d[2]; i[2]++) {
                const uint8_t *row = x + ((size_t)i[0] * s0 + (size_t)i[1] * s1 + (size_t)i[2] * s2) * es;
                if (es == 4)
                    for (i[3] = 0; i[3] < d[3]; i[3]++, y += 4)
                        memcpy(y, row + (size_t)i[3] * s3 * 4, 4);
                else
                    for (i[3] = 0; i[3] < d[3]; i[3]++, y += es)
                        memcpy(y, row + (size_t)i[3] * s3 * es, es);
            }
    return 0;
}

static const char *prepare_transpose(nn_model *m, struct op *o)
{
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);
    const int n = in->info.ndims, lead = 4 - n;
    if (!constant(m, o->in[1]) || !is_list(T(m, o->in[1])) || count_of(T(m, o->in[1])) != (size_t)n ||
        out->info.ndims != n || in->info.type != out->info.type || !element_size_of(in))
        return "the new order is not a constant that fits the input";
    unsigned seen = 0;
    for (int d = 0; d < lead; d++)
        o->p[d] = d;
    for (int d = 0; d < n; d++) {
        const int64_t from = list_item(T(m, o->in[1]), (size_t)d);
        if (from < 0 || from >= n || (seen >> from & 1) || out->info.dims[d] != in->info.dims[from])
            return "a new order that does not fit the tensors";
        seen |= 1u << from;
        o->p[lead + d] = lead + (int)from;
    }
    o->run = transpose;
    return 0;
}

/* p[d]: the zeros before the input in dimension d. */
static const char *pad(nn_model *m, struct op *o)
{
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);
    int di[4], d[4];
    dims4(in, di), dims4(out, d);
    const size_t es = element_size_of(in), run = (size_t)di[3] * es;
    const uint8_t *x = in->data;
    uint8_t *y = out->data;
    memset(y, 0, out->info.bytes);
    for (int i0 = 0; i0 < di[0]; i0++)
        for (int i1 = 0; i1 < di[1]; i1++)
            for (int i2 = 0; i2 < di[2]; i2++, x += run)
                memcpy(y + ((((size_t)(i0 + o->p[0]) * d[1] + (size_t)(i1 + o->p[1])) * d[2] + (size_t)(i2 + o->p[2])) *
                            d[3] + (size_t)o->p[3]) * es, x, run);
    return 0;
}

static const char *prepare_pad(nn_model *m, struct op *o)
{
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);
    const int n = in->info.ndims, lead = 4 - n;
    if (!constant(m, o->in[1]) || !is_list(T(m, o->in[1])) || count_of(T(m, o->in[1])) != 2 * (size_t)n ||
        out->info.ndims != n || in->info.type != out->info.type ||
        (in->info.type != NN_FLOAT32 && in->info.type != NN_INT32 && in->info.type != NN_INT64))
        return "padding is provided for float32 and whole numbers, with constant amounts";
    for (int d = 0; d < 4; d++)
        o->p[d] = 0;
    for (int d = 0; d < n; d++) {
        const int64_t before = list_item(T(m, o->in[1]), 2 * (size_t)d), after = list_item(T(m, o->in[1]), 2 * (size_t)d + 1);
        if (before < 0 || after < 0 || before + after + in->info.dims[d] != out->info.dims[d])
            return "an output of a size that does not follow from its input";
        o->p[lead + d] = (int)before;
    }
    o->run = pad;
    return 0;
}

static const char *tile(nn_model *m, struct op *o)
{
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);
    int di[4], d[4];
    dims4(in, di), dims4(out, d);
    const size_t es = element_size_of(in);
    const uint8_t *x = in->data;
    uint8_t *y = out->data;
    for (int i0 = 0; i0 < d[0]; i0++)
        for (int i1 = 0; i1 < d[1]; i1++)
            for (int i2 = 0; i2 < d[2]; i2++)
                for (int i3 = 0; i3 < d[3]; i3++, y += es)
                    memcpy(y, x + ((((size_t)(i0 % di[0]) * di[1] + (size_t)(i1 % di[1])) * di[2] + (size_t)(i2 % di[2])) *
                                   di[3] + (size_t)(i3 % di[3])) * es, es);
    return 0;
}

static const char *prepare_tile(nn_model *m, struct op *o)
{
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);
    const int n = in->info.ndims;
    if (!constant(m, o->in[1]) || !is_list(T(m, o->in[1])) || count_of(T(m, o->in[1])) != (size_t)n ||
        out->info.ndims != n || in->info.type != out->info.type || !element_size_of(in))
        return "the repeat counts are not a constant that fits the input";
    for (int d = 0; d < n; d++)
        if (list_item(T(m, o->in[1]), (size_t)d) * in->info.dims[d] != out->info.dims[d])
            return "an output of a size that does not follow from its input";
    o->run = tile;
    return 0;
}

/* p[0]: the dimension the indices choose along. */
static const char *gather(nn_model *m, struct op *o)
{
    const struct tensor *in = T(m, o->in[0]), *idx = T(m, o->in[1]), *out = T(m, o->out);
    const int axis = o->p[0];
    size_t outer = 1, inner = element_size_of(in);
    for (int d = 0; d < axis; d++)
        outer *= (size_t)in->info.dims[d];
    for (int d = axis + 1; d < in->info.ndims; d++)
        inner *= (size_t)in->info.dims[d];
    const size_t n = count_of(idx), len = (size_t)in->info.dims[axis];
    const uint8_t *x = in->data;
    uint8_t *y = out->data;
    for (size_t r = 0; r < outer; r++)
        for (size_t i = 0; i < n; i++, y += inner) {
            const int64_t k = list_item(idx, i);
            if (k < 0 || (size_t)k >= len)
                return "an index outside the tensor";
            memcpy(y, x + (r * len + (size_t)k) * inner, inner);
        }
    return 0;
}

static const char *prepare_gather(nn_model *m, struct op *o, uint32_t options)
{
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);
    if (o->in[1] < 0 || !T(m, o->in[1])->data || !is_list(T(m, o->in[1])) || in->info.type != out->info.type ||
        !element_size_of(in) || field_u32(m, options, 1, 0))
        return "gathering needs int32 or int64 indices, and batch dimensions are not provided";
    int axis = (int)field_u32(m, options, 0, 0);
    if (axis < 0)
        axis += in->info.ndims;
    if (axis < 0 || axis >= in->info.ndims)
        return "a dimension the input does not have";
    if (count_of(out) != count_of(in) / (size_t)in->info.dims[axis] * count_of(T(m, o->in[1])))
        return "an output of a size that does not follow from its inputs";
    o->p[0] = axis;
    o->run = gather;
    return 0;
}

/* Each row of the indices names an element, or a slice, of the input. */
static const char *gather_nd(nn_model *m, struct op *o)
{
    const struct tensor *in = T(m, o->in[0]), *idx = T(m, o->in[1]), *out = T(m, o->out);
    const int depth = idx->info.dims[idx->info.ndims - 1];
    size_t slice = element_size_of(in);
    for (int d = depth; d < in->info.ndims; d++)
        slice *= (size_t)in->info.dims[d];
    const size_t rows = count_of(idx) / (size_t)depth;
    const uint8_t *x = in->data;
    uint8_t *y = out->data;
    for (size_t r = 0; r < rows; r++, y += slice) {
        size_t at = 0;
        for (int d = 0; d < depth; d++) {
            const int64_t k = list_item(idx, r * (size_t)depth + (size_t)d);
            if (k < 0 || k >= in->info.dims[d])
                return "an index outside the tensor";
            at = at * (size_t)in->info.dims[d] + (size_t)k;
        }
        memcpy(y, x + at * slice, slice);
    }
    return 0;
}

static const char *prepare_gather_nd(nn_model *m, struct op *o)
{
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);
    if (o->in[1] < 0 || !T(m, o->in[1])->data || !is_list(T(m, o->in[1])) || in->info.type != out->info.type ||
        !element_size_of(in) || T(m, o->in[1])->info.ndims < 1)
        return "gathering needs int32 or int64 indices";
    const struct tensor *idx = T(m, o->in[1]);
    const int depth = idx->info.dims[idx->info.ndims - 1];
    if (depth < 1 || depth > in->info.ndims)
        return "indices longer than the input has dimensions";
    size_t slice = 1;
    for (int d = depth; d < in->info.ndims; d++)
        slice *= (size_t)in->info.dims[d];
    if (count_of(out) != count_of(idx) / (size_t)depth * slice)
        return "an output of a size that does not follow from its inputs";
    o->run = gather_nd;
    return 0;
}

/* ---- matrices, the largest, the best k ---- */

/* p[0], p[1]: the first, the second matrix is taken transposed. The two
 * dimensions in front count matrices; one matrix there is used for all. */
NN_FAST static const char *batch_matmul(nn_model *m, struct op *o)
{
    const struct tensor *a = T(m, o->in[0]), *b = T(m, o->in[1]), *out = T(m, o->out);
    int da[4], db[4], d[4];
    dims4(a, da), dims4(b, db), dims4(out, d);
    const int rows = d[2], cols = d[3], mid = o->p[0] ? da[2] : da[3];
    const size_t ma = (size_t)da[2] * da[3], mb = (size_t)db[2] * db[3];
    const size_t ar = o->p[0] ? 1 : (size_t)da[3], am = o->p[0] ? (size_t)da[3] : 1;    /* steps: a row, an element */
    const size_t bm = o->p[1] ? 1 : (size_t)db[3], bc = o->p[1] ? (size_t)db[3] : 1;
    float *y = out->data;
    for (int i0 = 0; i0 < d[0]; i0++)
        for (int i1 = 0; i1 < d[1]; i1++) {
            const float *x = (const float *)a->data + ((size_t)(da[0] > 1 ? i0 : 0) * da[1] + (size_t)(da[1] > 1 ? i1 : 0)) * ma;
            const float *z = (const float *)b->data + ((size_t)(db[0] > 1 ? i0 : 0) * db[1] + (size_t)(db[1] > 1 ? i1 : 0)) * mb;
            for (int r = 0; r < rows; r++)
                for (int c = 0; c < cols; c++) {
                    float sum = 0;
                    for (int k = 0; k < mid; k++)
                        sum += x[(size_t)r * ar + (size_t)k * am] * z[(size_t)k * bm + (size_t)c * bc];
                    *y++ = sum;
                }
        }
    return 0;
}

static const char *prepare_batch_matmul(nn_model *m, struct op *o, uint32_t options)
{
    if (o->in[1] < 0 || !T(m, o->in[1])->data)
        return "needs two inputs";
    const struct tensor *a = T(m, o->in[0]), *b = T(m, o->in[1]), *out = T(m, o->out);
    if (a->info.type != NN_FLOAT32 || b->info.type != NN_FLOAT32 || out->info.type != NN_FLOAT32 ||
        a->info.ndims < 2 || b->info.ndims < 2)
        return "matrix products are provided for float32 only";
    int da[4], db[4], d[4];
    dims4(a, da), dims4(b, db), dims4(out, d);
    o->p[0] = (int)field_u8(m, options, 0, 0);
    o->p[1] = (int)field_u8(m, options, 1, 0);
    const int rows = o->p[0] ? da[3] : da[2], mid = o->p[0] ? da[2] : da[3];
    const int mid_b = o->p[1] ? db[3] : db[2], cols = o->p[1] ? db[2] : db[3];
    if (mid != mid_b || d[2] != rows || d[3] != cols)
        return "matrices that do not fit each other or the output";
    for (int i = 0; i < 2; i++)
        if ((da[i] != d[i] && da[i] != 1) || (db[i] != d[i] && db[i] != 1) || (da[i] != d[i] && db[i] != d[i]))
            return "matrices that do not fit each other or the output";
    o->run = batch_matmul;
    return 0;
}

/* p[d]: 1 for a dimension the largest is taken over. */
static const char *reduce_max(nn_model *m, struct op *o)
{
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);
    int di[4];
    dims4(in, di);
    size_t s[4], mult = 1;
    for (int d = 3; d >= 0; d--) {
        s[d] = o->p[d] ? 0 : mult;
        mult *= o->p[d] ? 1 : (size_t)di[d];
    }
    const float *x = in->data;
    float *y = out->data;
    for (size_t i = 0; i < mult; i++)
        y[i] = -3.4e38f;
    for (int i0 = 0; i0 < di[0]; i0++)
        for (int i1 = 0; i1 < di[1]; i1++)
            for (int i2 = 0; i2 < di[2]; i2++)
                for (int i3 = 0; i3 < di[3]; i3++, x++) {
                    float *to = y + (size_t)i0 * s[0] + (size_t)i1 * s[1] + (size_t)i2 * s[2] + (size_t)i3 * s[3];
                    if (*x > *to)
                        *to = *x;
                }
    return 0;
}

static const char *prepare_reduce_max(nn_model *m, struct op *o)
{
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);
    const int n = in->info.ndims, lead = 4 - n;
    if (!constant(m, o->in[1]) || !is_list(T(m, o->in[1])) || in->info.type != NN_FLOAT32 || out->info.type != NN_FLOAT32)
        return "the largest is provided for float32, over constant dimensions";
    for (int d = 0; d < 4; d++)
        o->p[d] = 0;
    for (size_t i = 0; i < count_of(T(m, o->in[1])); i++) {
        int64_t axis = list_item(T(m, o->in[1]), i);
        axis = axis < 0 ? axis + n : axis;
        if (axis < 0 || axis >= n)
            return "a dimension the input does not have";
        o->p[lead + axis] = 1;
    }
    size_t left = 1;
    for (int d = 0; d < n; d++)
        left *= o->p[lead + d] ? 1 : (size_t)in->info.dims[d];
    if (left != count_of(out))
        return "an output of a size that does not follow from its input";
    o->run = reduce_max;
    return 0;
}

/* The p[0] largest of each row, largest first; of equals the first. */
static const char *topk(nn_model *m, struct op *o)
{
    const struct tensor *in = T(m, o->in[0]), *values = T(m, o->outs[0]), *indices = T(m, o->outs[1]);
    const int k = o->p[0], len = in->info.dims[in->info.ndims - 1];
    const size_t rows = count_of(in) / (size_t)len;
    const float *x = in->data;
    float *v = values->data;
    int32_t *at = indices->data;
    uint8_t *taken = (uint8_t *)o->fw;
    for (size_t r = 0; r < rows; r++, x += len, v += k, at += k) {
        memset(taken, 0, (size_t)len);
        for (int j = 0; j < k; j++) {
            int best = -1;
            for (int i = 0; i < len; i++)
                if (!taken[i] && (best < 0 || x[i] > x[best]))
                    best = i;
            taken[best] = 1;
            v[j] = x[best];
            at[j] = best;
        }
    }
    return 0;
}

static const char *prepare_topk(nn_model *m, struct op *o)
{
    const struct tensor *in = T(m, o->in[0]);
    if (o->outs[1] < 0 || !constant(m, o->in[1]) || !is_list(T(m, o->in[1])) || in->info.type != NN_FLOAT32 ||
        T(m, o->outs[0])->info.type != NN_FLOAT32 || T(m, o->outs[1])->info.type != NN_INT32 || in->info.ndims < 1)
        return "the best k are provided for float32, with a constant k and int32 places";
    const int64_t k = list_item(T(m, o->in[1]), 0);
    const int len = in->info.dims[in->info.ndims - 1];
    const size_t rows = count_of(in) / (size_t)len;
    if (k < 1 || k > len || count_of(T(m, o->outs[0])) != rows * (size_t)k || count_of(T(m, o->outs[1])) != rows * (size_t)k)
        return "outputs of a size that does not follow from the input";
    o->fw = malloc((size_t)len);                /* which are taken, while a row is worked on */
    if (!o->fw)
        return "out of memory";
    o->p[0] = (int)k;
    o->run = topk;
    return 0;
}

static const char *prepare_same_f(nn_model *m, struct op *o, kernel_fn run, const char *what)
{
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);
    if (in->info.type != NN_FLOAT32 || out->info.type != NN_FLOAT32 || in->info.bytes != out->info.bytes)
        return what;
    o->run = run;
    return 0;
}

static const char *prepare_softmax_f(nn_model *m, struct op *o, uint32_t options)
{
    const struct tensor *in = T(m, o->in[0]);
    if (in->info.ndims < 1)
        return "softmax of a single value";
    o->beta = field_float(m, options, 0, 0);
    o->p[0] = in->info.dims[in->info.ndims - 1];
    return prepare_same_f(m, o, softmax_f, "softmax with a float32 input needs a float32 output of the same shape");
}

static const char *prepare_cast(nn_model *m, struct op *o)
{
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);
    if (!element_size_of(in) || !element_size_of(out) || count_of(in) != count_of(out))
        return "a conversion between element types not provided";
    o->run = cast;
    return 0;
}
