/*
 * nn: a reader for TensorFlow Lite model files and the kernels of a
 * quantised convolutional network. See nn.h.
 *
 * The file is a FlatBuffer (TensorFlow's schema.fbs, file identifier
 * "TFL3"): tables found through offsets, their fields through a table of
 * 16-bit offsets in front of each. Only what is needed is read, in place;
 * every offset is checked against the file's size.
 *
 * The kernels follow TensorFlow Lite's reference kernels
 * (tensorflow/lite/kernels/internal/reference) and its way of preparing
 * them (kernel_util.cc, quantization_util.cc), so that the output is the
 * same bytes: a real multiplier becomes a 32-bit fixed-point number and a
 * shift, products are rounded as gemmlowp does.
 *
 * Provided: CONV_2D, DEPTHWISE_CONV_2D, AVERAGE_POOL_2D, ADD, RESHAPE,
 * SQUEEZE, SOFTMAX; tensors of uint8 (one scale a tensor) and int8 (a
 * scale per output channel for the filters).
 */
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <semaphore.h>
#include "nn.h"

/* ---- the model file ---- */

enum {                              /* BuiltinOperator */
    OP_ADD = 0, OP_AVERAGE_POOL_2D = 1, OP_CONCATENATION = 2, OP_CONV_2D = 3, OP_DEPTHWISE_CONV_2D = 4,
    OP_DEQUANTIZE = 6, OP_FULLY_CONNECTED = 9, OP_LOGISTIC = 14, OP_MAX_POOL_2D = 17, OP_MUL = 18,
    OP_RELU = 19, OP_RELU6 = 21, OP_RESHAPE = 22, OP_RESIZE_BILINEAR = 23, OP_SOFTMAX = 25, OP_PAD = 34,
    OP_MEAN = 40, OP_SQUEEZE = 43, OP_QUANTIZE = 114, OP_HARD_SWISH = 117, OP_CUSTOM = 32,
    OP_GATHER = 36, OP_TRANSPOSE = 39, OP_SUB = 41, OP_STRIDED_SLICE = 45, OP_TOPK_V2 = 48, OP_CAST = 53,
    OP_LESS = 58, OP_TILE = 69, OP_REDUCE_MAX = 82, OP_FLOOR_MOD = 95, OP_RESIZE_NEAREST_NEIGHBOR = 97,
    OP_GATHER_ND = 107, OP_BATCH_MATMUL = 126,
};
static const struct { int code; const char *name; } op_names[] = {
    { OP_ADD, "ADD" }, { OP_AVERAGE_POOL_2D, "AVERAGE_POOL_2D" }, { OP_CONCATENATION, "CONCATENATION" },
    { OP_CONV_2D, "CONV_2D" }, { OP_DEPTHWISE_CONV_2D, "DEPTHWISE_CONV_2D" }, { OP_DEQUANTIZE, "DEQUANTIZE" },
    { OP_FULLY_CONNECTED, "FULLY_CONNECTED" }, { OP_LOGISTIC, "LOGISTIC" }, { OP_MAX_POOL_2D, "MAX_POOL_2D" },
    { OP_MUL, "MUL" }, { OP_RELU, "RELU" }, { OP_RELU6, "RELU6" }, { OP_RESHAPE, "RESHAPE" },
    { OP_RESIZE_BILINEAR, "RESIZE_BILINEAR" }, { OP_SOFTMAX, "SOFTMAX" }, { OP_PAD, "PAD" }, { OP_MEAN, "MEAN" },
    { OP_SQUEEZE, "SQUEEZE" }, { OP_QUANTIZE, "QUANTIZE" }, { OP_HARD_SWISH, "HARD_SWISH" }, { OP_CUSTOM, "CUSTOM" },
    { OP_GATHER, "GATHER" }, { OP_TRANSPOSE, "TRANSPOSE" }, { OP_SUB, "SUB" }, { OP_STRIDED_SLICE, "STRIDED_SLICE" },
    { OP_TOPK_V2, "TOPK_V2" }, { OP_CAST, "CAST" }, { OP_LESS, "LESS" }, { OP_TILE, "TILE" },
    { OP_REDUCE_MAX, "REDUCE_MAX" }, { OP_FLOOR_MOD, "FLOOR_MOD" },
    { OP_RESIZE_NEAREST_NEIGHBOR, "RESIZE_NEAREST_NEIGHBOR" }, { OP_GATHER_ND, "GATHER_ND" },
    { OP_BATCH_MATMUL, "BATCH_MATMUL" },
};
enum { PAD_SAME = 0, PAD_VALID = 1 };
enum { ACT_NONE = 0, ACT_RELU = 1, ACT_RELU_N1_TO_1 = 2, ACT_RELU6 = 3 };

struct tensor {
    struct nn_tensor_info info;
    void        *data;              /* into the file (constants), or allocated */
    int          owned;
    unsigned     nscales;           /* > 1: a scale for each channel */
    const uint8_t *scales;          /* floats in the file, not aligned */
};

struct op;
typedef const char *(*kernel_fn)(nn_model *, struct op *);

struct op {
    int         code;
    const char *name;
    int         in[3], out;         /* tensor numbers; -1: absent */
    int         stride_w, stride_h, dilation_w, dilation_h, filter_w, filter_h;
    int         pad_w, pad_h, depth_multiplier;
    int32_t     act_min, act_max;
    int32_t    *multiplier;         /* for each output channel */
    int        *shift;
    int32_t    *bias;
    int32_t     in_mult[2], out_mult;       /* ADD */
    int         in_shift[2], out_shift;
    float      *table;              /* SOFTMAX */
    kernel_fn   run;
    uint64_t    us;
    int         activation, pad_h_after, pad_w_after;
    int         delegated;          /* 1: starts a delegate's run, 2: inside one */
    void       *delegate_run;
    int        *ins;                /* all its inputs (in[] holds the first three) */
    unsigned    nins;
    int         axis;
    uint8_t    *lut;                /* LOGISTIC: the output for every input value */
    int         outs[4];            /* all its outputs: detection post-processing has four, TOPK_V2 two */
    float      *fw;                 /* float kernels (nn_float.h): the weights in the kernel's order */
    int         p[12];              /*   and what else the kernel needs, see there */
    float       beta;
    struct detect_options {
        int   max_detections, num_classes;
        float score_threshold, iou_threshold, y_scale, x_scale, h_scale, w_scale;
    } det;
};

struct nn_model {
    const uint8_t *file;
    size_t      size;
    int         bad;                /* an offset pointed outside the file */
    struct tensor *tensors;
    unsigned    ntensors;
    struct op  *ops;
    unsigned    nops;
    int        *inputs, *outputs;
    unsigned    ninputs, noutputs;
    char        error[160];
    uint64_t  (*now_us)(void);
    const struct nn_delegate *delegate;
    int         lean;               /* nn_load_lean(): tensors between operations share memory */
    void      **pool;               /*   that memory */
    unsigned    npool;
};

static uint8_t pending;             /* lean: stands for an output's memory until all operations are read */

static uint32_t rd(nn_model *m, uint64_t at, unsigned bytes)
{
    uint32_t v = 0;
    if (at + bytes > m->size) {
        m->bad = 1;
        return 0;
    }
    memcpy(&v, m->file + at, bytes);            /* little endian, as we are */
    return v;
}

/* Where field `index` of the table at `table` is, or 0 if the file leaves it
 * out (it then has its default value). */
static uint32_t field(nn_model *m, uint32_t table, unsigned index)
{
    if (!table)
        return 0;
    uint32_t vtable = table - rd(m, table, 4);
    if (4 + 2 * index + 2 > rd(m, vtable, 2))
        return 0;
    uint32_t off = rd(m, vtable + 4 + 2 * index, 2);
    return off ? table + off : 0;
}
static uint32_t follow(nn_model *m, uint32_t at)        /* a table, vector or string a field points to */
{
    return at ? at + rd(m, at, 4) : 0;
}
static uint32_t field_u32(nn_model *m, uint32_t table, unsigned index, uint32_t otherwise)
{
    uint32_t at = field(m, table, index);
    return at ? rd(m, at, 4) : otherwise;
}
static uint32_t field_u8(nn_model *m, uint32_t table, unsigned index, uint32_t otherwise)
{
    uint32_t at = field(m, table, index);
    return at ? rd(m, at, 1) : otherwise;
}
static float field_float(nn_model *m, uint32_t table, unsigned index, float otherwise)
{
    uint32_t at = field(m, table, index), bits = at ? rd(m, at, 4) : 0;
    float f = otherwise;
    if (at)
        memcpy(&f, &bits, 4);
    return f;
}
/* A vector: its length, and where its first element is. */
static uint32_t vector(nn_model *m, uint32_t table, unsigned index, uint32_t *first)
{
    uint32_t v = follow(m, field(m, table, index));
    *first = v + 4;
    return v ? rd(m, v, 4) : 0;
}

