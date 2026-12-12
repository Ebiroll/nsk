/* The NPU as a Linux program sees it: the nodes in /dev/dri and /dev/dma_heap, /sys/...,
 * /proc/... This is the one place where the libraries' requests to devices
 * arrive (from glibc_file.c), and so the place where NSK's NPU device server
 * for the runtime, devrknpu (/dev/rknpu, user/devrknpu.c), is connected:
 * when it runs, the nodes in /dev/dri are there, memory objects are DMA
 * memory of this program with an NPU address from the server, and a job
 * (SUBMIT) is run by the server on the NPU's cores. The program then needs
 * I/O privilege, for the DMA memory: "runio rknn_load ...".
 *
 * Without the server each request is written down in readable form and
 * refused:
 *
 *   rknpu_dev: open("/dev/dri/card0", O_RDWR) -> ENOENT
 *
 * With the server the log is quiet unless something fails (-v: all of it).
 * The names of the requests are those of the Linux driver's public
 * interface (rknpu_ioctl.h, GPL-2.0, in Rockchip's kernel:
 * https://github.com/rockchip-linux/kernel/blob/develop-5.10/drivers/rknpu/include/rknpu_ioctl.h)
 * and of DRM (drm.h); the structures are written out again below.
 *
 * rknpu_dev_fake = 1 (rknn_load --fake-dev) is a stand-in for the driver, to
 * see what the runtime asks once it finds one: the nodes in /dev/dri exist
 * and can be opened, the DRM driver is called "rknpu" and names its version,
 * memory objects are ordinary memory. There is still no NPU behind it: a job
 * (SUBMIT) fails with ENODEV. rknpu_dev_fake = 2 (--fake-dev=rknpu) is the
 * same as the driver's other form, without DRM: one node, /dev/rknpu.
 *
 * Results are Linux's: an errno as a negative number.
 */
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include "glibc.h"
#include "rknpu_msg.h"

int rknpu_dev_fake;

/* devrknpu, if it runs: asked for once, at the first request. */
static int server = -1, server_asked;
static struct rocket_info server_info;
static void server_cleanup(void);
static int have_server(void)
{
    if (!server_asked) {
        server_asked = 1;
        if (!rknpu_dev_fake && (server = open("/dev/rknpu", O_RDWR)) >= 0) {
            if (devctl(server, DCMD_ROCKET_INFO, &server_info, sizeof(server_info), 0) != 0) {
                close(server);
                server = -1;
            }
        }
    }
    return server >= 0;
}
#define PRESENT()   (rknpu_dev_fake || have_server())
#define FAKED(ok)   ((ok) && rknpu_dev_fake ? " (faked)" : "")

#define L_ENOENT    2
#define L_EBADF     9
#define L_ENODEV    19
#define L_ENOMEM    12
#define L_EINVAL    22
#define L_ENOTTY    25
#define L_ETIMEDOUT 110

#define FD_BASE     0x4000              /* descriptors of ours: FD_BASE + slot */
#define MAX_FDS     64
static struct { int used; int mem; char path[48]; } fds[MAX_FDS];    /* mem: handle of a memory object's dma-buf */
static int requests;

/* ---- the public interface of Linux's rknpu driver ------------------------------------- */

#define DRM_COMMAND_BASE    0x40
#define RKNPU_ACTION        0x00
#define RKNPU_SUBMIT        0x01
#define RKNPU_MEM_CREATE    0x02
#define RKNPU_MEM_MAP       0x03
#define RKNPU_MEM_DESTROY   0x04
#define RKNPU_MEM_SYNC      0x05

struct rknpu_action { uint32_t flags, value; };
struct rknpu_mem_create {
    uint32_t handle, flags;
    uint64_t size, obj_addr, dma_addr, sram_size;
    int32_t  iommu_domain_id;
    uint32_t core_mask;
};
struct rknpu_mem_map { uint32_t handle, reserved; uint64_t offset; };
struct rknpu_mem_destroy { uint32_t handle, reserved; uint64_t obj_addr; };
struct rknpu_mem_sync { uint32_t flags, reserved; uint64_t obj_addr, offset, size; };
struct rknpu_subcore_task { uint32_t task_start, task_number; };
struct rknpu_submit {
    uint32_t flags, timeout, task_start, task_number, task_counter;
    int32_t  priority;
    uint64_t task_obj_addr;
    uint32_t iommu_domain_id, reserved;
    uint64_t task_base_addr;
    int64_t  hw_elapse_time;
    uint32_t core_mask;
    int32_t  fence_fd;
    struct rknpu_subcore_task subcore_task[5];
};

