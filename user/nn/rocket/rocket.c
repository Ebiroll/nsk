/*
 * rocket: the RK3588's NPU as a delegate for user/nn.
 *
 * Top down:
 *  - the delegate (the end of this file) describes user/nn's operations
 *    the way Mesa's Teflon frontend describes TensorFlow Lite's, and hands
 *    runs of them to
 *  - Mesa's rocket compiler (mesa/), which lays out weights and biases for
 *    the NPU and writes, for each operation, lists of register writes
 *    ("regcmd"), split into tasks that fit the NPU's convolution buffer;
 *  - the program's side of the driver (the start of this file): buffers
 *    are DMA memory of this program that the driver, devrocket, gives an
 *    NPU address; an inference is one message to it with all the tasks.
 * The driver itself is user/devrocket.c, a server: /dev/rocket.
 *
 * A buffer is one DMA allocation: contiguous, at most 4 MiB. A program
 * that ends without nn_free() (a crash) loses its buffers until the next
 * boot: the kernel does not take DMA memory back on its own.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rocket.h"
#include "mesa/rkt_ml.h"

static struct rocket_stats stats;
int rocket_limit_ops = -1;       /* >= 0: only the operations up to this one */
signed char rocket_plan[ROCKET_PLAN_MAX];        /* for each operation; see rocket.h */
static int plan_set;
static int only_op = -1;                /* calibrating: this operation alone goes to the NPU */
int rocket_spread_tasks = 1;     /* tasks of one operation go to all free cores */
static const char *bo_failure;          /* a buffer could not be made: the compiled run is not usable */

#ifndef NN_HOST
/* ------------------------------------------------------------------ */
/* the program's side of /dev/rocket                                    */
/* ------------------------------------------------------------------ */
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <nsk.h>
#include "rocket_msg.h"

#define BO_MAX  (4u << 20)              /* the kernel's limit for one DMA allocation */

static int npu = -1;                    /* /dev/rocket */

const char *rocket_open(void)
{
    if (npu >= 0)
        return 0;
    npu = open("/dev/rocket", O_RDWR);
    if (npu < 0)
        return "there is no /dev/rocket: the driver is not running (runio devrocket)";
    return 0;
}

void rocket_stats(struct rocket_stats *out)
{
    struct rocket_info info;
    if (npu >= 0 && devctl(npu, DCMD_ROCKET_INFO, &info, sizeof(info), 0) == EOK) {
        stats.version = info.version;
        stats.cores = info.cores;
        stats.iommu = (int)info.iommu;
        stats.interrupts = (int)info.interrupts;
        stats.faults = info.faults;
        stats.tasks_run = info.tasks_run;       /* the driver's counts: of all programs, since it started */
        stats.task_us = info.task_us;
        for (int i = 0; i < 3; i++)
            stats.core_tasks[i] = info.core_tasks[i];
    }
    *out = stats;
}

const char *rocket_run_tasks(const struct rocket_task *tasks, unsigned count)
{
    static char why[160];
    static union { struct rocket_submit s; uint8_t room[4096]; } m;
    if (npu < 0)
        return "the NPU is not open";
    /* As many whole groups as a message holds, then the next message. */
    for (unsigned first = 0; first < count;) {
        unsigned n = 0, end = first;
        while (end < count) {
            unsigned group = 1;
            while (end + group < count && !(tasks[end + group].flags & ROCKET_TASK_GROUP))
                group++;
            if (n + group > ROCKET_SUBMIT_MAX)
                break;
            n += group, end += group;
        }
        if (!n)
            return "an operation with more tasks than one message to the driver holds";
        memset(&m.s, 0, sizeof(m.s));
        m.s.count = n;
        memcpy(m.s.tasks, &tasks[first], n * sizeof(*tasks));
        int e = devctl(npu, DCMD_ROCKET_SUBMIT, &m, sizeof(m.s) + n * sizeof(*tasks), 0);
        if (e != EOK) {
            snprintf(why, sizeof(why), "the driver refused the tasks (error %d)", e);
            return why;
        }
        if (m.s.failed) {
            m.s.error[sizeof(m.s.error) - 1] = 0;
            snprintf(why, sizeof(why), "%s", m.s.error);
            return why;
        }
        first = end;
    }
    return 0;
}