static const char *fail(nn_model *m, const char *what, const char *detail, int number)
{
    /* no printf here: the library stands on memcpy and malloc alone */
    size_t n = 0;
    for (const char *s = what; *s && n < sizeof(m->error) - 1; s++)
        m->error[n++] = *s;
    if (number >= 0 && n < sizeof(m->error) - 12) {
        char digits[12];
        int d = 0;
        do digits[d++] = (char)('0' + number % 10); while ((number /= 10) > 0);
        m->error[n++] = ' ';
        while (d > 0)
            m->error[n++] = digits[--d];
    }
    if (detail) {
        if (n < sizeof(m->error) - 3)
            m->error[n++] = ':', m->error[n++] = ' ';
        for (const char *s = detail; *s && n < sizeof(m->error) - 1; s++)
            m->error[n++] = *s;
    }
    m->error[n] = 0;
    return m->error;
}

/* ---- fixed-point arithmetic (gemmlowp's fixedpoint.h, TFLite's common.h) ---- */

static inline int32_t doubling_high_mul(int32_t a, int32_t b)
{
    if (a == b && a == INT32_MIN)
        return INT32_MAX;
    int64_t ab = (int64_t)a * b;
    int64_t nudge = ab >= 0 ? (1 << 30) : (1 - (1 << 30));
    return (int32_t)((ab + nudge) / ((int64_t)1 << 31));        /* division: towards zero */
}
static inline int32_t rounding_divide_by_pot(int32_t x, int exponent)
{
    int32_t mask = (int32_t)(((int64_t)1 << exponent) - 1);
    int32_t remainder = x & mask, threshold = (mask >> 1) + (x < 0 ? 1 : 0);
    return (x >> exponent) + (remainder > threshold ? 1 : 0);
}
/* x * multiplier * 2^shift, rounded; multiplier is 2^31 times a number in [0.5, 1). */
static inline int32_t multiply(int32_t x, int32_t multiplier, int shift)
{
    int left = shift > 0 ? shift : 0, right = shift > 0 ? 0 : -shift;
    return rounding_divide_by_pot(doubling_high_mul((int32_t)((uint32_t)x << left), multiplier), right);
}

/* A real number as multiplier and shift: TFLite's QuantizeMultiplier(),
 * which uses frexp() and round(); here from the double's bits. */
static void quantize_multiplier(double real, int32_t *multiplier, int *shift)
{
    uint64_t bits;
    memcpy(&bits, &real, 8);
    int exponent = (int)((bits >> 52) & 0x7ff);
    if (real <= 0 || exponent == 0 || exponent == 0x7ff) {      /* zero, tiny or not a number */
        *multiplier = 0;
        *shift = 0;
        return;
    }
    uint64_t mantissa = (bits & (((uint64_t)1 << 52) - 1)) | ((uint64_t)1 << 52);  /* real = mantissa * 2^(exponent-1075) */
    int64_t q = (int64_t)((mantissa + ((uint64_t)1 << 21)) >> 22);                 /* round(fraction * 2^31) */
    *shift = exponent - 1022;
    if (q == ((int64_t)1 << 31)) {
        q /= 2;
        ++*shift;
    }
    if (*shift < -31) {
        *shift = 0;
        q = 0;
    }
    *multiplier = (int32_t)q;
}

static int32_t round_float(float x)             /* halves away from zero */
{
    return x >= 0 ? (int32_t)(x + 0.5f) : -(int32_t)(-x + 0.5f);
}

static double nn_exp(double x)
{
    if (x < -700)
        return 0;
    const double ln2 = 0.6931471805599453;
    int k = (int)(x / ln2 + (x < 0 ? -0.5 : 0.5));
    double r = x - k * ln2, term = 1, sum = 1;
    for (int i = 1; i <= 17; i++) {
        term *= r / i;
        sum += term;
    }
    uint64_t bits = (uint64_t)(k + 1023) << 52;         /* 2^k */
    double scale;
    memcpy(&scale, &bits, 8);
    return sum * scale;
}

/* The stored values an activation function lets through
 * (CalculateActivationRangeQuantized). */
static void activation_range(const struct tensor *out, int activation, int32_t *lo, int32_t *hi)
{
    int32_t qmin = out->info.type == NN_UINT8 ? 0 : -128, qmax = out->info.type == NN_UINT8 ? 255 : 127;
    float scale = out->info.scale;
    int32_t zero = out->info.zero_point;
    *lo = qmin;
    *hi = qmax;
    if (activation == ACT_RELU || activation == ACT_RELU6) {
        if (zero > *lo) *lo = zero;
    }
    if (activation == ACT_RELU6) {
        int32_t six = zero + round_float(6.0f / scale);
        if (six < *hi) *hi = six;
    }
    if (activation == ACT_RELU_N1_TO_1) {
        int32_t a = zero + round_float(-1.0f / scale), b = zero + round_float(1.0f / scale);
        if (a > *lo) *lo = a;
        if (b < *hi) *hi = b;
    }
}

static float scale_of(const struct tensor *t, unsigned channel)
{
    float f = t->info.scale;
    if (t->nscales > 1 && channel < t->nscales)
        memcpy(&f, t->scales + 4 * channel, 4);
    return f;
}

/* ---- kernels ---- */

#define T(m, n) (&(m)->tensors[n])

/* One convolution kernel for both element types: IN reads an element. */
#define DEFINE_CONV(name, ELEM)                                                                         \
static const char *name(nn_model *m, struct op *o)                                                      \
{                                                                                                       \
    const struct tensor *in = T(m, o->in[0]), *f = T(m, o->in[1]), *out = T(m, o->out);                 \
    const ELEM *id = in->data, *fd = f->data;                                                           \
    ELEM *od = out->data;                                                                               \
    const int ih = in->info.dims[1], iw = in->info.dims[2], ic = in->info.dims[3];                      \
    const int oh = out->info.dims[1], ow = out->info.dims[2], oc = out->info.dims[3];                   \
    const int fh = f->info.dims[1], fw = f->info.dims[2];                                               \
    const int32_t in_off = -in->info.zero_point, f_off = -f->info.zero_point, out_off = out->info.zero_point; \
    for (int b = 0; b < in->info.dims[0]; b++)                                                          \
        for (int y = 0; y < oh; y++)                                                                    \
            for (int x = 0; x < ow; x++)                                                                \
                for (int c = 0; c < oc; c++) {                                                          \
                    int32_t acc = 0;                                                                    \
                    for (int ky = 0; ky < fh; ky++) {                                                   \
                        int sy = y * o->stride_h - o->pad_h + ky * o->dilation_h;                       \
                        if (sy < 0 || sy >= ih)                                                         \
                            continue;                                                                   \
                        for (int kx = 0; kx < fw; kx++) {                                               \
                            int sx = x * o->stride_w - o->pad_w + kx * o->dilation_w;                   \
                            if (sx < 0 || sx >= iw)                                                     \
                                continue;                                                               \
                            const ELEM *ip = id + ((size_t)(b * ih + sy) * iw + sx) * ic;               \
                            const ELEM *fp = fd + ((size_t)(c * fh + ky) * fw + kx) * ic;               \
                            for (int k = 0; k < ic; k++)                                                \
                                acc += (ip[k] + in_off) * (fp[k] + f_off);                              \
                        }                                                                               \
                    }                                                                                   \
                    if (o->bias)                                                                        \
                        acc += o->bias[c];                                                              \
                    acc = multiply(acc, o->multiplier[c], o->shift[c]) + out_off;                       \
                    acc = acc < o->act_min ? o->act_min : acc > o->act_max ? o->act_max : acc;          \
                    *od++ = (ELEM)acc;                                                                  \
                }                                                                                       \
    return 0;                                                                                           \
}
DEFINE_CONV(conv_u8, uint8_t)
DEFINE_CONV(conv_s8, int8_t)