static const char *const action_names[] = {
    "GET_HW_VERSION", "GET_DRV_VERSION", "GET_FREQ", "SET_FREQ", "GET_VOLT", "SET_VOLT", "ACT_RESET",
    "GET_BW_PRIORITY", "SET_BW_PRIORITY", "GET_BW_EXPECT", "SET_BW_EXPECT", "GET_BW_TW", "SET_BW_TW",
    "ACT_CLR_TOTAL_RW_AMOUNT", "GET_DT_WR_AMOUNT", "GET_DT_RD_AMOUNT", "GET_WT_RD_AMOUNT",
    "GET_TOTAL_RW_AMOUNT", "GET_IOMMU_EN", "SET_PROC_NICE", "POWER_ON", "POWER_OFF",
    "GET_TOTAL_SRAM_SIZE", "GET_FREE_SRAM_SIZE", "GET_IOMMU_DOMAIN_ID", "SET_IOMMU_DOMAIN_ID",
};

/* DRM's own requests a client makes of any driver (drm.h) */
struct drm_version {
    int     major, minor, patchlevel;
    size_t  name_len;
    char   *name;
    size_t  date_len;
    char   *date;
    size_t  desc_len;
    char   *desc;
};

static const char *drm_name(unsigned nr)
{
    switch (nr) {
    case 0x00: return "DRM_IOCTL_VERSION";
    case 0x01: return "DRM_IOCTL_GET_UNIQUE";
    case 0x07: return "DRM_IOCTL_SET_VERSION";
    case 0x09: return "DRM_IOCTL_GEM_CLOSE";
    case 0x0a: return "DRM_IOCTL_GEM_FLINK";
    case 0x0b: return "DRM_IOCTL_GEM_OPEN";
    case 0x0c: return "DRM_IOCTL_GET_CAP";
    case 0x0d: return "DRM_IOCTL_SET_CLIENT_CAP";
    case 0x2d: return "DRM_IOCTL_PRIME_HANDLE_TO_FD";
    case 0x2e: return "DRM_IOCTL_PRIME_FD_TO_HANDLE";
    case DRM_COMMAND_BASE + RKNPU_ACTION:      return "DRM_IOCTL_RKNPU_ACTION";
    case DRM_COMMAND_BASE + RKNPU_SUBMIT:      return "DRM_IOCTL_RKNPU_SUBMIT";
    case DRM_COMMAND_BASE + RKNPU_MEM_CREATE:  return "DRM_IOCTL_RKNPU_MEM_CREATE";
    case DRM_COMMAND_BASE + RKNPU_MEM_MAP:     return "DRM_IOCTL_RKNPU_MEM_MAP";
    case DRM_COMMAND_BASE + RKNPU_MEM_DESTROY: return "DRM_IOCTL_RKNPU_MEM_DESTROY";
    case DRM_COMMAND_BASE + RKNPU_MEM_SYNC:    return "DRM_IOCTL_RKNPU_MEM_SYNC";
    }
    return "?";
}

/* ---- the log ------------------------------------------------------------------------------ */

static const char *err_name(long r)
{
    switch (-r) {
    case L_ENOENT: return "ENOENT";
    case L_EBADF:  return "EBADF";
    case L_ENODEV: return "ENODEV";
    case L_EINVAL: return "EINVAL";
    case L_ENOTTY: return "ENOTTY";
    case L_ENOMEM: return "ENOMEM";
    case L_ETIMEDOUT: return "ETIMEDOUT";
    }
    return "error";
}

