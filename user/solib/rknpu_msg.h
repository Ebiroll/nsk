/*
 * /dev/rknpu: what a program says to devrknpu, the second driver of the
 * RK3588's NPU: the one for Rockchip's RKNN runtime (user/solib/rknpu_dev.c
 * is the program's side). devrocket (/dev/rocket) is the first, for NSK's
 * own net_run --use_npu; only one of the two runs at a time.
 *
 * Memory is handled as with devrocket, with the same requests and
 * structures (rocket_msg.h): the program takes DMA memory itself and asks
 * for an NPU address (DCMD_ROCKET_MAP, DCMD_ROCKET_UNMAP); DCMD_ROCKET_INFO
 * tells the state.
 *
 * A job is different. It is what Linux's vendor driver ("rknpu", GPL-2.0,
 * drivers/rknpu in Rockchip's kernel) does for DRM_IOCTL_RKNPU_SUBMIT in
 * "PC" mode: each core is given a chain of tasks, which its program counter
 * unit walks by itself, from one register command list to the next; the
 * core interrupts once, at the end of its chain. The program reads the
 * chain's first and last task out of the runtime's task object and sends
 * what the registers need:
 */
#ifndef RKNPU_MSG_H
#define RKNPU_MSG_H
#include "nn/rocket/rocket_msg.h"

#define RKNPU_RUN_CORES     3
#define RKNPU_RUN_PINGPONG  1u          /* flags: RKNPU_JOB_PINGPONG */
#define RKNPU_RUN_MAX_TASKS 4095u       /* in one chain: 12 bits in the register */

struct rknpu_core_run {
    uint32_t tasks;                     /* tasks in the chain; 0: the core has nothing to do */
    uint32_t regcmd;                    /* the first task's command list (regcmd_addr), an NPU address */
    uint32_t amount;                    /* the first task's regcfg_amount */
    uint32_t int_clear;                 /* the first task's int_mask */
    uint32_t int_mask;                  /* the last task's int_mask: the interrupt that ends the chain */
    uint32_t int_status;                /* out: the interrupt status at the end */
    uint32_t task_counter;              /* out: tasks the core had counted */
};
struct rknpu_run {
    uint32_t flags;
    uint32_t timeout_ms;                /* for the whole job; 0: 6000 */
    uint32_t task_base;                 /* task_base_addr */
    uint32_t failed;                    /* out: nonzero, and error says why */
    uint64_t hw_us;                     /* out: from the first core's start to the last one's end */
    struct rknpu_core_run core[RKNPU_RUN_CORES];
    char     error[144];
};
#define DCMD_RKNPU_RUN      __DIOTF(_DCMD_ROCKET, 5, struct rknpu_run)
#endif