/* Depthwise: the filter is [1, h, w, input channels * multiplier]. */
#define DEFINE_DEPTHWISE(name, ELEM)                                                                    \
static const char *name(nn_model *m, struct op *o)                                                      \
{                                                                                                       \
    const struct tensor *in = T(m, o->in[0]), *f = T(m, o->in[1]), *out = T(m, o->out);                 \
    const ELEM *id = in->data, *fd = f->data;                                                           \
    ELEM *od = out->data;                                                                               \
    const int ih = in->info.dims[1], iw = in->info.dims[2], ic = in->info.dims[3];                      \
    const int oh = out->info.dims[1], ow = out->info.dims[2], oc = out->info.dims[3];                   \
    const int fh = f->info.dims[1], fw = f->info.dims[2], dm = o->depth_multiplier;                     \
    const int32_t in_off = -in->info.zero_point, f_off = -f->info.zero_point, out_off = out->info.zero_point; \
    for (int b = 0; b < in->info.dims[0]; b++)                                                          \
        for (int y = 0; y < oh; y++)                                                                    \
            for (int x = 0; x < ow; x++)                                                                \
                for (int k = 0; k < ic; k++)                                                            \
                    for (int j = 0; j < dm; j++) {                                                      \
                        const int c = k * dm + j;                                                       \
                        int32_t acc = 0;                                                                \
                        for (int ky = 0; ky < fh; ky++) {                                               \
                            int sy = y * o->stride_h - o->pad_h + ky * o->dilation_h;                   \
                            if (sy < 0 || sy >= ih)                                                     \
                                continue;                                                               \
                            for (int kx = 0; kx < fw; kx++) {                                           \
                                int sx = x * o->stride_w - o->pad_w + kx * o->dilation_w;               \
                                if (sx < 0 || sx >= iw)                                                 \
                                    continue;                                                           \
                                acc += (id[((size_t)(b * ih + sy) * iw + sx) * ic + k] + in_off) *      \
                                       (fd[((size_t)ky * fw + kx) * oc + c] + f_off);                   \
                            }                                                                           \
                        }                                                                               \
                        if (o->bias)                                                                    \
                            acc += o->bias[c];                                                          \
                        acc = multiply(acc, o->multiplier[c], o->shift[c]) + out_off;                   \
                        acc = acc < o->act_min ? o->act_min : acc > o->act_max ? o->act_max : acc;      \
                        od[((size_t)(b * oh + y) * ow + x) * oc + c] = (ELEM)acc;                       \
                    }                                                                                   \
    return 0;                                                                                           \
}
DEFINE_DEPTHWISE(depthwise_u8, uint8_t)
DEFINE_DEPTHWISE(depthwise_s8, int8_t)

/* The mean over a window, of the elements inside the picture. */
#define DEFINE_AVERAGE_POOL(name, ELEM, SIGNED)                                                         \
static const char *name(nn_model *m, struct op *o)                                                      \
{                                                                                                       \
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);                                      \
    const ELEM *id = in->data;                                                                          \
    ELEM *od = out->data;                                                                               \
    const int ih = in->info.dims[1], iw = in->info.dims[2], ch = in->info.dims[3];                      \
    const int oh = out->info.dims[1], ow = out->info.dims[2];                                           \
    for (int b = 0; b < in->info.dims[0]; b++)                                                          \
        for (int y = 0; y < oh; y++)                                                                    \
            for (int x = 0; x < ow; x++)                                                                \
                for (int c = 0; c < ch; c++) {                                                          \
                    int32_t acc = 0, count = 0;                                                         \
                    for (int ky = 0; ky < o->filter_h; ky++) {                                          \
                        int sy = y * o->stride_h - o->pad_h + ky;                                       \
                        if (sy < 0 || sy >= ih)                                                         \
                            continue;                                                                   \
                        for (int kx = 0; kx < o->filter_w; kx++) {                                      \
                            int sx = x * o->stride_w - o->pad_w + kx;                                   \
                            if (sx < 0 || sx >= iw)                                                     \
                                continue;                                                               \
                            acc += id[((size_t)(b * ih + sy) * iw + sx) * ch + c];                      \
                            count++;                                                                    \
                        }                                                                               \
                    }                                                                                   \
                    if (!count)                                                                         \
                        return "an average over no elements";                                           \
                    acc = (SIGNED) && acc < 0 ? (acc - count / 2) / count : (acc + count / 2) / count;  \
                    acc = acc < o->act_min ? o->act_min : acc > o->act_max ? o->act_max : acc;          \
                    *od++ = (ELEM)acc;                                                                  \
                }                                                                                       \
    return 0;                                                                                           \
}
DEFINE_AVERAGE_POOL(average_pool_u8, uint8_t, 0)
DEFINE_AVERAGE_POOL(average_pool_s8, int8_t, 1)

/* Both inputs are brought to one scale, 2^20 times finer, added, and
 * brought to the output's (TFLite: add.cc and reference/add.h). */
#define DEFINE_ADD(name, ELEM)                                                                          \
static const char *name(nn_model *m, struct op *o)                                                      \
{                                                                                                       \
    const struct tensor *a = T(m, o->in[0]), *b = T(m, o->in[1]), *out = T(m, o->out);                  \
    const ELEM *ad = a->data, *bd = b->data;                                                            \
    ELEM *od = out->data;                                                                               \
    for (size_t i = 0; i < out->info.bytes; i++) {                                                      \
        int32_t x = multiply((ad[i] - a->info.zero_point) * (1 << 20), o->in_mult[0], o->in_shift[0]);  \
        int32_t y = multiply((bd[i] - b->info.zero_point) * (1 << 20), o->in_mult[1], o->in_shift[1]);  \
        int32_t r = multiply(x + y, o->out_mult, o->out_shift) + out->info.zero_point;                  \
        od[i] = (ELEM)(r < o->act_min ? o->act_min : r > o->act_max ? o->act_max : r);                  \
    }                                                                                                   \
    return 0;                                                                                           \
}
DEFINE_ADD(add_u8, uint8_t)
DEFINE_ADD(add_s8, int8_t)

static const char *copy(nn_model *m, struct op *o)      /* RESHAPE, SQUEEZE: the same bytes */
{
    memcpy(T(m, o->out)->data, T(m, o->in[0])->data, T(m, o->out)->info.bytes);
    return 0;
}

/* Softmax over the last dimension, as TFLite's default kernel does it for
 * uint8: a table of exp() for every stored value, sums in float. */
static const char *softmax_u8(nn_model *m, struct op *o)
{
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);
    const uint8_t *id = in->data;
    uint8_t *od = out->data;
    const int depth = in->info.dims[in->info.ndims - 1];
    const size_t rows = in->info.bytes / (size_t)depth;
    for (size_t r = 0; r < rows; r++, id += depth, od += depth) {
        uint8_t max = 0;
        for (int i = 0; i < depth; i++)
            if (id[i] > max) max = id[i];
        const float *table = o->table + (255 - max);
        float sum = 0;
        for (int i = 0; i < depth; i++)
            sum += table[id[i]];
        const float inverse = 1.0f / (sum * out->info.scale);
        for (int i = 0; i < depth; i++) {
            int32_t v = (int32_t)(table[id[i]] * inverse + 0.5f) + out->info.zero_point;
            od[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
        }
    }
    return 0;
}

/* CONCATENATION along one axis. Inputs whose scale or zero point differs
 * from the output's are rescaled, in float as TFLite's kernel does. */
static const char *concat_u8(nn_model *m, struct op *o)
{
    const struct tensor *out = T(m, o->out);
    size_t outer = 1;
    for (int d = 0; d < o->axis; d++)
        outer *= (size_t)out->info.dims[d];
    uint8_t *od = out->data;
    for (size_t k = 0; k < outer; k++)
        for (unsigned i = 0; i < o->nins; i++) {
            const struct tensor *in = T(m, o->ins[i]);
            size_t n = in->info.bytes / outer;
            const uint8_t *id = (const uint8_t *)in->data + k * n;
            if (in->info.scale == out->info.scale && in->info.zero_point == out->info.zero_point) {
                memcpy(od, id, n);
            } else {
                const float scale = in->info.scale / out->info.scale;
                const float bias = -(float)in->info.zero_point * scale;
                for (size_t j = 0; j < n; j++) {
                    int32_t v = round_float((float)id[j] * scale + bias) + out->info.zero_point;
                    od[j] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
                }
            }
            od += n;
        }
    return 0;
}

static const char *lookup_u8(nn_model *m, struct op *o)         /* LOGISTIC */
{
    const struct tensor *in = T(m, o->in[0]);
    const uint8_t *id = in->data;
    uint8_t *od = T(m, o->out)->data;
    for (size_t i = 0; i < in->info.bytes; i++)
        od[i] = o->lut[id[i]];
    return 0;
}

/* ---- detection post-processing ----
 *
 * The last step of SSD models, a custom operation in the file
 * ("TFLite_Detection_PostProcess"): the network gives, for each of its
 * fixed "anchor" boxes, four numbers that move and resize the anchor and a
 * score for every class. This turns them into boxes, picks for each box
 * its best class, and keeps the best boxes that do not overlap one already
 * kept by more than a threshold (TFLite's "fast" non-maximum suppression,
 * the default). Outputs, all float: boxes [ymin, xmin, ymax, xmax] as
 * fractions of the picture, class numbers (0 is the first real class),
 * scores, and how many there are.
 */
static float real_value(const struct tensor *t, size_t i)
{
    if (t->info.type == NN_FLOAT32) {
        float v;
        memcpy(&v, (const uint8_t *)t->data + 4 * i, 4);
        return v;
    }
    return t->info.scale * (float)((int)((const uint8_t *)t->data)[i] - t->info.zero_point);
}