static int note_this;                    /* the request being noted is one to the driver itself */
static void note(long result, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void note(long result, const char *fmt, ...)
{
    char line[560];
    va_list ap;
    __atomic_fetch_add(&requests, 1, __ATOMIC_SEQ_CST);
    /* with the server: only what failed in a way that matters */
    if (server >= 0 && !glibc_verbose && !(note_this && result < 0 && result > -4096))
        return;
    int n = snprintf(line, sizeof(line), "rknpu_dev: ");
    va_start(ap, fmt);
    n += vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof(line) - 32)
        n = (int)sizeof(line) - 32;
    if (result < 0 && result > -4096)
        snprintf(line + n, sizeof(line) - (size_t)n, " -> %s\n", err_name(result));
    else
        snprintf(line + n, sizeof(line) - (size_t)n, " -> 0x%lx\n", (unsigned long)result);
    fputs(line, stderr);                        /* one write, and no limit on the line as fprintf has */
}

int rknpu_dev_requests(void)
{
    return requests;
}

static const char *open_mode(int flags)
{
    static const char *const m[] = { "O_RDONLY", "O_WRONLY", "O_RDWR", "O_ACCMODE" };
    return m[flags & 3];
}

/* An ioctl request number taken apart: direction, type, number, size. */
static void describe_ioctl(char *out, size_t size, unsigned long request, const void *arg)
{
    unsigned nr = request & 0xff, type = (request >> 8) & 0xff, len = (request >> 16) & 0x3fff;
    unsigned dir = (unsigned)(request >> 30) & 3;
    static const char *const dirs[] = { "IO", "IOW", "IOR", "IOWR" };
    int n;

    if (type == 'd')
        n = snprintf(out, size, "0x%lx = DRM_%s(0x%x, %u) %s", request, dirs[dir], nr, len, drm_name(nr));
    else if (type == 'r' && nr <= RKNPU_MEM_SYNC)
        n = snprintf(out, size, "0x%lx = RKNPU_%s(0x%x, %u) IOCTL_RKNPU_%s", request, dirs[dir], nr, len,
                     drm_name(DRM_COMMAND_BASE + nr) + sizeof("DRM_IOCTL_RKNPU_") - 1);
    else if (type == 'H' && nr == 0)
        n = snprintf(out, size, "0x%lx = _%s('H', 0, %u) DMA_HEAP_IOCTL_ALLOC", request, dirs[dir], len);
    else if (type == 'b' && nr == 0)
        n = snprintf(out, size, "0x%lx = _%s('b', 0, %u) DMA_BUF_IOCTL_SYNC", request, dirs[dir], len);
    else if (type == 'T')
        n = snprintf(out, size, "0x%lx (a terminal request, 'T' 0x%x)", request, nr);
    else
        n = snprintf(out, size, "0x%lx = _%s('%c' 0x%x, 0x%x, %u)", request, dirs[dir],
                     type >= 32 && type < 127 ? (int)type : '?', type, nr, len);
    if (n < 0 || (size_t)n >= size || !arg || (type != 'd' && type != 'r'))
        return;
    out += n;
    size -= (size_t)n;

    /* the driver's own requests, with what the caller put in */
    unsigned cmd = type == 'd' ? nr - DRM_COMMAND_BASE : nr;
    if (type == 'd' && nr < DRM_COMMAND_BASE)
        return;
    switch (cmd) {
    case RKNPU_ACTION: {
        const struct rknpu_action *a = arg;
        snprintf(out, size, " {flags=%u %s, value=%u}", a->flags,
                 a->flags < sizeof(action_names) / sizeof(action_names[0]) ? action_names[a->flags] : "?", a->value);
        break;
    }
    case RKNPU_MEM_CREATE: {
        const struct rknpu_mem_create *m = arg;
        snprintf(out, size, " {flags=0x%x, size=%lu, sram_size=%lu, iommu_domain_id=%d, core_mask=0x%x}", m->flags,
                 (unsigned long)m->size, (unsigned long)m->sram_size, m->iommu_domain_id, m->core_mask);
        break;
    }
    case RKNPU_MEM_MAP: {
        const struct rknpu_mem_map *m = arg;
        snprintf(out, size, " {handle=%u}", m->handle);
        break;
    }
    case RKNPU_MEM_DESTROY: {
        const struct rknpu_mem_destroy *m = arg;
        snprintf(out, size, " {handle=%u, obj_addr=0x%lx}", m->handle, (unsigned long)m->obj_addr);
        break;
    }
    case RKNPU_MEM_SYNC: {
        const struct rknpu_mem_sync *m = arg;
        snprintf(out, size, " {flags=0x%x, obj_addr=0x%lx, offset=%lu, size=%lu}", m->flags,
                 (unsigned long)m->obj_addr, (unsigned long)m->offset, (unsigned long)m->size);
        break;
    }
    case RKNPU_SUBMIT: {
        const struct rknpu_submit *s = arg;
        snprintf(out, size, " {flags=0x%x, timeout=%u, task_start=%u, task_number=%u, priority=%d, "
                 "task_obj_addr=0x%lx, task_base_addr=0x%lx, core_mask=0x%x, fence_fd=%d, "
                 "subcore_task={%u+%u, %u+%u, %u+%u, %u+%u, %u+%u}}", s->flags, s->timeout,
                 s->task_start, s->task_number, s->priority, (unsigned long)s->task_obj_addr,
                 (unsigned long)s->task_base_addr, s->core_mask, s->fence_fd,
                 s->subcore_task[0].task_start, s->subcore_task[0].task_number,
                 s->subcore_task[1].task_start, s->subcore_task[1].task_number,
                 s->subcore_task[2].task_start, s->subcore_task[2].task_number,
                 s->subcore_task[3].task_start, s->subcore_task[3].task_number,
                 s->subcore_task[4].task_start, s->subcore_task[4].task_number);
        break;
    }
    }
}

