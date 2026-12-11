/*
 * /dev/rocket: what a program says to devrocket, the driver of the RK3588's
 * NPU. Each is a devctl() on the open device. They stand where Linux's
 * ioctls on /dev/accel/accel0 stand (include/uapi/drm/rocket_accel.h):
 *
 *   Linux                          here
 *   DRM_IOCTL_ROCKET_CREATE_BO     DCMD_ROCKET_MAP: the program takes DMA
 *                                  memory itself (nsk_dma_alloc_cached())
 *                                  and asks for an NPU address for it
 *   DRM_IOCTL_ROCKET_PREP_BO/FINI  nothing: the program syncs its own cache
 *                                  (nsk_dma_sync())
 *   DRM_IOCTL_ROCKET_SUBMIT        DCMD_ROCKET_SUBMIT; it returns when the
 *                                  tasks have ended
 */
#ifndef ROCKET_MSG_H
#define ROCKET_MSG_H
#include <stdint.h>
#ifndef NN_HOST
#include <devctl.h>
#else                                   /* a PC build: the structures only */
#define __DIOTF(class, cmd, data) 0
#define __DIOT(class, cmd, data) 0
#define __DIOF(class, cmd, data) 0
#endif

#define _DCMD_ROCKET    0x52

/* Give the memory at phys an address for the NPU (address, filled in), or
 * take it away again. The NPU can reach nothing else. */
struct rocket_map {
    uint64_t phys;
    uint32_t size;
    uint32_t address;
};
#define DCMD_ROCKET_MAP     __DIOTF(_DCMD_ROCKET, 1, struct rocket_map)
#define DCMD_ROCKET_UNMAP   __DIOT(_DCMD_ROCKET, 2, struct rocket_map)

/* Run tasks: register command lists at NPU addresses. Tasks come in
 * groups (an operation of the model). A group starts when the one before
 * has ended; within a group the tasks go to whichever core is free, unless
 * the group is marked to run in order on one core. */
#define ROCKET_TASK_GROUP       1u      /* the first task of a group */
#define ROCKET_TASK_IN_ORDER    2u      /* (on a group's first task) one core, one after the other */
struct rocket_task {
    uint32_t regcmd;
    uint32_t regcmd_count;
    uint32_t flags;
};
struct rocket_submit {
    uint32_t count;                     /* in: tasks that follow. out: tasks that ended */
    uint32_t failed;                    /* out: nonzero, and error says why */
    char     error[144];
    struct rocket_task tasks[];
};
#define ROCKET_SUBMIT_MAX   ((4096 - sizeof(struct rocket_submit)) / sizeof(struct rocket_task))
#define DCMD_ROCKET_SUBMIT  __DIOTF(_DCMD_ROCKET, 3, struct rocket_submit)

struct rocket_info {
    uint32_t version;                   /* as Linux prints it */
    uint32_t cores;
    uint32_t iommu, interrupts;
    uint32_t faults;                    /* accesses outside the mapped memory that the IOMMUs stopped */
    uint32_t buffers;                   /* mapped now, of all programs */
    uint64_t tasks_run, task_us;
    uint64_t core_tasks[3];
};
#define DCMD_ROCKET_INFO    __DIOF(_DCMD_ROCKET, 4, struct rocket_info)
#endif