static const char *detection_postprocess(nn_model *m, struct op *o)
{
    const struct tensor *boxes = T(m, o->in[0]), *scores = T(m, o->in[1]), *anchors = T(m, o->in[2]);
    const struct detect_options *opt = &o->det;
    const int n = boxes->info.dims[1], with_background = scores->info.dims[2];
    const int offset = with_background - opt->num_classes;
    float *best = malloc(sizeof(float) * (size_t)n * 5);
    int *cls = malloc(sizeof(int) * (size_t)n * 2);
    if (!best || !cls) {
        free(best), free(cls);
        return "out of memory";
    }
    float *box = best + n;                      /* four numbers for each */
    int *order = cls + n, kept = 0;
    for (int i = 0; i < n; i++) {
        float top = -1;
        int which = 0;
        for (int c = 0; c < opt->num_classes; c++) {
            float v = real_value(scores, (size_t)i * (size_t)with_background + (size_t)(c + offset));
            if (v > top)
                top = v, which = c;
        }
        best[i] = top;
        cls[i] = which;
        if (top >= opt->score_threshold)
            order[kept++] = i;
    }
    for (int i = 1; i < kept; i++) {            /* best first; equal scores stay in their order */
        int v = order[i], j = i;
        for (; j > 0 && best[order[j - 1]] < best[v]; j--)
            order[j] = order[j - 1];
        order[j] = v;
    }
    for (int k = 0; k < kept; k++) {
        const int i = order[k];
        const float ay = real_value(anchors, 4 * (size_t)i), ax = real_value(anchors, 4 * (size_t)i + 1);
        const float ah = real_value(anchors, 4 * (size_t)i + 2), aw = real_value(anchors, 4 * (size_t)i + 3);
        const float yc = real_value(boxes, 4 * (size_t)i) / opt->y_scale * ah + ay;
        const float xc = real_value(boxes, 4 * (size_t)i + 1) / opt->x_scale * aw + ax;
        const float hh = 0.5f * (float)nn_exp(real_value(boxes, 4 * (size_t)i + 2) / opt->h_scale) * ah;
        const float hw = 0.5f * (float)nn_exp(real_value(boxes, 4 * (size_t)i + 3) / opt->w_scale) * aw;
        box[4 * i] = yc - hh, box[4 * i + 1] = xc - hw, box[4 * i + 2] = yc + hh, box[4 * i + 3] = xc + hw;
    }
    float *ob = T(m, o->outs[0])->data, *oc = T(m, o->outs[1])->data, *os = T(m, o->outs[2])->data;
    int limit = opt->max_detections, found = 0;
    if ((size_t)limit * 16 > T(m, o->outs[0])->info.bytes)
        limit = (int)(T(m, o->outs[0])->info.bytes / 16);
    memset(ob, 0, T(m, o->outs[0])->info.bytes);
    memset(oc, 0, T(m, o->outs[1])->info.bytes);
    memset(os, 0, T(m, o->outs[2])->info.bytes);
    for (int k = 0; k < kept && found < limit; k++) {
        const int i = order[k];
        if (i < 0)
            continue;                           /* overlaps one that was kept */
        memcpy(ob + 4 * found, box + 4 * i, 16);
        oc[found] = (float)cls[i];
        os[found] = best[i];
        found++;
        const float *a = box + 4 * i;
        const float area_a = (a[2] - a[0]) * (a[3] - a[1]);
        for (int l = k + 1; l < kept; l++) {
            if (order[l] < 0)
                continue;
            const float *b = box + 4 * order[l];
            const float area_b = (b[2] - b[0]) * (b[3] - b[1]);
            const float y0 = a[0] > b[0] ? a[0] : b[0], x0 = a[1] > b[1] ? a[1] : b[1];
            const float y1 = a[2] < b[2] ? a[2] : b[2], x1 = a[3] < b[3] ? a[3] : b[3];
            const float both = (y1 > y0 ? y1 - y0 : 0) * (x1 > x0 ? x1 - x0 : 0);
            if (area_a > 0 && area_b > 0 && both / (area_a + area_b - both) > opt->iou_threshold)
                order[l] = -1;
        }
    }
    *(float *)T(m, o->outs[3])->data = (float)found;
    free(best), free(cls);
    return 0;
}

/* ---- from the file to something that can run ---- */

static int quantised(const struct tensor *t)
{
    return (t->info.type == NN_UINT8 || t->info.type == NN_INT8) && t->info.scale > 0;
}

static void same_padding(int in, int out, int stride, int filter, int dilation, int padding, int *before)
{
    int total = (out - 1) * stride + (filter - 1) * dilation + 1 - in;
    *before = padding == PAD_SAME && total > 0 ? total / 2 : 0;
}

/* The padding after the last row or column, for delegates (the kernels
 * here find it by testing coordinates). */
static int padding_after(int in, int out, int stride, int filter, int dilation, int before)
{
    int total = (out - 1) * stride + (filter - 1) * dilation + 1 - in;
    return total > before ? total - before : 0;
}

static const char *prepare_conv(nn_model *m, struct op *o, uint32_t options, int depthwise)
{
    const struct tensor *in = T(m, o->in[0]), *f = T(m, o->in[1]), *out = T(m, o->out);
    if (o->in[1] < 0 || in->info.ndims != 4 || f->info.ndims != 4 || out->info.ndims != 4)
        return "its tensors are not four-dimensional";
    if (!f->data || f->owned)
        return "its filter is not a constant";
    if (!quantised(in) || !quantised(out) || !quantised(f) || in->info.type != out->info.type ||
        f->info.type != in->info.type)
        return "its tensors are not uint8 or int8 with a scale (float models are not provided)";

    int padding = (int)field_u8(m, options, 0, PAD_SAME), activation;
    o->stride_w = (int)field_u32(m, options, 1, 1);
    o->stride_h = (int)field_u32(m, options, 2, 1);
    if (depthwise) {
        o->depth_multiplier = (int)field_u32(m, options, 3, 1);
        activation = (int)field_u8(m, options, 4, ACT_NONE);
        o->dilation_w = (int)field_u32(m, options, 5, 1);
        o->dilation_h = (int)field_u32(m, options, 6, 1);
    } else {
        activation = (int)field_u8(m, options, 3, ACT_NONE);
        o->dilation_w = (int)field_u32(m, options, 4, 1);
        o->dilation_h = (int)field_u32(m, options, 5, 1);
    }
    const int oc = out->info.dims[3], ic = in->info.dims[3];
    if (o->stride_w < 1 || o->stride_h < 1 || o->dilation_w < 1 || o->dilation_h < 1)
        return "a stride or dilation below 1";
    if (depthwise ? (o->depth_multiplier < 1 || f->info.dims[3] != oc || oc != ic * o->depth_multiplier)
                  : (f->info.dims[0] != oc || f->info.dims[3] != ic))
        return "its filter does not fit its input and output";
    if (f->nscales > 1 && f->nscales != (unsigned)oc)
        return "its filter has scales for another number of channels";
    if (f->nscales > 1 && f->info.zero_point)
        return "a filter with a scale for each channel and a zero point";
    same_padding(in->info.dims[1], out->info.dims[1], o->stride_h, f->info.dims[1], o->dilation_h, padding, &o->pad_h);
    same_padding(in->info.dims[2], out->info.dims[2], o->stride_w, f->info.dims[2], o->dilation_w, padding, &o->pad_w);
    activation_range(out, activation, &o->act_min, &o->act_max);
    o->activation = activation;
    o->filter_h = f->info.dims[1], o->filter_w = f->info.dims[2];
    o->pad_h_after = padding_after(in->info.dims[1], out->info.dims[1], o->stride_h, o->filter_h, o->dilation_h, o->pad_h);
    o->pad_w_after = padding_after(in->info.dims[2], out->info.dims[2], o->stride_w, o->filter_w, o->dilation_w, o->pad_w);

    o->multiplier = malloc(sizeof(int32_t) * (size_t)oc);
    o->shift = malloc(sizeof(int) * (size_t)oc);
    if (!o->multiplier || !o->shift)
        return "out of memory";
    for (int c = 0; c < oc; c++) {
        double real;
        if (in->info.type == NN_UINT8) {        /* the product as a float first: as TFLite does for uint8 */
            float product = in->info.scale * f->info.scale;
            real = (double)product / (double)out->info.scale;
        } else {
            real = (double)in->info.scale * (double)scale_of(f, (unsigned)c) / (double)out->info.scale;
        }
        quantize_multiplier(real, &o->multiplier[c], &o->shift[c]);
    }
    if (o->in[2] >= 0) {
        const struct tensor *bias = T(m, o->in[2]);
        if (bias->info.type != NN_INT32 || !bias->data || bias->info.bytes != 4 * (size_t)oc)
            return "its bias is not a constant int32 for each output channel";
        o->bias = malloc(4 * (size_t)oc);
        if (!o->bias)
            return "out of memory";
        memcpy(o->bias, bias->data, 4 * (size_t)oc);    /* the file does not promise alignment */
    }
    o->run = depthwise ? (in->info.type == NN_UINT8 ? depthwise_u8 : depthwise_s8)
                       : (in->info.type == NN_UINT8 ? conv_u8 : conv_s8);
    return 0;
}

