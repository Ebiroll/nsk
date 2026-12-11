/*
 * rocket: the RK3588's NPU (ROCK 5B) as a delegate for user/nn.
 *
 *     const char *bad = rocket_open();             // power, reset, check
 *     if (!bad)
 *         nn_set_delegate(m, rocket_delegate(), 0);
 *     nn_invoke(m);                                // convolutions run on the NPU
 *
 * The driver is devrocket (/dev/rocket), which must be running. The program
 * needs I/O privilege (started with runio) for one thing: its buffers are
 * DMA memory.
 */
#ifndef NN_ROCKET_H
#define NN_ROCKET_H
#include <stdint.h>
#include "nn/nn.h"
#ifdef __cplusplus
extern "C" {
#endif

/* Open the driver, /dev/rocket. NULL, or why the NPU cannot be used. */
const char *rocket_open(void);
const struct nn_delegate *rocket_delegate(void);
/* Before nn_set_delegate(): nonzero lets the tasks of every operation run
 * on all cores at once, each loading the weights itself (see mesa/rkt_ml.c). */
extern int rocket_spread_tasks;
/* For finding an operation that goes wrong: >= 0 leaves to the CPU every
 * operation after this one (numbered as net_run --profile shows them). */
extern int rocket_limit_ops;

/* ---- calibration ----
 *
 * Mesa's compiler sets one thing by a list of the models it was tested
 * with: CLIP_TRUNCATE, how many low bits of a convolution's sum the NPU
 * drops before it scales the sum to the output. For other models the
 * right value is not known, and a wrong one gives wrong outputs. So it is
 * found by trying: rocket_calibrate() runs every operation the NPU could
 * take, alone, on the input the CPU kernels had for it, with each setting,
 * and compares with the CPU's output. The result is the plan: for each
 * operation the setting that agrees (within ROCKET_TOLERANCE of the 0..255
 * values), or that it stays on the CPU because none does.
 *
 *     nn_invoke(reference);                        // no delegate: the CPU's tensors
 *     rocket_calibrate(file, size, reference, 0);  // fills rocket_plan, switches it on
 *     nn_set_delegate(m, rocket_delegate(), 0);    // m: the same file, loaded once more
 *
 * The plan can be kept as text (rocket_plan_text, rocket_plan_parse); it
 * belongs to one model file. Without a plan Mesa's list decides. */
#define ROCKET_PLAN_MAX     512
#define ROCKET_SETTINGS     3           /* CLIP_TRUNCATE 0, 1, 2 */
#define ROCKET_TOLERANCE    3
#define ROCKET_AS_MESA      (-1)
#define ROCKET_ON_CPU       (-2)
extern signed char rocket_plan[ROCKET_PLAN_MAX];
void rocket_plan_clear(void);
void rocket_plan_use(void);             /* after filling rocket_plan by hand */
const char *rocket_calibrate(const void *file, size_t size, nn_model *reference,
                             void (*report)(int op, const char *name, int setting, const unsigned *most,
                                            const unsigned long *differ));
int rocket_plan_text(char *out, size_t size, size_t model_bytes, int nops);     /* bytes written, or -1 */
int rocket_plan_parse(const char *text, size_t model_bytes, int nops);          /* 0, or -1: not for this model */

struct rocket_stats {
    unsigned    version;            /* as Linux prints it */
    unsigned    buffers;            /* NPU-visible buffers made, and their bytes */
    uint64_t    buffer_bytes;
    unsigned    operations, tasks;  /* compiled: NPU operations and the tasks they were split into */
    uint64_t    tasks_run;          /* by the driver since it started, for all programs */
    uint64_t    task_us;            /* from start to end, summed over the tasks */
    unsigned    cores;              /* in use */
    int         iommu, interrupts;
    uint64_t    core_tasks[3];      /* tasks each core ran */
    unsigned    faults;             /* accesses outside the buffers that the IOMMUs stopped */
    int         dry;                /* this build has no NPU: nothing is computed */
};
void rocket_stats(struct rocket_stats *stats);

#ifdef __cplusplus
}
#endif
#endif