/* ---- paths ------------------------------------------------------------------------------- */

static int under(const char *path, const char *dir)
{
    size_t n = strlen(dir);
    return !strncmp(path, dir, n) && (path[n] == 0 || path[n] == '/');
}

int rknpu_dev_path(const char *path)
{
    if (under(path, "/proc/boot"))              /* NSK's image file system */
        return 0;
    return under(path, "/dev") || under(path, "/sys") || under(path, "/proc");
}

int rknpu_dev_fd(int fd)
{
    return fd >= FD_BASE && fd < FD_BASE + MAX_FDS && fds[fd - FD_BASE].used;
}

/* What --fake-dev says is there: 1 a directory, 2 a device node. */
static int fake_kind(const char *path)
{
    if (!PRESENT())
        return 0;
    if (rknpu_dev_fake == 2)                    /* the driver without DRM: one node */
        return !strcmp(path, "/dev") ? 1 : !strcmp(path, "/dev/rknpu") ? 2 : 0;
    if (!strcmp(path, "/dev") || !strcmp(path, "/dev/dri") || !strcmp(path, "/dev/dri/"))
        return 1;
    if (!strcmp(path, "/dev/dri/card0") || !strcmp(path, "/dev/dri/renderD128"))
        return 2;
    return 0;
}

static int new_fd(const char *path, int mem)
{
    for (int i = 0; i < MAX_FDS; i++)
        if (!fds[i].used) {
            fds[i].used = 1;
            fds[i].mem = mem;
            snprintf(fds[i].path, sizeof(fds[i].path), "%s", path);
            return FD_BASE + i;
        }
    return -24;                                 /* EMFILE */
}

int rknpu_dev_open(const char *path, int flags)
{
    int r = -L_ENOENT;
    if (fake_kind(path) == 2)
        r = new_fd(path, 0);
    note(r, "open(\"%s\", %s)%s", path, open_mode(flags), FAKED(r >= 0));
    return r;
}

int rknpu_dev_stat(const char *path, struct g_stat *st)
{
    int kind = fake_kind(path);
    memset(st, 0, sizeof(*st));
    if (kind) {
        st->st_mode = kind == 1 ? (S_IFDIR | 0755) : (S_IFCHR | 0666);
        st->st_rdev = (226UL << 8) | (strstr(path, "render") ? 128 : 0);
        st->st_nlink = 1;
    }
    note(kind ? 0 : -L_ENOENT, "stat or access(\"%s\")%s", path, FAKED(kind));
    return kind ? 0 : -L_ENOENT;
}