static const char *prepare_pool(nn_model *m, struct op *o, uint32_t options)
{
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);
    if (in->info.ndims != 4 || out->info.ndims != 4 || in->info.type != out->info.type ||
        (in->info.type != NN_UINT8 && in->info.type != NN_INT8))
        return "its tensors are not four-dimensional uint8 or int8";
    int padding = (int)field_u8(m, options, 0, PAD_SAME);
    o->stride_w = (int)field_u32(m, options, 1, 1);
    o->stride_h = (int)field_u32(m, options, 2, 1);
    o->filter_w = (int)field_u32(m, options, 3, 1);
    o->filter_h = (int)field_u32(m, options, 4, 1);
    if (o->stride_w < 1 || o->stride_h < 1 || o->filter_w < 1 || o->filter_h < 1)
        return "a stride or window below 1";
    same_padding(in->info.dims[1], out->info.dims[1], o->stride_h, o->filter_h, 1, padding, &o->pad_h);
    same_padding(in->info.dims[2], out->info.dims[2], o->stride_w, o->filter_w, 1, padding, &o->pad_w);
    o->activation = (int)field_u8(m, options, 5, ACT_NONE);
    activation_range(out, o->activation, &o->act_min, &o->act_max);
    o->dilation_w = o->dilation_h = 1;
    o->pad_h_after = padding_after(in->info.dims[1], out->info.dims[1], o->stride_h, o->filter_h, 1, o->pad_h);
    o->pad_w_after = padding_after(in->info.dims[2], out->info.dims[2], o->stride_w, o->filter_w, 1, o->pad_w);
    o->run = in->info.type == NN_UINT8 ? average_pool_u8 : average_pool_s8;
    return 0;
}

static const char *prepare_add(nn_model *m, struct op *o, uint32_t options)
{
    const struct tensor *a = T(m, o->in[0]), *b = T(m, o->in[1]), *out = T(m, o->out);
    if (o->in[1] < 0 || !quantised(a) || !quantised(b) || !quantised(out) || a->info.type != out->info.type ||
        b->info.type != out->info.type)
        return "its tensors are not uint8 or int8 with a scale";
    if (a->info.bytes != out->info.bytes || b->info.bytes != out->info.bytes)
        return "inputs of different shapes (broadcasting is not provided)";
    double twice_max = 2 * (double)(a->info.scale > b->info.scale ? a->info.scale : b->info.scale);
    quantize_multiplier((double)a->info.scale / twice_max, &o->in_mult[0], &o->in_shift[0]);
    quantize_multiplier((double)b->info.scale / twice_max, &o->in_mult[1], &o->in_shift[1]);
    quantize_multiplier(twice_max / ((double)(1 << 20) * (double)out->info.scale), &o->out_mult, &o->out_shift);
    o->activation = (int)field_u8(m, options, 0, ACT_NONE);
    activation_range(out, o->activation, &o->act_min, &o->act_max);
    o->run = out->info.type == NN_UINT8 ? add_u8 : add_s8;
    return 0;
}

static const char *prepare_softmax(nn_model *m, struct op *o, uint32_t options)
{
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);
    if (in->info.type != NN_UINT8 || out->info.type != NN_UINT8 || !quantised(in) || !quantised(out) ||
        in->info.bytes != out->info.bytes || in->info.ndims < 1)
        return "softmax is provided for uint8 only";
    const float scale = -in->info.scale * field_float(m, options, 0, 0);
    o->table = malloc(sizeof(float) * 511);     /* read from an offset of up to 255 */
    if (!o->table)
        return "out of memory";
    memset(o->table, 0, sizeof(float) * 511);
    for (int v = 0; v <= 255; v++)
        o->table[255 - v] = (float)nn_exp((double)(scale * (float)v));
    o->run = softmax_u8;
    return 0;
}

static size_t element_size(int type)
{
    return type == NN_UINT8 || type == NN_INT8 || type == NN_BOOL ? 1 : type == NN_INT32 || type == NN_FLOAT32 ? 4 :
           type == NN_INT64 ? 8 : 0;
}
#define element_size_of(t) element_size((t)->info.type)

static const char *prepare_concat(nn_model *m, struct op *o, uint32_t options)
{
    const struct tensor *out = T(m, o->out);
    int axis = (int)field_u32(m, options, 0, 0);
    if (axis < 0)
        axis += out->info.ndims;
    if (axis < 0 || axis >= out->info.ndims || out->info.type != NN_UINT8 || field_u8(m, options, 1, 0))
        return "concatenation is provided for uint8 without an activation function only";
    size_t outer = 1, total = 0;
    for (int d = 0; d < axis; d++)
        outer *= (size_t)out->info.dims[d];
    for (unsigned i = 0; i < o->nins; i++) {
        const struct tensor *in = T(m, o->ins[i]);
        if (in->info.type != NN_UINT8 || in->info.ndims != out->info.ndims || in->info.bytes % outer)
            return "concatenation of tensors that do not fit together";
        for (int d = 0; d < axis; d++)
            if (in->info.dims[d] != out->info.dims[d])
                return "concatenation of tensors that do not fit together";
        total += in->info.bytes;
    }
    if (total != out->info.bytes)
        return "concatenation of tensors that do not fill the output";
    o->axis = axis;
    o->run = concat_u8;
    return 0;
}

/* The logistic function 1 / (1 + exp(-x)) for every stored value. */
static const char *prepare_logistic(nn_model *m, struct op *o)
{
    const struct tensor *in = T(m, o->in[0]), *out = T(m, o->out);
    if (in->info.type != NN_UINT8 || out->info.type != NN_UINT8 || !quantised(in) || !quantised(out) ||
        in->info.bytes != out->info.bytes)
        return "logistic is provided for uint8 only";
    o->lut = malloc(256);
    if (!o->lut)
        return "out of memory";
    for (int v = 0; v < 256; v++) {
        const double x = (double)in->info.scale * (v - in->info.zero_point);
        const float y = (float)(1.0 / (1.0 + nn_exp(-x)));
        int32_t q = round_float(y / out->info.scale) + out->info.zero_point;
        o->lut[v] = (uint8_t)(q < 0 ? 0 : q > 255 ? 255 : q);
    }
    o->run = lookup_u8;
    return 0;
}

/* The options of a custom operation are a FlexBuffers map. This reads one
 * number from it by name; enough for maps of numbers, which these are. */
static int flex_number(nn_model *m, uint32_t at, uint32_t len, const char *key, double *value)
{
    if (len < 3 || (uint64_t)at + len > m->size)
        return 0;
    const uint8_t *b = m->file + at;
    const unsigned root_width = b[len - 1], root_type = b[len - 2];
    if ((root_type >> 2) != 9 || root_width > 8 || len < 2 + root_width)        /* not a map */
        return 0;
    #define FLEX_U(pos, w) ((w) == 1 ? b[pos] : (w) == 2 ? (uint64_t)(b[pos] | b[(pos) + 1] << 8) : \
                            (w) == 4 ? (uint64_t)rd(m, at + (pos), 4) : \
                            (uint64_t)rd(m, at + (pos), 4) | (uint64_t)rd(m, at + (pos) + 4, 4) << 32)
    const uint32_t root = len - 2 - root_width;
    const unsigned w = 1u << (root_type & 3);                   /* of the map's values */
    const uint64_t back = FLEX_U(root, root_width);
    if (back > root || root - back < 3 * w)
        return 0;
    const uint32_t values = root - (uint32_t)back;
    const uint64_t count = FLEX_U(values - w, w), key_width = FLEX_U(values - 2 * w, w);
    const uint64_t keys_back = FLEX_U(values - 3 * w, w);
    if (keys_back > values - 3 * w || count > 64 || key_width > 8 || (uint64_t)values + count * (w + 1) > len)
        return 0;
    const uint32_t keys = values - 3 * w - (uint32_t)keys_back;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t slot = keys + i * (uint32_t)key_width;
        if ((uint64_t)slot + key_width > len)
            return 0;
        const uint64_t name_back = FLEX_U(slot, key_width);
        if (name_back > slot)
            return 0;
        const char *name = (const char *)b + slot - name_back;
        size_t n = strlen(key);
        if ((uint64_t)(slot - name_back) + n >= len || memcmp(name, key, n + 1))
            continue;
        const unsigned type = b[values + count * w + i] >> 2;
        const uint32_t pos = values + i * w;
        if (type == 1 || type == 2 || type == 26) {             /* int, uint, bool */
            uint64_t v = FLEX_U(pos, w);
            *value = type == 1 ? (double)(int64_t)(w == 1 ? (uint64_t)(int8_t)v : w == 2 ? (uint64_t)(int16_t)v :
                                                   w == 4 ? (uint64_t)(int32_t)v : v) : (double)v;
            return 1;
        }
        if (type == 3 && w == 4) {                              /* float */
            float f;
            memcpy(&f, b + pos, 4);
            *value = f;
            return 1;
        }
        if (type == 3 && w == 8) {
            memcpy(value, b + pos, 8);
            return 1;
        }
        return 0;
    }
    #undef FLEX_U
    return 0;
}