static void *bo_memory(unsigned size, uint64_t *phys, uint64_t *address)
{
    if (size > BO_MAX) {
        bo_failure = "a buffer above 4 MiB is needed, more than one DMA allocation gives";
        return 0;
    }
    void *p = nsk_dma_alloc_cached(size, phys);
    if (p == MAP_FAILED) {
        bo_failure = errno == EPERM ? "no DMA memory without I/O privilege (start the program with runio)" :
                                      "out of DMA memory";
        return 0;
    }
    struct rocket_map m = { *phys, size, 0 };
    int e = npu < 0 ? EBADF : devctl(npu, DCMD_ROCKET_MAP, &m, sizeof(m), 0);
    if (e != EOK) {
        bo_failure = e == ERANGE ? "DMA memory above 4 GiB, where the NPU cannot reach without its IOMMU" :
                                   "the driver has no NPU address left for a buffer";
        nsk_dma_free(p, size);
        return 0;
    }
    *address = m.address;
    return p;
}

static void bo_release(struct rkt_resource *bo)
{
    struct rocket_map m = { 0, (uint32_t)bo->bo_size, (uint32_t)bo->phys_addr };
    devctl(npu, DCMD_ROCKET_UNMAP, &m, sizeof(m), 0);
    nsk_dma_free(bo->map, (size_t)bo->bo_size);         /* no task is running: the NPU is not using it */
}

void rocket_bo_to_device(struct rkt_resource *bo)
{
    if (bo->phys_addr)
        nsk_dma_sync(bo->map, bo->bo_size);
}

void rocket_bo_from_device(struct rkt_resource *bo)
{
    if (bo->phys_addr)
        nsk_dma_sync(bo->map, bo->bo_size);     /* the CPU has written nothing: this only forgets */
}

#else
/* ------------------------------------------------------------------ */
/* no NPU (a PC build): the compiler runs, tasks do nothing             */
/* ------------------------------------------------------------------ */
const char *rocket_open(void)
{
    stats.dry = 1;
    return 0;
}

const char *rocket_run_tasks(const struct rocket_task *tasks, unsigned count)
{
    (void)tasks;
    stats.tasks_run += count;
    return 0;
}

void rocket_stats(struct rocket_stats *out) { *out = stats; }

static void *bo_memory(unsigned size, uint64_t *phys, uint64_t *address)
{
    static uint64_t next = 0x10000000;
    *phys = *address = next;
    next += (size + 4095) & ~4095ull;
    return calloc(1, size);
}

void rocket_bo_to_device(struct rkt_resource *bo) { (void)bo; }
void rocket_bo_from_device(struct rkt_resource *bo) { (void)bo; }
#endif

/* A buffer the NPU can read and write. Never NULL: when there is no memory
 * for it the compiler still gets something to write to, and bo_failure
 * says that the result must not be used. */
struct rkt_resource *rocket_bo_create(unsigned size)
{
    struct rkt_resource *bo = calloc(1, sizeof(*bo));
    if (!bo)
        abort();
    if (!size)
        size = 64;
    bo->base.width0 = size;
    bo->bo_size = size;
    uint64_t phys = 0;
    bo->map = bo_memory(size, &phys, &bo->phys_addr);   /* phys_addr: Mesa's name for the address the NPU uses */
    if (!bo->map) {
        bo->phys_addr = 0;
        bo->map = calloc(1, size);
        if (!bo->map)
            abort();
    } else {
        stats.buffers++;
        stats.buffer_bytes += size;
    }
    return bo;
}

void rocket_bo_free(struct rkt_resource *bo)
{
#ifdef NN_HOST
    free(bo->map);
#else
    if (!bo->phys_addr)
        free(bo->map);
    else
        bo_release(bo);
#endif
    free(bo);
}

/* ------------------------------------------------------------------ */
/* the delegate (Mesa: src/gallium/frontends/teflon/tfl_device.c)       */
/* ------------------------------------------------------------------ */