int rknpu_dev_readdir(const char *path, int index, struct g_dirent *de)
{
    static const char *const dri[] = { "card0", "renderD128" };
    if (PRESENT() && rknpu_dev_fake != 2 && (!strcmp(path, "/dev/dri") || !strcmp(path, "/dev/dri/")) && index < 2) {
        de->d_ino = (uint64_t)index + 2;
        de->d_type = G_DT_CHR;
        snprintf(de->d_name, sizeof(de->d_name), "%s", dri[index]);
        note(0, "readdir(\"%s\") = \"%s\"%s", path, dri[index], FAKED(1));
        return 0;
    }
    return -L_ENOENT;
}

int rknpu_dev_readlink(const char *path, char *buf, size_t size)
{
    (void)buf; (void)size;
    note(-L_ENOENT, "readlink(\"%s\")", path);
    return -L_ENOENT;
}

/* ---- descriptors ---------------------------------------------------------------------------- */

static const char *fd_path(int fd)
{
    return rknpu_dev_fd(fd) ? fds[fd - FD_BASE].path : "not a device";
}

int rknpu_dev_close(int fd)
{
    note(0, "close(%s)", fd_path(fd));
    fds[fd - FD_BASE].used = 0;
    return 0;
}

long rknpu_dev_read(int fd, void *buf, size_t n)
{
    (void)buf;
    note(-L_ENODEV, "read(%s, %lu bytes)", fd_path(fd), (unsigned long)n);
    return -L_ENODEV;
}

long rknpu_dev_write(int fd, const void *buf, size_t n)
{
    (void)buf;
    note(-L_ENODEV, "write(%s, %lu bytes)", fd_path(fd), (unsigned long)n);
    return -L_ENODEV;
}

/* The driver's requests answered. With devrknpu: memory objects are DMA
 * memory of this program (contiguous, cached) that the server has given an
 * NPU address; a job goes to the server. With --fake-dev: versions as an
 * RK3588 with driver 0.9.8 gives them, "memory objects" that are ordinary
 * memory with a made-up device address, and no NPU: a job fails with
 * ENODEV. Power and tuning requests are accepted and ignored in both. */
#define MAX_MEMS 128
static struct { void *addr; size_t size; uint32_t npu; int dma; } mems[MAX_MEMS];      /* handle = index + 1 */
static uint64_t fake_dma = 0x10000000;

static int mem_of(uint64_t obj_addr)
{
    for (int i = 0; i < MAX_MEMS; i++)
        if (mems[i].addr && (uint64_t)mems[i].addr == obj_addr)
            return i;
    return -1;
}

static void mem_release(int i)
{
    if (mems[i].dma) {
        struct rocket_map map = { 0, (uint32_t)mems[i].size, mems[i].npu };
        devctl(server, DCMD_ROCKET_UNMAP, &map, sizeof(map), 0);
        nsk_dma_free(mems[i].addr, mems[i].size);       /* only now: the NPU can no longer reach it */
    } else {
        munmap(mems[i].addr, mems[i].size);
    }
    mems[i].addr = 0;
}

/* DMA memory that is not given back stays lost when a program ends: what
 * the runtime has not destroyed by then is released here. Registered before
 * main(), so that it runs after everything else at exit(): the runtime's
 * own destructors destroy what a program left open, and must find it. */
__attribute__((constructor)) static void server_cleanup_register(void)
{
    atexit(server_cleanup);
}

static void server_cleanup(void)
{
    if (server < 0)
        return;
    for (int i = 0; i < MAX_MEMS; i++)
        if (mems[i].addr && mems[i].dma)
            mem_release(i);
}

/* A task as the runtime writes it into its task object (struct rknpu_task). */
struct rknpu_task {
    uint32_t flags, op_idx, enable_mask, int_mask, int_clear, int_status, regcfg_amount, regcfg_offset;
    uint64_t regcmd_addr;
} __attribute__((packed));

/* A job: what the vendor driver does with a submit (rknpu_job.c), up to the
 * registers, which are devrknpu's. Each core in core_mask gets a range of
 * the tasks in the task object; none named means one core, the first. */