static const char *prepare_detection(nn_model *m, struct op *o, uint32_t table)
{
    uint32_t at, len = vector(m, table, 6, &at);                /* custom_options */
    static const struct { const char *key; int field; double otherwise; } keys[] = {
        { "max_detections", 0, 10 }, { "num_classes", 1, 90 }, { "nms_score_threshold", 2, 0 },
        { "nms_iou_threshold", 3, 0.6 }, { "y_scale", 4, 10 }, { "x_scale", 5, 10 }, { "h_scale", 6, 5 },
        { "w_scale", 7, 5 },
    };
    double v[8], regular = 0;
    for (unsigned i = 0; i < 8; i++)
        if (!flex_number(m, at, len, keys[i].key, &v[i]))
            v[i] = keys[i].otherwise;
    flex_number(m, at, len, "use_regular_nms", &regular);
    o->det = (struct detect_options){ (int)v[0], (int)v[1], (float)v[2], (float)v[3], (float)v[4], (float)v[5],
                                      (float)v[6], (float)v[7] };
    if (o->in[1] < 0 || o->in[2] < 0 || o->outs[3] < 0 || !T(m, o->in[1])->data || !T(m, o->in[2])->data)
        return "detection post-processing without its three inputs and four outputs";
    const struct tensor *boxes = T(m, o->in[0]), *scores = T(m, o->in[1]), *anchors = T(m, o->in[2]);
    if (boxes->info.ndims != 3 || scores->info.ndims != 3 || boxes->info.dims[2] != 4 ||
        boxes->info.dims[1] != scores->info.dims[1] || anchors->info.bytes / element_size_of(anchors) !=
        (size_t)boxes->info.dims[1] * 4 || boxes->info.type != NN_UINT8 || scores->info.type != NN_UINT8 ||
        (anchors->info.type != NN_UINT8 && anchors->info.type != NN_FLOAT32) ||
        o->det.num_classes < 1 || o->det.num_classes > scores->info.dims[2] || o->det.max_detections < 1)
        return "detection post-processing of tensors that do not fit together";
    if (regular != 0)
        return "detection post-processing with the regular (per class) suppression is not provided";
    /* The file often leaves the outputs' sizes open: they follow from max_detections. */
    for (int k = 0; k < 4; k++) {
        struct tensor *t = T(m, o->outs[k]);
        const int n = o->det.max_detections;
        if (t->info.type != NN_FLOAT32)
            return "detection post-processing with outputs that are not float";
        free(t->data);
        t->info.ndims = k == 0 ? 3 : k == 3 ? 1 : 2;
        t->info.dims[0] = 1;
        t->info.dims[1] = k == 3 ? 0 : n;
        t->info.dims[2] = k == 0 ? 4 : 0;
        t->info.bytes = 4u * (size_t)(k == 3 ? 1 : n) * (k == 0 ? 4u : 1u);
        t->data = calloc(1, t->info.bytes);
        if (!t->data)
            return "out of memory";
    }
    o->run = detection_postprocess;
    return 0;
}

#include "nn_float.h"

static const char *op_name(int code)
{
    for (unsigned i = 0; i < sizeof(op_names) / sizeof(op_names[0]); i++)
        if (op_names[i].code == code)
            return op_names[i].name;
    return "an operation without a name here";
}



static const char *read_tensors(nn_model *m, uint32_t graph, uint32_t buffers, uint32_t nbuffers)
{
    uint32_t first, n = vector(m, graph, 0, &first);
    if (!n || n > 100000)
        return "the model has no tensors";
    m->tensors = calloc(n, sizeof(struct tensor));
    if (!m->tensors)
        return "out of memory";
    m->ntensors = n;
    for (uint32_t i = 0; i < n; i++) {
        struct tensor *t = &m->tensors[i];
        uint32_t table = follow(m, first + 4 * i), at;
        uint32_t ndims = vector(m, table, 0, &at);
        size_t elements = 1;
        if (ndims > 4)
            return fail(m, "tensor", "more than four dimensions", (int)i);
        t->info.ndims = (int)ndims;
        for (uint32_t d = 0; d < ndims; d++) {
            int v = (int)rd(m, at + 4 * d, 4);
            if (v < 1 || v > (1 << 24) || elements * (size_t)v > ((size_t)1 << 30))
                return fail(m, "tensor", "a dimension that is not known in the file, or too large", (int)i);
            t->info.dims[d] = v;
            elements *= (size_t)v;
        }
        t->info.type = (int)field_u8(m, table, 1, NN_FLOAT32);
        t->info.bytes = elements * element_size(t->info.type);
        uint32_t name = follow(m, field(m, table, 3));
        t->info.name = "";
        if (name) {                             /* strings end in a zero byte, inside the file */
            uint32_t len = rd(m, name, 4);
            if ((uint64_t)name + 4 + len < m->size && m->file[name + 4 + len] == 0)
                t->info.name = (const char *)m->file + name + 4;
        }
        uint32_t quant = follow(m, field(m, table, 4));
        uint32_t nscales = vector(m, quant, 2, &at);
        if (nscales && (uint64_t)at + 4 * (uint64_t)nscales <= m->size) {
            t->nscales = nscales;
            t->scales = m->file + at;
            memcpy(&t->info.scale, t->scales, 4);
        }
        uint32_t nzeros = vector(m, quant, 3, &at);
        if (nzeros)
            t->info.zero_point = (int)rd(m, at, 4);     /* the low half of an int64 */

        uint32_t buffer = field_u32(m, table, 2, 0);
        if (buffer >= nbuffers)
            return fail(m, "tensor", "names a buffer the file does not have", (int)i);
        uint32_t btable = follow(m, buffers + 4 * buffer);
        if (field(m, btable, 1) || field(m, btable, 2))
            return "the model keeps its weights outside the tables (a file over 2 GiB): not provided";
        uint32_t len = vector(m, btable, 0, &at);
        if (len) {
            if (!t->info.bytes || len < t->info.bytes || (uint64_t)at + len > m->size)
                return fail(m, "tensor", "its constant data is cut short", (int)i);
            t->data = (void *)(m->file + at);
        }
    }
    return 0;
}