struct run {
    struct pipe_ml_subgraph *subgraph;
    int      ninputs, noutputs;
    unsigned *input_idxs, *output_idxs;
    void    **inputs, **outputs;
    bool     *is_signed;
};

static void fill_tensor(const nn_model *m, int index, struct pipe_tensor *t)
{
    const struct nn_tensor_info *info = nn_tensor(m, index);
    memset(t, 0, sizeof(*t));
    t->index = (unsigned)index;
    t->rank = (unsigned)info->ndims;
    for (int d = 0; d < 4; d++) {               /* aligned to the last dimensions, 1 in front */
        int from = info->ndims - 4 + d;
        t->dims[d] = from >= 0 ? (unsigned)info->dims[from] : 1;
    }
    t->scale = info->scale;
    t->zero_point = info->zero_point;
    t->is_signed = info->type != NN_UINT8;
    t->is_constant = nn_tensor_is_constant(m, index);
    t->data = t->is_constant ? nn_tensor_data(m, index) : NULL;
    t->type_size = info->type == NN_INT32 ? 4 : 1;
}

/* One operation the way Teflon's fill_operation() describes it. The tensor
 * pointers go into slots[0..2], which the caller keeps. */
static void fill_operation(const struct nn_op_info *op, struct pipe_tensor *tensors, struct pipe_tensor **slots,
                           struct pipe_ml_operation *out)
{
    memset(out, 0, sizeof(*out));
    slots[0] = &tensors[op->in[0]];
    slots[1] = op->in[2] >= 0 ? &tensors[op->in[2]] : NULL;
    slots[2] = &tensors[op->out];
    out->input_tensors = &slots[0];
    out->input_count = 1;
    out->output_tensors = &slots[2];
    out->output_count = 1;
    if (op->code == NN_OP_AVERAGE_POOL_2D) {
        out->type = PIPE_ML_OPERATION_TYPE_POOLING;
        out->pooling.type = PIPE_ML_POOLING_TYPE_AVG;
        out->pooling.filter_width = (unsigned)op->filter_w;
        out->pooling.filter_height = (unsigned)op->filter_h;
        out->pooling.stride_x = (unsigned)op->stride_w;
        out->pooling.stride_y = (unsigned)op->stride_h;
        out->pooling.padding_top = (unsigned)op->pad_top;
        out->pooling.padding_bottom = (unsigned)op->pad_bottom;
        out->pooling.padding_left = (unsigned)op->pad_left;
        out->pooling.padding_right = (unsigned)op->pad_right;
        return;
    }
    out->type = PIPE_ML_OPERATION_TYPE_CONVOLUTION;
    out->conv.weight_tensor = &tensors[op->in[1]];
    out->conv.bias_tensor = slots[1];
    out->conv.stride_x = (unsigned)op->stride_w;
    out->conv.stride_y = (unsigned)op->stride_h;
    out->conv.padding_top = (unsigned)op->pad_top;
    out->conv.padding_bottom = (unsigned)op->pad_bottom;
    out->conv.padding_left = (unsigned)op->pad_left;
    out->conv.padding_right = (unsigned)op->pad_right;
    out->conv.depthwise = op->code == NN_OP_DEPTHWISE_CONV_2D;
    out->conv.pointwise = out->conv.weight_tensor->dims[1] == 1 && out->conv.weight_tensor->dims[2] == 1;
    out->conv.relu = op->activation == NN_ACT_RELU || op->activation == NN_ACT_RELU6;
    out->conv.activation_min = 0;
    out->conv.activation_max = 255;
    out->conv.dilation_width_factor = (unsigned)op->dilation_w;
    out->conv.dilation_height_factor = (unsigned)op->dilation_h;
    if (plan_set && op->index < ROCKET_PLAN_MAX && rocket_plan[op->index] >= 0)
        out->conv.nsk_truncate_plus1 = rocket_plan[op->index] + 1;
}

/* A feature tensor in the NPU's layout: Mesa's calc_raw_input_size(). */
static uint64_t raw_size(const struct nn_tensor_info *t)
{
    return (uint64_t)t->dims[1] * (uint64_t)t->dims[2] * (uint64_t)(DIV_ROUND_UP(t->dims[3], FEATURE_ATOMIC_SIZE) * 2) *
           FEATURE_ATOMIC_SIZE;
}