static long server_submit(struct rknpu_submit *s)
{
    int obj = mem_of(s->task_obj_addr);
    uint32_t mask = s->core_mask & 7 ? s->core_mask & 7 : 1;
    int use = (int)(mask & 1) + (int)(mask >> 1 & 1) + (int)(mask >> 2 & 1);
    uint32_t start[RKNPU_RUN_CORES] = { 0 }, number[RKNPU_RUN_CORES] = { 0 };
    uint64_t us = 0;

    if (obj < 0 || !(s->flags & 1)) {           /* RKNPU_JOB_PC: the only mode an RK3588's runtime uses */
        fprintf(stderr, "rknpu_dev: a job %s\n", obj < 0 ? "whose task object is not a memory object" :
                "that is not in PC mode: not supported");
        return -L_EINVAL;
    }
    struct rknpu_task *tasks = mems[obj].addr;
    size_t ntasks = mems[obj].size / sizeof(*tasks);
    for (int i = 0; i < RKNPU_RUN_CORES; i++) {
        if (!(mask & (1u << i)))
            continue;
        const struct rknpu_subcore_task *part = &s->subcore_task[use == 3 ? i + 2 : i];
        start[i] = part->task_start;
        number[i] = part->task_number;
        if ((size_t)start[i] + number[i] > ntasks)
            return -L_EINVAL;
    }
    for (uint32_t round = 0;; round++) {        /* a chain holds 4095 tasks: longer ranges in parts */
        struct rknpu_run run;
        struct rknpu_task *last[RKNPU_RUN_CORES] = { 0 };
        int any = 0;
        memset(&run, 0, sizeof(run));
        run.flags = s->flags & 4 ? RKNPU_RUN_PINGPONG : 0;      /* RKNPU_JOB_PINGPONG */
        run.timeout_ms = s->timeout;
        run.task_base = (uint32_t)s->task_base_addr;
        for (int i = 0; i < RKNPU_RUN_CORES; i++) {
            if (number[i] <= round * RKNPU_RUN_MAX_TASKS)
                continue;
            uint32_t n = number[i] - round * RKNPU_RUN_MAX_TASKS;
            struct rknpu_task *first = &tasks[start[i] + round * RKNPU_RUN_MAX_TASKS];
            if (n > RKNPU_RUN_MAX_TASKS)
                n = RKNPU_RUN_MAX_TASKS;
            last[i] = first + n - 1;
            run.core[i].tasks = n;
            run.core[i].regcmd = (uint32_t)first->regcmd_addr;
            run.core[i].amount = first->regcfg_amount;
            run.core[i].int_clear = first->int_mask;
            run.core[i].int_mask = last[i]->int_mask;
            any = 1;
        }
        if (!any)
            break;
        int e = devctl(server, DCMD_RKNPU_RUN, &run, sizeof(run), 0);
        for (int i = 0; i < RKNPU_RUN_CORES; i++)
            if (last[i] && !e)
                last[i]->int_status = run.core[i].int_status;
        if (e || run.failed) {
            fprintf(stderr, "rknpu_dev: the job failed: %s\n", e ? "devrknpu does not answer" : run.error);
            s->task_counter = 0;
            for (int i = 0; i < RKNPU_RUN_CORES && !e; i++)
                if (last[i] && !s->task_counter)
                    s->task_counter = run.core[i].task_counter;
            return e ? -L_ENODEV : -L_ETIMEDOUT;
        }
        us += run.hw_us;
    }
    s->task_counter = s->task_number;
    s->hw_elapse_time = (int64_t)us * 1000;
    return 0;
}