static const char *read_operations(nn_model *m, uint32_t model, uint32_t graph)
{
    uint32_t codes, ncodes = vector(m, model, 1, &codes);
    uint32_t first, n = vector(m, graph, 3, &first);
    if (!n || n > 100000)
        return "the model has no operations";
    m->ops = calloc(n, sizeof(struct op));
    if (!m->ops)
        return "out of memory";
    m->nops = n;
    for (uint32_t i = 0; i < n; i++) {
        struct op *o = &m->ops[i];
        uint32_t table = follow(m, first + 4 * i), at;
        uint32_t index = field_u32(m, table, 0, 0);
        if (index >= ncodes)
            return fail(m, "operation", "names a kind the file does not list", (int)i);
        uint32_t code = follow(m, codes + 4 * index);
        int old = (int8_t)field_u8(m, code, 0, 0), newer = (int)field_u32(m, code, 3, 0);
        o->code = newer > old ? newer : old;
        o->name = op_name(o->code);
        o->in[0] = o->in[1] = o->in[2] = o->out = -1;

        o->outs[0] = o->outs[1] = o->outs[2] = o->outs[3] = -1;
        int detection = 0;
        if (o->code == OP_CUSTOM) {                     /* custom operations go by name */
            uint32_t name = follow(m, field(m, code, 1));
            static const char want[] = "TFLite_Detection_PostProcess";
            detection = name && rd(m, name, 4) == sizeof(want) - 1 && (uint64_t)name + 4 + sizeof(want) <= m->size &&
                        !memcmp(m->file + name + 4, want, sizeof(want) - 1);
            if (detection)
                o->name = "DETECTION_POSTPROCESS";
        }

        uint32_t nin = vector(m, table, 1, &at);
        if (nin > 64)
            return fail(m, "operation", "more than 64 inputs", (int)i);
        o->ins = malloc(sizeof(int) * (nin ? nin : 1));
        if (!o->ins)
            return "out of memory";
        o->nins = nin;
        for (uint32_t k = 0; k < nin; k++) {
            int t = (int)rd(m, at + 4 * k, 4);
            if (t >= (int)m->ntensors || t < -1 || (o->code == OP_CONCATENATION && (t < 0 || !T(m, t)->data)))
                return fail(m, "operation", "names a tensor the file does not have, or that nothing has written",
                            (int)i);
            if (k < 3)
                o->in[k] = t;
            o->ins[k] = t;
        }
        uint32_t nout = vector(m, table, 2, &at);
        if (nout)
            o->out = (int)rd(m, at, 4);
        if (o->in[0] < 0 || o->out < 0 || o->out >= (int)m->ntensors || nout != (detection ? 4u : o->code == OP_TOPK_V2 ? 2u : 1u))
            return fail(m, "operation", "not one output and at least one input", (int)i);
        for (uint32_t k = 0; k < nout; k++) {
            int t = (int)rd(m, at + 4 * k, 4);
            if (t < 0 || t >= (int)m->ntensors)
                return fail(m, "operation", "names a tensor the file does not have", (int)i);
            struct tensor *out = T(m, t);
            o->outs[k] = t;
            if (out->data)
                return fail(m, "operation", "writes to a constant", (int)i);
            if (!out->info.bytes)
                return fail(m, "operation", "an output of a data type not provided", (int)i);
            out->data = m->lean ? &pending : calloc(1, out->info.bytes);
            out->owned = 1;
            if (!out->data)
                return "out of memory";
        }
        struct tensor *out = T(m, o->out);
        if (!T(m, o->in[0])->data)
            return fail(m, "operation", "reads a tensor nothing has written", (int)i);

        uint32_t options = follow(m, field(m, table, 4));
        const int floats = T(m, o->in[0])->info.type == NN_FLOAT32;
        const char *bad;
        switch (o->code) {
        case OP_CONV_2D:
        case OP_DEPTHWISE_CONV_2D:
            bad = floats ? prepare_conv_f(m, o, options, o->code == OP_DEPTHWISE_CONV_2D)
                         : prepare_conv(m, o, options, o->code == OP_DEPTHWISE_CONV_2D);
            break;
        case OP_AVERAGE_POOL_2D:    bad = prepare_pool(m, o, options); break;
        case OP_ADD:
            bad = quantised(T(m, o->in[0])) ? prepare_add(m, o, options) : prepare_binary(m, o, options);
            break;
        case OP_SUB: case OP_MUL: case OP_FLOOR_MOD: case OP_LESS:
            bad = prepare_binary(m, o, options);
            break;
        case OP_SOFTMAX:
            bad = floats ? prepare_softmax_f(m, o, options) : prepare_softmax(m, o, options);
            break;
        case OP_CONCATENATION:
            bad = out->info.type == NN_UINT8 ? prepare_concat(m, o, options) : prepare_concat_any(m, o, options);
            break;
        case OP_LOGISTIC:
            bad = floats ? prepare_same_f(m, o, logistic_f, "logistic with a float32 input needs a float32 output")
                         : prepare_logistic(m, o);
            break;
        case OP_MAX_POOL_2D:        bad = prepare_max_pool_f(m, o, options); break;
        case OP_RESIZE_NEAREST_NEIGHBOR: bad = prepare_resize_nearest(m, o, options); break;
        case OP_STRIDED_SLICE:      bad = prepare_strided_slice(m, o, options); break;
        case OP_TRANSPOSE:          bad = prepare_transpose(m, o); break;
        case OP_PAD:                bad = prepare_pad(m, o); break;
        case OP_TILE:               bad = prepare_tile(m, o); break;
        case OP_GATHER:             bad = prepare_gather(m, o, options); break;
        case OP_GATHER_ND:          bad = prepare_gather_nd(m, o); break;
        case OP_BATCH_MATMUL:       bad = prepare_batch_matmul(m, o, options); break;
        case OP_REDUCE_MAX:         bad = prepare_reduce_max(m, o); break;
        case OP_TOPK_V2:            bad = prepare_topk(m, o); break;
        case OP_CAST:               bad = prepare_cast(m, o); break;
        case OP_CUSTOM:
            bad = detection ? prepare_detection(m, o, table) : "this custom operation is not provided";
            break;
        case OP_RESHAPE:
        case OP_SQUEEZE:
            bad = T(m, o->in[0])->info.bytes == out->info.bytes ? 0 : "input and output of different sizes";
            o->run = copy;
            break;
        default:
            bad = "this kind of operation is not provided";
        }
        if (m->bad)
            return "the file is cut short or damaged";
        if (bad) {
            char detail[100];
            size_t len = 0;
            for (const char *s = o->name; *s && len < 40; s++) detail[len++] = *s;
            detail[len++] = ',', detail[len++] = ' ';
            for (const char *s = bad; *s && len < sizeof(detail) - 1; s++) detail[len++] = *s;
            detail[len] = 0;
            return fail(m, "operation", detail, (int)i);
        }
    }
    return 0;
}

static const char *read_ends(nn_model *m, uint32_t graph, unsigned index, int **list, unsigned *count)
{
    uint32_t at, n = vector(m, graph, index, &at);
    if (!n || n > 64)
        return "the model has no inputs or no outputs";
    *list = malloc(sizeof(int) * n);
    if (!*list)
        return "out of memory";
    *count = n;
    for (uint32_t i = 0; i < n; i++) {
        int t = (int)rd(m, at + 4 * i, 4);
        if (t < 0 || t >= (int)m->ntensors)
            return "an input or output names a tensor the file does not have";
        (*list)[i] = t;
        struct tensor *tensor = T(m, t);
        if (index == 1 && !tensor->data) {              /* an input: ours to hold */
            if (!tensor->info.bytes)
                return "an input of a data type not provided";
            tensor->data = calloc(1, tensor->info.bytes);
            tensor->owned = 1;
            if (!tensor->data)
                return "out of memory";
        }
    }
    return 0;
}

/* Lean: memory for what the operations write. A tensor's memory goes back
 * to a pool after the last operation that reads it, and a later tensor
 * takes the smallest piece of the pool that holds it. The model's outputs
 * keep theirs. */
static const char *share_memory(nn_model *m)
{
    struct piece { size_t size; int free; } *pieces = calloc(m->ntensors, sizeof(*pieces));
    int *last = malloc(sizeof(int) * m->ntensors), *piece_of = malloc(sizeof(int) * m->ntensors);
    m->pool = calloc(m->ntensors, sizeof(void *));
    const char *bad = !pieces || !last || !piece_of || !m->pool ? "out of memory" : 0;
    for (unsigned t = 0; !bad && t < m->ntensors; t++)
        last[t] = -1, piece_of[t] = -1;
    for (unsigned i = 0; !bad && i < m->nops; i++)
        for (unsigned k = 0; k < m->ops[i].nins; k++)
            if (m->ops[i].ins[k] >= 0)
                last[m->ops[i].ins[k]] = (int)i;
    for (unsigned i = 0; !bad && i < m->noutputs; i++)
        last[m->outputs[i]] = 0x7fffffff;
    for (unsigned i = 0; !bad && i < m->nops; i++) {
        struct op *o = &m->ops[i];
        for (int k = 0; k < 4 && !bad; k++) {
            const int t = o->outs[k];
            struct tensor *out = t < 0 ? 0 : T(m, t);
            if (!out || out->data != &pending)
                continue;
            if (last[t] == 0x7fffffff) {
                out->data = calloc(1, out->info.bytes);
                bad = out->data ? 0 : "out of memory";
                continue;
            }
            int best = -1;
            for (unsigned j = 0; j < m->npool; j++)
                if (pieces[j].free && pieces[j].size >= out->info.bytes && (best < 0 || pieces[j].size < pieces[best].size))
                    best = (int)j;
            if (best < 0) {
                best = (int)m->npool;
                m->pool[best] = malloc(out->info.bytes);
                if (!m->pool[best]) {
                    bad = "out of memory";
                    break;
                }
                pieces[best].size = out->info.bytes;
                m->npool++;
            }
            pieces[best].free = 0;
            piece_of[t] = best;
            out->data = m->pool[best];
            out->owned = 0;
        }
        for (int k = 0; k < 4 && !bad; k++)                      /* written and never read */
            if (o->outs[k] >= 0 && last[o->outs[k]] < 0 && piece_of[o->outs[k]] >= 0)
                pieces[piece_of[o->outs[k]]].free = 1;
        for (unsigned k = 0; k < o->nins && !bad; k++) {
            const int t = o->ins[k];
            if (t >= 0 && last[t] == (int)i && piece_of[t] >= 0)
                pieces[piece_of[t]].free = 1;
        }
    }
    free(pieces), free(last), free(piece_of);
    return bad;
}

static nn_model *load(const void *data, size_t size, char *error, size_t error_size, int lean)
{
    const char *bad = 0;
    nn_model *m = calloc(1, sizeof(*m));
    if (m)
        m->lean = lean;
    if (error && error_size)
        error[0] = 0;
    if (!m)
        bad = "out of memory";
    else if (size < 16 || size > 0x7fffffff || memcmp((const char *)data + 4, "TFL3", 4))
        bad = "not a TensorFlow Lite model file (no \"TFL3\" at byte 4)";
    if (!bad) {
        m->file = data;
        m->size = size;
        uint32_t model = rd(m, 0, 4), at;
        uint32_t ngraphs = vector(m, model, 2, &at);
        uint32_t graph = ngraphs ? follow(m, at) : 0;
        uint32_t buffers, nbuffers = vector(m, model, 4, &buffers);
        if (!graph)
            bad = "the model has no graph";
        else if (ngraphs > 1)
            bad = "the model has several graphs (control flow): not provided";
        if (!bad) bad = read_tensors(m, graph, buffers, nbuffers);
        if (!bad) bad = read_ends(m, graph, 1, &m->inputs, &m->ninputs);     /* before the operations read them */
        if (!bad) bad = read_operations(m, model, graph);
        if (!bad) bad = read_ends(m, graph, 2, &m->outputs, &m->noutputs);
        if (!bad && m->bad)
            bad = "the file is cut short or damaged";
        if (!bad && lean) bad = share_memory(m);
        for (unsigned i = 0; !bad && i < m->noutputs; i++)
            if (!T(m, m->outputs[i])->data)
                bad = "an output that no operation writes";
    }
    if (bad) {
        if (error && error_size) {
            size_t n = strlen(bad) < error_size - 1 ? strlen(bad) : error_size - 1;
            memcpy(error, bad, n);
            error[n] = 0;
        }
        nn_free(m);
        return 0;
    }
    return m;
}