static int plain_u8_image(const nn_model *m, int index)
{
    const struct nn_tensor_info *t = nn_tensor(m, index);
    return t && t->type == NN_UINT8 && t->ndims == 4 && t->dims[0] == 1 && t->scale > 0 &&
           nn_tensor_scale_count(m, index) <= 1 && raw_size(t) <= (4u << 20);
}

static int supports(void *context, const nn_model *m, const struct nn_op_info *op)
{
    (void)context;
    if (rocket_limit_ops >= 0 && op->index > rocket_limit_ops)    /* for finding an operation that goes wrong */
        return 0;
    if (only_op >= 0 && op->index != only_op)
        return 0;
    if (plan_set && op->index < ROCKET_PLAN_MAX && rocket_plan[op->index] == ROCKET_ON_CPU)
        return 0;
    if (op->code != NN_OP_CONV_2D && op->code != NN_OP_DEPTHWISE_CONV_2D && op->code != NN_OP_AVERAGE_POOL_2D)
        return 0;       /* ADD: Mesa fuses it into the convolution before it; not tried here yet */
    if (!plain_u8_image(m, op->in[0]) || !plain_u8_image(m, op->out) || nn_tensor_is_constant(m, op->in[0]))
        return 0;
    const struct nn_tensor_info *in = nn_tensor(m, op->in[0]), *out = nn_tensor(m, op->out);
    if (op->stride_w != op->stride_h)
        return 0;
    /* The NPU ends a convolution by scaling to 0..255 and nothing else: a
     * fused activation must be one that this already gives. */
    if (op->activation == NN_ACT_RELU || op->activation == NN_ACT_RELU6) {
        if (out->zero_point != 0 || (op->activation == NN_ACT_RELU6 && 6.0f / out->scale < 254.5f))
            return 0;
    } else if (op->activation != NN_ACT_NONE) {
        return 0;
    }
    if (op->code != NN_OP_AVERAGE_POOL_2D) {
        const struct nn_tensor_info *f = nn_tensor(m, op->in[1]), *bias = nn_tensor(m, op->in[2]);
        if (!f || !bias || f->type != NN_UINT8 || bias->type != NN_INT32 || !nn_tensor_is_constant(m, op->in[1]) ||
            !nn_tensor_is_constant(m, op->in[2]) || nn_tensor_scale_count(m, op->in[1]) > 1)
            return 0;
        if (op->code == NN_OP_DEPTHWISE_CONV_2D && op->depth_multiplier != 1)
            return 0;
        /* Mesa's rkt_fill_weights(): the weights in the NPU's layout */
        uint64_t weights = (uint64_t)f->dims[1] * (uint64_t)f->dims[2] * align((unsigned)out->dims[3], 2) *
                           align(MAX2((unsigned)in->dims[3], FEATURE_ATOMIC_SIZE), WEIGHT_ATOMIC_SIZE) * 2;
        if (op->code == NN_OP_CONV_2D && weights > (4u << 20))
            return 0;
    }
    struct pipe_tensor *tensors = calloc((size_t)nn_tensor_count(m), sizeof(*tensors)), *slots[3];
    struct pipe_ml_operation pop;
    if (!tensors)
        return 0;
    for (int k = 0; k < 3; k++)
        if (op->in[k] >= 0)
            fill_tensor(m, op->in[k], &tensors[op->in[k]]);
    fill_tensor(m, op->out, &tensors[op->out]);
    fill_operation(op, tensors, slots, &pop);
    int ok = rkt_ml_operation_supported(NULL, &pop);
    free(tensors);
    return ok;
}

static void release(void *p)
{
    struct run *r = p;
    if (!r)
        return;
    if (r->subgraph)
        rkt_ml_subgraph_destroy(NULL, r->subgraph);
    free(r->input_idxs), free(r->output_idxs), free(r->inputs), free(r->outputs), free(r->is_signed);
    free(r);
}