static long answer_rknpu(unsigned cmd, void *arg)
{
    switch (cmd) {
    case RKNPU_ACTION: {
        struct rknpu_action *a = arg;
        switch (a->flags) {
        case 0:  a->value = server >= 0 ? server_info.version : 0x46495245; break;      /* GET_HW_VERSION */
        case 1:  a->value = 908; break;                 /* GET_DRV_VERSION: 0.9.8 */
        case 18: a->value = server >= 0 ? server_info.iommu : 1; break;                 /* GET_IOMMU_EN */
        case 3: case 5: case 6: case 8: case 10: case 12: case 13: case 19: case 20: case 21: case 25:
            break;                                      /* SET_x, ACT_x, POWER_x: accepted */
        default: a->value = 0; break;                   /* the other GET_x: 0 */
        }
        return 0;
    }
    case RKNPU_MEM_CREATE: {
        struct rknpu_mem_create *m = arg;
        size_t size = (m->size + 4095) & ~4095UL;
        for (int i = 0; i < MAX_MEMS; i++) {
            if (mems[i].addr)
                continue;
            void *p = MAP_FAILED;
            if (size && server >= 0) {
                uint64_t phys = 0;
                struct rocket_map map;
                if ((p = nsk_dma_alloc_cached(size, &phys)) == MAP_FAILED) {
                    fprintf(stderr, "rknpu_dev: no DMA memory for an object of %lu bytes%s\n", (unsigned long)size,
                            size > (64ul << 20) ? ": above 64 MiB, the kernel's limit for one piece" :
                            " (the program must be started with runio)");
                    return -L_ENOMEM;
                }
                map = (struct rocket_map){ phys, (uint32_t)size, 0 };
                if (devctl(server, DCMD_ROCKET_MAP, &map, sizeof(map), 0) != 0) {
                    fprintf(stderr, "rknpu_dev: devrknpu has no NPU address left for %lu bytes\n", (unsigned long)size);
                    nsk_dma_free(p, size);
                    return -L_ENOMEM;
                }
                mems[i].npu = map.address;
                mems[i].dma = 1;
                m->dma_addr = map.address;              /* where the NPU sees it */
            } else if (size) {
                if ((p = mmap(0, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, NOFD, 0)) == MAP_FAILED)
                    return -L_ENOMEM;
                mems[i].dma = 0;
                m->dma_addr = fake_dma;                 /* where the NPU would see it */
                fake_dma += size;
            } else {
                return -L_EINVAL;
            }
            mems[i].addr = p;
            mems[i].size = size;
            m->handle = (uint32_t)i + 1;
            m->size = size;
            m->obj_addr = (uint64_t)p;                  /* on Linux: a kernel pointer, opaque to the caller */
            return 0;
        }
        return -L_ENOMEM;
    }
    case RKNPU_MEM_MAP: {
        struct rknpu_mem_map *m = arg;
        if (!m->handle || m->handle > MAX_MEMS || !mems[m->handle - 1].addr)
            return -L_ENOENT;
        m->offset = (uint64_t)m->handle << 32;          /* what to give mmap() as the offset */
        return 0;
    }
    case RKNPU_MEM_DESTROY: {
        struct rknpu_mem_destroy *m = arg;
        if (!m->handle || m->handle > MAX_MEMS || !mems[m->handle - 1].addr)
            return -L_ENOENT;
        mem_release((int)m->handle - 1);
        return 0;
    }
    case RKNPU_MEM_SYNC: {
        /* to the device or from it: either way the cache's copy is written
         * out and forgotten */
        struct rknpu_mem_sync *m = arg;
        int i = mem_of(m->obj_addr);
        if (i >= 0 && mems[i].dma && m->offset < mems[i].size) {
            size_t n = m->size < mems[i].size - m->offset ? m->size : mems[i].size - m->offset;
            nsk_dma_sync((char *)mems[i].addr + m->offset, n);
        }
        return 0;
    }
    case RKNPU_SUBMIT:
        if (server >= 0)
            return server_submit(arg);
        break;
    }
    return -L_ENODEV;
}

