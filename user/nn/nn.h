/*
 * nn: run a TensorFlow Lite model file (.tflite) without TensorFlow Lite.
 *
 * A small reader for the model file and the operations a quantised
 * convolutional network needs, in plain C: no C++, no library but memcpy
 * and malloc. The arithmetic is TensorFlow Lite's own fixed-point
 * arithmetic (its "reference" kernels), so results are the same bytes.
 *
 * Use from C or C++:
 *
 *     nn_model *m = nn_load(file_bytes, file_size, error, sizeof(error));
 *     memcpy(nn_input_data(m, 0), pixels, nn_input(m, 0)->bytes);
 *     if (nn_invoke(m) == 0)
 *         use(nn_output_data(m, 0), nn_output(m, 0)->bytes);
 *     nn_free(m);
 *
 * The file's bytes must stay where they are until nn_free(): weights are
 * read from them in place.
 */
#ifndef NN_H
#define NN_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct nn_model nn_model;

/* Element types, numbered as in the model file. */
enum nn_type { NN_FLOAT32 = 0, NN_INT32 = 2, NN_UINT8 = 3, NN_INT64 = 4, NN_BOOL = 6, NN_INT8 = 9 };

struct nn_tensor_info {
    const char *name;           /* as in the model file */
    int         type;           /* enum nn_type */
    int         ndims;
    int         dims[4];
    size_t      bytes;
    float       scale;          /* real value = scale * (stored value - zero_point); 0: not quantised */
    int         zero_point;
};

/* Read a model. Returns NULL, with the reason in `error`, for a file that is
 * not a model or that uses an operation or a data type not provided here. */
nn_model *nn_load(const void *data, size_t size, char *error, size_t error_size);
void nn_free(nn_model *m);

/* The same, for large models on little memory: what one operation writes
 * for the next shares memory with other such tensors, instead of each
 * keeping its own. Only inputs and outputs hold their values after
 * nn_invoke(); delegates and nn_invoke_operation() are not for such a model. */
nn_model *nn_load_lean(const void *data, size_t size, char *error, size_t error_size);

int nn_input_count(const nn_model *m);
int nn_output_count(const nn_model *m);
const struct nn_tensor_info *nn_input(const nn_model *m, int i);
const struct nn_tensor_info *nn_output(const nn_model *m, int i);
void       *nn_input_data(nn_model *m, int i);          /* fill before nn_invoke() */
const void *nn_output_data(const nn_model *m, int i);   /* valid after nn_invoke() */

/* Compute the large loops of float models in n threads (1 to 8; at first
 * one). Returns how many are used. For the whole program; only one thread
 * may be in nn_invoke() at a time. */
int nn_set_threads(int n);

/* Run the model once. 0, or -1 (nn_error() says why). */
int nn_invoke(nn_model *m);
const char *nn_error(const nn_model *m);

/* What the model is made of, for reports. */
int nn_operation_count(const nn_model *m);
const char *nn_operation_name(const nn_model *m, int i);
/* Microseconds the i-th operation took in the last nn_invoke(), if a clock
 * was given with nn_set_clock(); else 0. */
uint64_t nn_operation_time(const nn_model *m, int i);
void nn_set_clock(nn_model *m, uint64_t (*now_us)(void));


/* ---- delegates: an accelerator takes over runs of operations ----
 *
 * As in TensorFlow Lite: the delegate is asked about each operation, and
 * every run of consecutive operations it accepts becomes one step that it
 * compiles once and then runs in nn_invoke(). What it leaves, the kernels
 * here compute. user/nn/rocket is one (the RK3588's NPU). */
enum {                              /* nn_op_info.code: TensorFlow Lite's BuiltinOperator numbers */
    NN_OP_ADD = 0, NN_OP_AVERAGE_POOL_2D = 1, NN_OP_CONV_2D = 3, NN_OP_DEPTHWISE_CONV_2D = 4,
    NN_OP_RESHAPE = 22, NN_OP_SOFTMAX = 25, NN_OP_SQUEEZE = 43,
};
enum { NN_ACT_NONE = 0, NN_ACT_RELU = 1, NN_ACT_RELU_N1_TO_1 = 2, NN_ACT_RELU6 = 3 };

struct nn_op_info {
    int code;
    int in[3], out;                 /* tensor numbers for nn_tensor(); -1: absent */
    int stride_w, stride_h, dilation_w, dilation_h;
    int filter_w, filter_h;         /* pooling window; for convolutions see the filter tensor, in[1] */
    int pad_top, pad_bottom, pad_left, pad_right;
    int depth_multiplier;
    int activation;                 /* NN_ACT_... */
    int index;                      /* which operation of the model this is */
};

struct nn_delegate {
    const char *name;
    /* Nonzero: the delegate can compute this operation. */
    int (*supports)(void *context, const nn_model *m, const struct nn_op_info *op);
    /* Compile count operations that run one after the other. inputs are the
     * tensors the run reads from outside it, outputs those that are read
     * outside it. Returns the compiled run, or NULL with *error set: then
     * the operations stay with the kernels here. */
    void *(*compile)(void *context, const nn_model *m, const struct nn_op_info *ops, int count,
                     const int *inputs, int ninputs, const int *outputs, int noutputs, const char **error);
    /* Run it: read nn_tensor_data() of the inputs, write the outputs'. NULL, or what went wrong. */
    const char *(*invoke)(void *run, nn_model *m);
    void (*release)(void *run);
};

/* Offer the model's operations to a delegate. Returns how many it took
 * over (0: none), or -1 (nn_error() says why). The delegate structure and
 * context must stay valid until nn_free(). */
int nn_set_delegate(nn_model *m, const struct nn_delegate *delegate, void *context);

/* Any tensor of the model, for delegates. */
int nn_tensor_count(const nn_model *m);
const struct nn_tensor_info *nn_tensor(const nn_model *m, int index);
void *nn_tensor_data(const nn_model *m, int index);     /* NULL: nothing writes it */
int nn_tensor_is_constant(const nn_model *m, int index);        /* weights and biases, from the file */
int nn_tensor_scale_count(const nn_model *m, int index);        /* above 1: a scale for each channel */
/* 0: the kernels here compute operation i; 1: it starts a delegate's run
 * (its time is the run's); 2: it is inside one. */
int nn_operation_delegated(const nn_model *m, int i);
/* The first tensor operation i reads, and running that operation alone on
 * what its input tensors hold (for checking one operation against another
 * way of computing it). */
int nn_operation_input(const nn_model *m, int i);
int nn_invoke_operation(nn_model *m, int i);
/* The tensor operation i writes (its first, if it writes several). */
int nn_operation_output(const nn_model *m, int i);

#ifdef __cplusplus
}
#endif
#endif