static void *compile(void *context, const nn_model *m, const struct nn_op_info *ops, int count, const int *inputs,
                     int ninputs, const int *outputs, int noutputs, const char **error)
{
    (void)context;
    int ntensors = nn_tensor_count(m), nmost = ninputs > noutputs ? ninputs : noutputs;
    struct run *r = calloc(1, sizeof(*r));
    struct pipe_tensor *tensors = calloc((size_t)ntensors, sizeof(*tensors));
    struct pipe_tensor **slots = calloc((size_t)count * 3, sizeof(*slots));
    struct pipe_ml_operation *pops = calloc((size_t)count, sizeof(*pops));
    if (r) {
        r->input_idxs = calloc((size_t)ninputs, sizeof(unsigned));
        r->output_idxs = calloc((size_t)noutputs, sizeof(unsigned));
        r->inputs = calloc((size_t)ninputs, sizeof(void *));
        r->outputs = calloc((size_t)noutputs, sizeof(void *));
        r->is_signed = calloc((size_t)nmost, sizeof(bool));
    }
    if (!r || !tensors || !slots || !pops || !r->input_idxs || !r->output_idxs || !r->inputs || !r->outputs ||
        !r->is_signed) {
        *error = "out of memory";
        goto failed;
    }
    for (int i = 0; i < ntensors; i++)
        if (nn_tensor(m, i)->bytes)
            fill_tensor(m, i, &tensors[i]);
    for (int i = 0; i < noutputs; i++)
        tensors[outputs[i]].is_external_output = true;
    for (int i = 0; i < count; i++)
        fill_operation(&ops[i], tensors, &slots[3 * i], &pops[i]);

    bo_failure = 0;
    r->subgraph = rkt_ml_subgraph_create(NULL, pops, (unsigned)count);
    if (!r->subgraph || bo_failure) {
        *error = bo_failure ? bo_failure : "Mesa's compiler refused the operations";
        goto failed;
    }
    r->ninputs = ninputs, r->noutputs = noutputs;
    for (int i = 0; i < ninputs; i++)
        r->input_idxs[i] = (unsigned)inputs[i];
    for (int i = 0; i < noutputs; i++)
        r->output_idxs[i] = (unsigned)outputs[i];
    struct rkt_ml_subgraph *sub = (struct rkt_ml_subgraph *)r->subgraph;
    stats.operations += util_dynarray_num_elements(&sub->operations, struct rkt_operation);
    util_dynarray_foreach (&sub->operations, struct rkt_operation, operation)
        stats.tasks += util_dynarray_num_elements(&operation->tasks, struct split_task);
    free(tensors), free(slots), free(pops);
    return r;

failed:
    free(tensors), free(slots), free(pops);
    release(r);
    return NULL;
}

static const char *invoke(void *p, nn_model *m)
{
    struct run *r = p;
    for (int i = 0; i < r->ninputs; i++)
        r->inputs[i] = nn_tensor_data(m, (int)r->input_idxs[i]);
    for (int i = 0; i < r->noutputs; i++)
        r->outputs[i] = nn_tensor_data(m, (int)r->output_idxs[i]);
    const char *bad = rkt_ml_subgraph_invoke(NULL, r->subgraph, (unsigned)r->ninputs, r->input_idxs, r->inputs,
                                             r->is_signed);
    if (bad)
        return bad;
    rkt_ml_subgraph_read_outputs(NULL, r->subgraph, (unsigned)r->noutputs, r->output_idxs, r->outputs, r->is_signed);
    return 0;
}

const struct nn_delegate *rocket_delegate(void)
{
    static const struct nn_delegate delegate = { "rocket", supports, compile, invoke, release };
    return &delegate;
}

/* ---- the plan: what calibration found for each operation ---- */

void rocket_plan_clear(void)
{
    memset(rocket_plan, ROCKET_AS_MESA, sizeof(rocket_plan));
    plan_set = 0;
}

void rocket_plan_use(void) { plan_set = 1; }

/* Each operation the NPU could take, alone, on the input the CPU kernels
 * had for it, with every CLIP_TRUNCATE setting; what comes out is compared
 * with what the CPU kernels made of the same input. `reference` is the
 * model after an nn_invoke() without a delegate. */
