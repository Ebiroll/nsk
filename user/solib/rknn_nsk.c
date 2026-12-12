/* Rockchip's RKNN API as functions of the program: see rknn_nsk.h.
 *
 * Each rknn_ name is a three-instruction function here that jumps through
 * a pointer, so that it fits any argument list; rknn_nsk_load() fills the
 * pointers in from the loaded library. */
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>
#include <nsk.h>
#include "neutrino.h"
#include "solib.h"
#include "glibc.h"
#include "rknn_nsk.h"

#define RKNN_API(F) \
    F(rknn_init) F(rknn_dup_context) F(rknn_destroy) F(rknn_query) F(rknn_inputs_set) \
    F(rknn_set_batch_core_num) F(rknn_set_core_mask) F(rknn_run) F(rknn_wait) F(rknn_outputs_get) \
    F(rknn_outputs_release) F(rknn_create_mem) F(rknn_create_mem2) F(rknn_create_mem_from_fd) \
    F(rknn_create_mem_from_phys) F(rknn_destroy_mem) F(rknn_set_weight_mem) F(rknn_set_internal_mem) \
    F(rknn_set_io_mem) F(rknn_set_input_shape) F(rknn_set_input_shapes) F(rknn_mem_sync) \
    F(rknn_register_custom_ops) F(rknn_custom_op_get_op_attr) F(rknn_get_device_properties) \
    F(rknn_matmul_create) F(rknn_matmul_run) F(rknn_matmul_destroy)

static long not_loaded(void)
{
    fprintf(stderr, "rknn: the runtime is not loaded: call rknn_nsk_load() first\n");
    return -1;                                  /* RKNN_ERR_FAIL */
}

#define POINTER(name) void *rknn_nsk_fn_##name = (void *)not_loaded;
RKNN_API(POINTER)
#define JUMP(name) __asm__(".text\n.globl " #name "\n.type " #name ", %function\n" #name ":\n" \
                           "    adrp x16, rknn_nsk_fn_" #name "\n" \
                           "    ldr  x16, [x16, :lo12:rknn_nsk_fn_" #name "]\n" \
                           "    br   x16\n.size " #name ", . - " #name "\n");
RKNN_API(JUMP)

static const struct { const char *name; void **at; } api[] = {
#define ENTRY(name) { #name, &rknn_nsk_fn_##name },
    RKNN_API(ENTRY)
};

/* the C library names the table (glibc_tab.c) stands in for */
static const char *const provided[] = {
    "libc.so.6", "libm.so.6", "libpthread.so.0", "libdl.so.2", "librt.so.1", "ld-linux-aarch64.so.1", 0
};

static char error[200];
static int loaded;

const char *rknn_nsk_error(void)
{
    return error;
}

struct call { int (*fn)(void *); void *arg; int result; };

static void *call_thread(void *p)
{
    struct call *c = p;
    solib_thread_attach();
    c->result = c->fn(c->arg);
    return 0;
}

int rknn_nsk_call(int (*fn)(void *arg), void *arg)
{
    struct call c = { fn, arg, -1 };
    pthread_attr_t attr;
    pthread_t t;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 960 * 1024);
    attr.__flags |= NSK_THREAD_FPU;
    if (pthread_create(&t, &attr, call_thread, &c) != 0)
        return -1;
    pthread_join(t, 0);
    return c.result;
}

static int there(const char *dir)
{
    char path[96];
    snprintf(path, sizeof(path), "%s/librknnrt.so", dir);
    int fd = open(path, O_RDONLY);
    if (fd >= 0)
        close(fd);
    return fd >= 0;
}

static int load(void *arg)
{
    const char *dir = arg;
    if (!dir)
        dir = there("/sd/rknn") ? "/sd/rknn" : "/lib/rknn";
    if (!there(dir)) {
        snprintf(error, sizeof(error), "no %s/librknnrt.so: the runtime is not part of NSK, see docs/RKNN.md", dir);
        return -1;
    }
    solib_set_fallback(glibc_lookup);
    struct solib *rk = solib_load_deps(dir, "librknnrt.so", provided);
    if (!rk) {
        snprintf(error, sizeof(error), "%s", solib_error());
        return -1;
    }
    int bad = solib_link();
    if (bad) {
        snprintf(error, sizeof(error), "%d symbols the libraries need are not there (rknn_load lists them)", bad);
        return -1;
    }
    solib_run_init();
    for (size_t i = 0; i < sizeof(api) / sizeof(api[0]); i++) {
        void *f = solib_sym(rk, api[i].name);
        if (f)                                  /* an older runtime lacks the newer ones */
            *api[i].at = f;
    }
    loaded = 1;
    return 0;
}

int rknn_nsk_load(const char *dir)
{
    if (loaded)
        return 0;
    return rknn_nsk_call(load, (void *)dir);
}