nn_model *nn_load(const void *data, size_t size, char *error, size_t error_size)
{
    return load(data, size, error, error_size, 0);
}

nn_model *nn_load_lean(const void *data, size_t size, char *error, size_t error_size)
{
    return load(data, size, error, error_size, 1);
}

void nn_free(nn_model *m)
{
    if (!m)
        return;
    for (unsigned i = 0; i < m->nops; i++) {
        if (m->ops[i].delegated == 1 && m->delegate && m->delegate->release)
            m->delegate->release(m->ops[i].delegate_run);
        free(m->ops[i].multiplier);
        free(m->ops[i].shift);
        free(m->ops[i].bias);
        free(m->ops[i].table);
        free(m->ops[i].ins);
        free(m->ops[i].lut);
        free(m->ops[i].fw);
    }
    for (unsigned i = 0; i < m->ntensors; i++)
        if (m->tensors[i].owned && m->tensors[i].data != &pending)
            free(m->tensors[i].data);
    for (unsigned i = 0; i < m->npool; i++)
        free(m->pool[i]);
    free(m->pool);
    free(m->ops);
    free(m->tensors);
    free(m->inputs);
    free(m->outputs);
    free(m);
}

int nn_invoke(nn_model *m)
{
    for (unsigned i = 0; i < m->nops; i++) {
        struct op *o = &m->ops[i];
        if (o->delegated == 2) {                /* computed by the run that started before it */
            o->us = 0;
            continue;
        }
        uint64_t t0 = m->now_us ? m->now_us() : 0;
        const char *bad = o->delegated ? m->delegate->invoke(o->delegate_run, m) : o->run(m, o);
        o->us = m->now_us ? m->now_us() - t0 : 0;
        if (bad) {
            fail(m, "operation", bad, (int)i);
            return -1;
        }
    }
    return 0;
}

const char *nn_error(const nn_model *m) { return m->error; }
int nn_input_count(const nn_model *m) { return (int)m->ninputs; }
int nn_output_count(const nn_model *m) { return (int)m->noutputs; }
const struct nn_tensor_info *nn_input(const nn_model *m, int i)
{ return i >= 0 && i < (int)m->ninputs ? &m->tensors[m->inputs[i]].info : 0; }
const struct nn_tensor_info *nn_output(const nn_model *m, int i)
{ return i >= 0 && i < (int)m->noutputs ? &m->tensors[m->outputs[i]].info : 0; }
void *nn_input_data(nn_model *m, int i)
{ return i >= 0 && i < (int)m->ninputs ? m->tensors[m->inputs[i]].data : 0; }
const void *nn_output_data(const nn_model *m, int i)
{ return i >= 0 && i < (int)m->noutputs ? m->tensors[m->outputs[i]].data : 0; }
int nn_operation_count(const nn_model *m) { return (int)m->nops; }
const char *nn_operation_name(const nn_model *m, int i) { return i >= 0 && i < (int)m->nops ? m->ops[i].name : ""; }
uint64_t nn_operation_time(const nn_model *m, int i) { return i >= 0 && i < (int)m->nops ? m->ops[i].us : 0; }
void nn_set_clock(nn_model *m, uint64_t (*now_us)(void)) { m->now_us = now_us; }

/* ---- delegates ---- */

int nn_tensor_count(const nn_model *m) { return (int)m->ntensors; }
const struct nn_tensor_info *nn_tensor(const nn_model *m, int i)
{ return i >= 0 && i < (int)m->ntensors ? &m->tensors[i].info : 0; }
void *nn_tensor_data(const nn_model *m, int i)
{
    if (i < 0 || i >= (int)m->ntensors || (m->lean && !m->tensors[i].owned && !nn_tensor_is_constant(m, i)))
        return 0;                               /* lean: what is between operations is not kept */
    return m->tensors[i].data;
}
int nn_tensor_is_constant(const nn_model *m, int i)
{
    if (i < 0 || i >= (int)m->ntensors || !m->tensors[i].data || m->tensors[i].owned)
        return 0;
    const uint8_t *p = m->tensors[i].data;      /* lean: memory from the pool is not owned either */
    return p >= m->file && p < m->file + m->size;
}
int nn_tensor_scale_count(const nn_model *m, int i)
{ return i >= 0 && i < (int)m->ntensors ? (int)m->tensors[i].nscales : 0; }
int nn_operation_input(const nn_model *m, int i) { return i >= 0 && i < (int)m->nops ? m->ops[i].in[0] : -1; }

/* One operation alone, on what its input tensors hold now. */
int nn_invoke_operation(nn_model *m, int i)
{
    if (i < 0 || i >= (int)m->nops || m->ops[i].delegated == 2)
        return -1;
    struct op *o = &m->ops[i];
    const char *bad = o->delegated ? m->delegate->invoke(o->delegate_run, m) : o->run(m, o);
    if (bad)
        fail(m, "operation", bad, i);
    return bad ? -1 : 0;
}
int nn_operation_output(const nn_model *m, int i) { return i >= 0 && i < (int)m->nops ? m->ops[i].out : -1; }
int nn_operation_delegated(const nn_model *m, int i) { return i >= 0 && i < (int)m->nops ? m->ops[i].delegated : 0; }

static void op_info(const struct op *o, struct nn_op_info *info)
{
    memset(info, 0, sizeof(*info));
    info->code = o->code;
    info->in[0] = o->in[0], info->in[1] = o->in[1], info->in[2] = o->in[2], info->out = o->out;
    info->stride_w = o->stride_w, info->stride_h = o->stride_h;
    info->dilation_w = o->dilation_w, info->dilation_h = o->dilation_h;
    info->filter_w = o->filter_w, info->filter_h = o->filter_h;
    info->pad_top = o->pad_h, info->pad_bottom = o->pad_h_after;
    info->pad_left = o->pad_w, info->pad_right = o->pad_w_after;
    info->depth_multiplier = o->depth_multiplier;
    info->activation = o->activation;
}

static int listed(const int *list, int n, int value)
{
    for (int i = 0; i < n; i++)
        if (list[i] == value)
            return 1;
    return 0;
}

int nn_set_delegate(nn_model *m, const struct nn_delegate *d, void *context)
{
    if (m->delegate || m->lean) {
        fail(m, "delegate", m->lean ? "not for a model loaded lean" : "the model has one already", 0);
        return -1;
    }
    m->delegate = d;
    struct nn_op_info *infos = malloc(sizeof(*infos) * m->nops);
    int *ends = malloc(sizeof(int) * 4 * m->nops + sizeof(int));        /* at most 3 inputs and 1 output each */
    if (!infos || !ends) {
        free(infos), free(ends);
        fail(m, "delegate", "out of memory", 0);
        return -1;
    }
    int taken = 0;
    for (unsigned first = 0; first < m->nops;) {
        unsigned n = 0;
        while (first + n < m->nops) {
            op_info(&m->ops[first + n], &infos[n]);
            infos[n].index = (int)(first + n);
            if (!d->supports(context, m, &infos[n]))
                break;
            n++;
        }
        if (!n) {
            first++;
            continue;
        }
        /* What the run reads from outside itself, and what is read outside it. */
        int *inputs = ends, ninputs = 0, *outputs, noutputs = 0;
        for (unsigned i = 0; i < n; i++)
            for (int k = 0; k < 3; k++) {
                int t = infos[i].in[k], inside = 0;
                if (t < 0 || nn_tensor_is_constant(m, t) || listed(inputs, ninputs, t))
                    continue;
                for (unsigned j = 0; j < i; j++)
                    inside |= infos[j].out == t;
                if (!inside)
                    inputs[ninputs++] = t;
            }
        outputs = inputs + ninputs;
        for (unsigned i = 0; i < n; i++) {
            int t = infos[i].out, outside = listed(m->outputs, (int)m->noutputs, t);
            for (unsigned j = 0; j < m->nops && !outside; j++)
                if (j < first || j >= first + n)
                    outside = m->ops[j].in[0] == t || m->ops[j].in[1] == t || m->ops[j].in[2] == t ||
                              listed(m->ops[j].ins, (int)m->ops[j].nins, t);
            if (outside && !listed(outputs, noutputs, t))
                outputs[noutputs++] = t;
        }
        const char *error = 0;
        void *run = d->compile(context, m, infos, (int)n, inputs, ninputs, outputs, noutputs, &error);
        if (run) {
            m->ops[first].delegated = 1;
            m->ops[first].delegate_run = run;
            for (unsigned i = 1; i < n; i++)
                m->ops[first + i].delegated = 2;
            taken += (int)n;
        } else {
            fail(m, d->name, error ? error : "could not compile these operations", (int)first);
        }
        first += n;
    }
    free(infos), free(ends);
    return taken;
}