const char *rocket_calibrate(const void *file, size_t size, nn_model *reference,
                             void (*report)(int op, const char *name, int setting, const unsigned *most,
                                            const unsigned long *differ))
{
    static char error[160];
    const int nops = nn_operation_count(reference);
    signed char found[ROCKET_PLAN_MAX];
    memset(found, ROCKET_AS_MESA, sizeof(found));
    for (int k = 0; k < nops && k < ROCKET_PLAN_MAX; k++) {
        unsigned most[ROCKET_SETTINGS];
        unsigned long differ[ROCKET_SETTINGS];
        int best = -1, tried = 0;
        for (int t = 0; t < ROCKET_SETTINGS; t++) {
            most[t] = 999;
            differ[t] = 0;
            rocket_plan_clear();
            rocket_plan[k] = (signed char)t;
            plan_set = 1;
            only_op = k;
            nn_model *m = nn_load(file, size, error, sizeof(error));
            if (!m) {
                only_op = -1;
                rocket_plan_clear();
                return error;
            }
            int taken = nn_set_delegate(m, rocket_delegate(), 0);
            only_op = -1;
            const int in = nn_operation_input(m, k), out = nn_operation_output(m, k);
            const struct nn_tensor_info *ti = nn_tensor(m, in), *to = nn_tensor(m, out);
            if (taken == 1 && nn_operation_delegated(m, k) == 1 && ti && to && nn_tensor_data(reference, in)) {
                memcpy(nn_tensor_data(m, in), nn_tensor_data(reference, in), ti->bytes);
                if (nn_invoke_operation(m, k) == 0) {
                    const uint8_t *a = nn_tensor_data(m, out), *b = nn_tensor_data(reference, out);
                    tried = 1;
                    most[t] = 0;
                    for (size_t i = 0; i < to->bytes; i++) {
                        unsigned d = a[i] > b[i] ? (unsigned)(a[i] - b[i]) : (unsigned)(b[i] - a[i]);
                        differ[t] += d > 1;
                        if (d > most[t])
                            most[t] = d;
                    }
                    if (best < 0 || most[t] < most[best] || (most[t] == most[best] && differ[t] < differ[best]))
                        best = t;
                }
            }
            nn_free(m);
            if (!tried)
                break;                          /* not an operation for the NPU */
            if (nn_tensor(reference, in) && nn_operation_name(reference, k)[0] == 'A')
                break;                          /* pooling has no such setting */
        }
        if (!tried)
            continue;
        found[k] = best >= 0 && most[best] <= ROCKET_TOLERANCE ? (signed char)best : ROCKET_ON_CPU;
        if (report)
            report(k, nn_operation_name(reference, k), found[k], most, differ);
    }
    memcpy(rocket_plan, found, sizeof(found));
    plan_set = 1;
    return 0;
}

/* The plan as text, one line an operation: "<operation> <setting>". */
int rocket_plan_text(char *out, size_t size, size_t model_bytes, int nops)
{
    size_t n = (size_t)snprintf(out, size, "rocket plan 1: model of %lu bytes, %d operations\n",
                                (unsigned long)model_bytes, nops);
    for (int k = 0; k < nops && k < ROCKET_PLAN_MAX && n < size; k++)
        if (rocket_plan[k] != ROCKET_AS_MESA)
            n += (size_t)snprintf(out + n, size - n, "%d %d\n", k, rocket_plan[k]);
    return n < size ? (int)n : -1;
}

int rocket_plan_parse(const char *text, size_t model_bytes, int nops)
{
    unsigned long bytes = 0;
    int count = 0, used = 0;
    if (sscanf(text, "rocket plan 1: model of %lu bytes, %d operations\n%n", &bytes, &count, &used) < 2 ||
        bytes != model_bytes || count != nops)
        return -1;
    rocket_plan_clear();
    for (const char *p = text + used; *p; ) {
        int k, v;
        if (sscanf(p, "%d %d", &k, &v) == 2 && k >= 0 && k < ROCKET_PLAN_MAX && v >= ROCKET_ON_CPU && v < ROCKET_SETTINGS)
            rocket_plan[k] = (signed char)v;
        p += strcspn(p, "\n");
        p += *p == '\n';
    }
    plan_set = 1;
    return 0;
}