long rknpu_dev_ioctl(int fd, unsigned long request, void *arg)
{
    char what[400];
    unsigned nr = request & 0xff, type = (request >> 8) & 0xff;
    long r = -L_ENODEV;
    int present = PRESENT();

    describe_ioctl(what, sizeof(what), request, arg);
    if (present && type == 'd' && nr == 0x00 && arg) {
        /* DRM_IOCTL_VERSION: which driver is behind this node */
        struct drm_version *v = arg;
        static const char name[] = "rknpu", date[] = "20240828", desc[] = "RKNPU driver";
        v->major = 0; v->minor = 9; v->patchlevel = 8;
        if (v->name && v->name_len) memcpy(v->name, name, v->name_len < 5 ? v->name_len : 5);
        if (v->date && v->date_len) memcpy(v->date, date, v->date_len < 8 ? v->date_len : 8);
        if (v->desc && v->desc_len) memcpy(v->desc, desc, v->desc_len < 12 ? v->desc_len : 12);
        v->name_len = 5; v->date_len = 8; v->desc_len = 12;
        r = 0;
    } else if (present && type == 'd' && nr == 0x01 && arg) {
        /* DRM_IOCTL_GET_UNIQUE: the device's name on its bus */
        struct { size_t len; char *text; } *u = arg;
        static const char name[] = "fdab0000.npu";
        if (u->text && u->len) memcpy(u->text, name, u->len < 12 ? u->len : 12);
        u->len = 12;
        r = 0;
    } else if (present && type == 'd' && nr == 0x07 && arg) {
        /* DRM_IOCTL_SET_VERSION: the interface versions; 1.4 is what DRM has */
        int *v = arg;
        v[0] = 1; v[1] = 4; v[2] = 0; v[3] = 9;
        r = 0;
    } else if (present && type == 'd' && nr == 0x0a && arg) {
        /* DRM_IOCTL_GEM_FLINK {handle, name}: a global name for a memory object */
        uint32_t *f = arg;
        f[1] = f[0];
        r = 0;
    } else if (present && type == 'd' && nr == 0x2d && arg) {
        /* DRM_IOCTL_PRIME_HANDLE_TO_FD {handle, flags, fd}: the object as a
         * dma-buf, a descriptor that can be mapped and passed on */
        struct { uint32_t handle, flags; int32_t fd; } *h = arg;
        if (h->handle && h->handle <= MAX_MEMS && mems[h->handle - 1].addr) {
            char name[32];
            snprintf(name, sizeof(name), "dma-buf of handle %u", h->handle);
            int nfd = new_fd(name, (int)h->handle);
            if (nfd >= 0) {
                h->fd = nfd;
                r = 0;
            }
        }
    } else if (present && type == 'b' && fds[fd - FD_BASE].mem) {
        r = 0;                                  /* DMA_BUF_IOCTL_SYNC: nothing to do for plain memory */
    } else if (present && arg && (type == 'd' ? nr >= DRM_COMMAND_BASE : type == 'r')) {
        r = answer_rknpu(type == 'd' ? nr - DRM_COMMAND_BASE : nr, arg);
    }
    note_this = 1;
    note(r, "ioctl(%s, %s)%s", fd_path(fd), what, FAKED(r == 0));
    note_this = 0;
    return r;
}

void rknpu_dev_note_ioctl(int fd, unsigned long request, void *arg)
{
    char what[256];
    describe_ioctl(what, sizeof(what), request, arg);
    note(-L_ENOTTY, "ioctl(descriptor %d, %s)", fd, what);
}

long rknpu_dev_mmap(size_t len, int prot, int flags, int fd, long offset)
{
    long r = -L_ENODEV;
    unsigned long handle = (unsigned long)offset >> 32;         /* the offset MEM_MAP gave */
    if (rknpu_dev_fd(fd) && fds[fd - FD_BASE].mem)              /* or the object's dma-buf */
        handle = (unsigned long)fds[fd - FD_BASE].mem;
    if (PRESENT() && handle && handle <= MAX_MEMS && mems[handle - 1].addr && len <= mems[handle - 1].size)
        r = (long)mems[handle - 1].addr;
    note(r, "mmap(%s, offset 0x%lx, %lu bytes, prot 0x%x, flags 0x%x)%s", fd_path(fd),
         (unsigned long)offset, (unsigned long)len, prot, flags, FAKED(r > 0));
    return r;
}

/* 1: the address is a device mapping (it stays until MEM_DESTROY) */
int rknpu_dev_munmap(void *addr, size_t len)
{
    (void)len;
    for (int i = 0; i < MAX_MEMS; i++)
        if (mems[i].addr && addr == mems[i].addr)
            return 1;
    return 0;
}

int rknpu_dev_poll(struct g_pollfd *pfds, int n, int timeout)
{
    note(-L_ENODEV, "poll(%d descriptors, first %s, timeout %d ms)", n, n ? fd_path(pfds[0].fd) : "-", timeout);
    return -L_ENODEV;
}
