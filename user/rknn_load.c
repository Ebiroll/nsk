/*
 * rknn_load: bring Rockchip's RKNN runtime (librknnrt.so, a closed Linux
 * library for the RK3588's NPU) into an NSK program and call it.
 *
 * The runtime and the two GNU libraries it needs are loaded from files as
 * they are, by user/solib: the loader (solib.c), a glibc for them on top of
 * NSK's C library (glibc_*.c), and the device layer (rknpu_dev.c), which
 * passes what the runtime asks of the NPU driver to devrknpu if that runs
 * (then start this with runio), and otherwise writes it down and refuses it.
 * See docs/RKNN.md. The files are not part of NSK: tools/get-rknn.sh.
 */
#ifdef __USAGE
%C - load Rockchip's RKNN runtime (librknnrt.so) and call it

%C [--lib <dir>] [--model <file.rknn>] [--fake-dev[=rknpu]] [--run] [--input <file>] [--loops <n>] [--core-mask <m>] [--env NAME=value] [-v]

    --lib <dir>     where librknnrt.so, libstdc++.so.6 and libgcc_s.so.1 are
                    (default: /sd/rknn, then /lib/rknn)
    --model <file>  the model for rknn_init(); without it, bytes that are no model
    --fake-dev      a stand-in for the NPU's Linux driver: device nodes, versions and
                    memory objects, but no NPU. Shows what the runtime asks of a driver
    --fake-dev=rknpu  the same as /dev/rknpu, the driver's form without DRM
    --run           after a successful rknn_init(): one rknn_run() on a grey picture,
                    and the five largest values of the first output
    --input <file>  --run on this picture: the input tensor's bytes as they are
                    (for a 224x224 classifier: 150528 bytes, RGB)
    --loops <n>     --run n times, and the time of a run
    --core-mask <m> rknn_set_core_mask(m) before the runs: 1, 2, 4 one core,
                    3 cores 0 and 1, 7 all three (default: the runtime chooses)
    --env N=value   an environment variable for the libraries (RKNN_LOG_LEVEL=5)
    -v              also show the files and variables the libraries ask for

Prints what was loaded and linked, runs the libraries' constructors, tests
C++ exceptions inside them, then calls rknn_init(), rknn_query() and
rknn_destroy(). Every request the runtime makes of the NPU's Linux driver
is shown as a line "rknpu_dev: ...". See docs/RKNN.md.
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>
#include <time.h>
#include <nsk.h>
#include "neutrino.h"
#include "solib/solib.h"
#include "solib/glibc.h"

/* rknn_api.h, as far as it is used here */
typedef uint64_t rknn_context;
#define RKNN_QUERY_IN_OUT_NUM   0
#define RKNN_QUERY_SDK_VERSION  5
struct rknn_sdk_version { char api_version[256], drv_version[256]; };
struct rknn_input_output_num { uint32_t n_input, n_output; };
struct rknn_tensor_attr {
    uint32_t index, n_dims, dims[16];
    char     name[256];
    uint32_t n_elems, size;
    int      fmt, type, qnt_type;
    int8_t   fl;
    int32_t  zp;
    float    scale;
    uint32_t w_stride, size_with_stride;
    uint8_t  pass_through;
    uint32_t h_stride;
};
struct rknn_input {
    uint32_t index;
    void    *buf;
    uint32_t size;
    uint8_t  pass_through;
    int      type, fmt;             /* RKNN_TENSOR_UINT8 3, RKNN_TENSOR_NHWC 1 */
};
#define RKNN_QUERY_INPUT_ATTR   1
typedef int (*rknn_inputs_set_fn)(rknn_context ctx, uint32_t n, struct rknn_input *inputs);
typedef int (*rknn_run_fn)(rknn_context ctx, void *extend);
struct rknn_output {
    uint8_t  want_float, is_prealloc;
    uint32_t index;
    void    *buf;
    uint32_t size;
};
typedef int (*rknn_set_core_mask_fn)(rknn_context ctx, int core_mask);
#define RKNN_QUERY_PERF_RUN     4
struct rknn_perf_run { int64_t run_duration; };         /* microseconds */
typedef int (*rknn_outputs_get_fn)(rknn_context ctx, uint32_t n, struct rknn_output *outputs, void *extend);
typedef int (*rknn_outputs_release_fn)(rknn_context ctx, uint32_t n, struct rknn_output *outputs);
typedef int (*rknn_init_fn)(rknn_context *ctx, void *model, uint32_t size, uint32_t flag, void *extend);
typedef int (*rknn_query_fn)(rknn_context ctx, int cmd, void *info, uint32_t size);
typedef int (*rknn_destroy_fn)(rknn_context ctx);

static const char *const rknn_api[] = {
    "rknn_init", "rknn_dup_context", "rknn_destroy", "rknn_query", "rknn_inputs_set", "rknn_set_batch_core_num",
    "rknn_set_core_mask", "rknn_run", "rknn_wait", "rknn_outputs_get", "rknn_outputs_release",
    "rknn_create_mem", "rknn_create_mem2", "rknn_create_mem_from_fd", "rknn_create_mem_from_phys",
    "rknn_destroy_mem", "rknn_set_weight_mem", "rknn_set_internal_mem", "rknn_set_io_mem",
    "rknn_set_input_shape", "rknn_set_input_shapes", "rknn_mem_sync", "rknn_register_custom_ops",
    "rknn_custom_op_get_op_attr", "rknn_get_device_properties", "rknn_matmul_create", "rknn_matmul_run",
    "rknn_matmul_destroy",
};

/* the C library names the table (glibc_tab.c) stands in for */
static const char *const provided[] = {
    "libc.so.6", "libm.so.6", "libpthread.so.0", "libdl.so.2", "librt.so.1", "ld-linux-aarch64.so.1", 0
};

static const char *lib_dir, *model_path;
static const char *input_path;
static int result = 1, do_run, loops = 1, core_mask = -1;

static const char *rknn_error(int r)
{
    static const char *const names[] = {
        "RKNN_SUCC", "RKNN_ERR_FAIL", "RKNN_ERR_TIMEOUT", "RKNN_ERR_DEVICE_UNAVAILABLE", "RKNN_ERR_MALLOC_FAIL",
        "RKNN_ERR_PARAM_INVALID", "RKNN_ERR_MODEL_INVALID", "RKNN_ERR_CTX_INVALID", "RKNN_ERR_INPUT_INVALID",
        "RKNN_ERR_OUTPUT_INVALID", "RKNN_ERR_DEVICE_UNMATCH", "RKNN_ERR_INCOMPATILE_PRE_COMPILE_MODEL",
        "RKNN_ERR_INCOMPATILE_OPTIMIZATION_LEVEL_VERSION", "RKNN_ERR_TARGET_PLATFORM_UNMATCH",
        "RKNN_ERR_KEY_INVALID", "RKNN_ERR_DECRYPT_FAILED", "RKNN_ERR_SOC_BIND_FAILED",
    };
    return r <= 0 && r > -(int)(sizeof(names) / sizeof(names[0])) ? names[-r] : "not one of rknn_api.h's codes";
}

static long us_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static long ms_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int file_exists(const char *dir, const char *name)
{
    char path[96];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    int fd = open(path, O_RDONLY);
    if (fd >= 0)
        close(fd);
    return fd >= 0;
}

static void *read_file(const char *path, size_t *size)
{
    int fd = open(path, O_RDONLY);
    long n = fd < 0 ? -1 : lseek(fd, 0, SEEK_END);
    char *buf = n > 0 ? malloc((size_t)n) : 0;
    long done = 0;
    if (buf && lseek(fd, 0, SEEK_SET) == 0)
        while (done < n) {
            long r = read(fd, buf + done, (size_t)(n - done) > 65536 ? 65536 : (size_t)(n - done));
            if (r <= 0)
                break;
            done += r;
        }
    if (fd >= 0)
        close(fd);
    if (!buf || done != n) {
        free(buf);
        return 0;
    }
    *size = (size_t)n;
    return buf;
}

/* The test library (user/solib/ehtest.cpp), if it is next to the others:
 * C++ exceptions thrown and caught in loaded code, with libstdc++'s runtime
 * and libgcc's unwinder, and a thread-local variable with an initial value
 * in two threads. */
static void *eh_thread(void *arg)
{
    int (*tls)(int) = (int (*)(int))arg;
    solib_thread_attach();          /* needed only if the TLS image was not found at link time */
    return (void *)(long)tls(5);
}

static int exception_test(void)
{
    int (*catch_int)(int) = (int (*)(int))solib_sym(0, "ehtest_catch_int");
    int (*catch_std)(int) = (int (*)(int))solib_sym(0, "ehtest_catch_std");
    int (*unwind)(int) = (int (*)(int))solib_sym(0, "ehtest_unwind");
    int (*tls)(int) = (int (*)(int))solib_sym(0, "ehtest_tls");
    if (!catch_int || !catch_std || !unwind || !tls) {
        printf("exceptions: no ehtest.so, not tested\n");
        return 0;
    }
    int a = catch_int(41), b = catch_std(7), c = unwind(3), d = tls(1), e = tls(1);
    pthread_t t;
    void *other = 0;
    pthread_create(&t, 0, eh_thread, (void *)tls);
    pthread_join(t, &other);
    int ok = a == 42 && b == 7 + 12 && c == 3 * 4 + 3 && d == 1001 && e == 1002 && (long)other == 1005;
    printf("exceptions: throw int and catch: %d (42)  std::out_of_range from vector::at(): %d (19)  "
           "destructors while unwinding 3 frames: %d (15)\n", a, b, c);
    printf("thread-local: main thread %d, %d (1001, 1002)  second thread %ld (1005)  -> %s\n",
           d, e, (long)other, ok ? "ok" : "FAILED");
    return ok ? 0 : -1;
}

/* The printf the libraries get (glibc_printf.c) against what glibc prints. */
int g_snprintf(char *buf, size_t size, const char *fmt, ...);

static int printf_test(void)
{
    char out[96];
    int bad = 0, count = 0, n = -1;
#define CHECK(expect, ...) do { \
        g_snprintf(out, sizeof(out), __VA_ARGS__); count++; \
        if (strcmp(out, expect)) { bad++; printf("glibc printf: got \"%s\", not \"%s\"\n", out, expect); } \
    } while (0)
    CHECK("0x40b 0XAB 017 0", "%#x %#X %#o %#x", 0x40b, 0xab, 15, 0);
    CHECK("[  0x1f] [0x1f  ] [0x001f]", "[%#6x] [%-#6x] [%#06x]", 31, 31, 31);
    CHECK("-42 +42  42 00042 [   7] [7   ]", "%d %+d % d %05d [%4d] [%-4d]", -42, 42, 42, 42, 7, 7);
    CHECK("4294967295 18446744073709551615 -1", "%u %lu %lld", 4294967295u, ~0UL, -1LL);
    CHECK("9360 7 -3", "%zu %jd %td", (size_t)9360, (long)7, (long)-3);
    CHECK("[abc] [  abc] [abc  ] [ab] (null)", "[%s] [%5s] [%-5s] [%.2s] %s", "abc", "abc", "abc", "abc", (char *)0);
    CHECK("3.14 4268.94 1.5e+03 0.5 [  2.50]", "%.2f %.2f %.1e %g [%6.2f]", 3.14159, 4268.94, 1500.0, 0.5, 2.5);
    CHECK("x 100% (nil) 0x1000", "%c %d%% %p %p", 'x', 100, (void *)0, (void *)0x1000);
    CHECK("abc", "abc%n", &n);
#undef CHECK
    bad += n != 3;
    printf("glibc printf: %d formats checked, %s\n", count, bad ? "FAILED" : "ok");
    return bad;
}

static void *work(void *arg)
{
    (void)arg;
    long t0 = ms_now();
    if (printf_test())
        return 0;

    solib_set_fallback(glibc_lookup);
    struct solib *rk = solib_load_deps(lib_dir, "librknnrt.so", provided);
    if (!rk) {
        printf("rknn_load: %s\n", solib_error());
        return 0;
    }
    if (file_exists(lib_dir, "ehtest.so") && !solib_load_deps(lib_dir, "ehtest.so", provided))
        printf("rknn_load: %s\n", solib_error());
    long t1 = ms_now();
    int bad = solib_link();
    long t2 = ms_now();

    size_t total = 0;
    for (int i = 0; solib_by_index(i); i++) {
        struct solib *l = solib_by_index(i);
        total += l->map_size;
        printf("%s: file %lu KiB, loaded at %p, %lu KiB\n", l->name, (unsigned long)l->file_size >> 10,
               (void *)l->map, (unsigned long)l->map_size >> 10);
        printf("    relocations: %u RELATIVE, %u ABS64, %u GLOB_DAT, %u JUMP_SLOT, %u TLSDESC, %u TPREL, %u unsupported\n",
               l->n_relative, l->n_abs64, l->n_glob_dat, l->n_jump_slot, l->n_tlsdesc, l->n_tprel, l->n_unsupported);
        printf("    symbol references: %u to other libraries, %u to NSK's glibc table, %u weak and undefined, %u UNRESOLVED\n",
               l->n_from_libs, l->n_from_shim, l->n_weak_undef, l->n_unresolved);
        if (l->tls_memsz)
            printf("    thread-local storage: %lu bytes (%lu initialised) at tp + %ld\n", (unsigned long)l->tls_memsz,
                   (unsigned long)l->tls_filesz, l->tls_tpoff);
        for (unsigned u = 0; u < l->n_unresolved; u++)
            printf("    unresolved: %s\n", l->unresolved[u]);
    }
    printf("loaded %lu KiB in %ld ms, linked in %ld ms against a table of %d C library symbols; %d problem%s\n",
           (unsigned long)total >> 10, t1 - t0, t2 - t1, glibc_table_size(), bad, bad == 1 ? "" : "s");
    if (bad) {
        printf("rknn_load: not all symbols are there: the libraries are not run\n");
        return 0;
    }

    solib_run_init();
    for (int i = 0; solib_by_index(i); i++)
        printf("%s: %u constructor%s run\n", solib_by_index(i)->name, solib_by_index(i)->n_init,
               solib_by_index(i)->n_init == 1 ? "" : "s");

    if (exception_test())
        return 0;

    int found = 0;
    for (size_t i = 0; i < sizeof(rknn_api) / sizeof(rknn_api[0]); i++)
        if (solib_sym(rk, rknn_api[i]))
            found++;
        else
            printf("    not in the library: %s\n", rknn_api[i]);
    printf("rknn API: %d of %d functions found\n", found, (int)(sizeof(rknn_api) / sizeof(rknn_api[0])));
    rknn_init_fn init = (rknn_init_fn)solib_sym(rk, "rknn_init");
    rknn_query_fn query = (rknn_query_fn)solib_sym(rk, "rknn_query");
    rknn_destroy_fn destroy = (rknn_destroy_fn)solib_sym(rk, "rknn_destroy");
    if (!init || !query || !destroy)
        return 0;

    static char no_model[1024] = "this is not an RKNN model";
    void *model = no_model;
    size_t size = sizeof(no_model);
    if (model_path) {
        if (!(model = read_file(model_path, &size))) {
            printf("rknn_load: cannot read %s\n", model_path);
            return 0;
        }
        printf("model %s: %lu bytes\n", model_path, (unsigned long)size);
    } else {
        printf("no model given: rknn_init() gets %lu bytes that are not one\n", (unsigned long)size);
    }

    rknn_context ctx = 0;
    printf("calling rknn_init()\n");
    long t3 = ms_now();
    int r = init(&ctx, model, (uint32_t)size, 0, 0);
    printf("rknn_init() = %d (%s) after %ld ms, context 0x%lx\n", r, rknn_error(r), ms_now() - t3, (unsigned long)ctx);
    result = 0;                                 /* it came back: the library ran and judged for itself */
    if (r == 0) {
        struct rknn_sdk_version v;
        struct rknn_input_output_num io = { 0, 0 };
        memset(&v, 0, sizeof(v));
        r = query(ctx, RKNN_QUERY_SDK_VERSION, &v, sizeof(v));
        printf("rknn_query(RKNN_QUERY_SDK_VERSION) = %d: api \"%s\", driver \"%s\"\n", r, v.api_version, v.drv_version);
        r = query(ctx, RKNN_QUERY_IN_OUT_NUM, &io, sizeof(io));
        printf("rknn_query(RKNN_QUERY_IN_OUT_NUM) = %d: %u inputs, %u outputs\n", r, io.n_input, io.n_output);
        if (do_run) {
            /* one inference on a grey picture: what a job looks like to the driver */
            rknn_inputs_set_fn inputs_set = (rknn_inputs_set_fn)solib_sym(rk, "rknn_inputs_set");
            rknn_run_fn run = (rknn_run_fn)solib_sym(rk, "rknn_run");
            struct rknn_tensor_attr attr;
            memset(&attr, 0, sizeof(attr));
            r = query(ctx, RKNN_QUERY_INPUT_ATTR, &attr, sizeof(attr));
            printf("rknn_query(RKNN_QUERY_INPUT_ATTR) = %d: \"%s\", %u dimensions (%u, %u, %u, %u), %u bytes\n", r,
                   attr.name, attr.n_dims, attr.dims[0], attr.dims[1], attr.dims[2], attr.dims[3], attr.size);
            struct rknn_input in = { 0, calloc(1, attr.size ? attr.size : 1), attr.size, 0, 3, 1 };
            rknn_outputs_get_fn outputs_get = (rknn_outputs_get_fn)solib_sym(rk, "rknn_outputs_get");
            rknn_outputs_release_fn outputs_release = (rknn_outputs_release_fn)solib_sym(rk, "rknn_outputs_release");
            if (r == 0 && in.buf && inputs_set && run) {
                memset(in.buf, 128, attr.size);
                if (input_path) {
                    size_t got = 0;
                    void *picture = read_file(input_path, &got);
                    if (!picture || got != attr.size)
                        printf("rknn_load: %s is not the input's %u bytes: a grey picture instead\n", input_path, attr.size);
                    else
                        memcpy(in.buf, picture, attr.size);
                    free(picture);
                }
                if (core_mask >= 0) {
                    rknn_set_core_mask_fn set_mask = (rknn_set_core_mask_fn)solib_sym(rk, "rknn_set_core_mask");
                    int m = set_mask ? set_mask(ctx, core_mask) : -1;
                    printf("rknn_set_core_mask(%d) = %d (%s)\n", core_mask, m, rknn_error(m));
                }
                long sum = 0, least = 0, runtime_sum = 0;
                for (int loop = 0; loop < loops && r == 0; loop++) {
                    long t4 = us_now();
                    r = inputs_set(ctx, 1, &in);
                    if (r != 0) {
                        printf("rknn_inputs_set() = %d (%s)\n", r, rknn_error(r));
                        break;
                    }
                    r = run(ctx, 0);
                    long t5 = us_now();
                    struct rknn_perf_run perf = { 0 };
                    if (r == 0 && query(ctx, RKNN_QUERY_PERF_RUN, &perf, sizeof(perf)) == 0)
                        runtime_sum += perf.run_duration;
                    sum += t5 - t4;
                    if (!loop || t5 - t4 < least)
                        least = t5 - t4;
                    if (loop == 0 || r != 0)
                        printf("rknn_inputs_set() and rknn_run() = %d (%s) after %ld us\n", r, rknn_error(r), t5 - t4);
                    if (r == 0 && loop + 1 == loops && loops > 1)
                        printf("%d runs: %ld us each on average, the fastest %ld us; by the runtime's own count "
                               "(RKNN_QUERY_PERF_RUN) %ld us\n", loops, sum / loops, least, runtime_sum / loops);
                    /* all outputs must be asked for at once */
                    struct rknn_output outs[16], *const out = &outs[0];
                    if (r != 0 || !outputs_get || io.n_output < 1 || io.n_output > 16 || loop + 1 < loops)
                        continue;
                    memset(outs, 0, sizeof(outs));
                    for (uint32_t k = 0; k < io.n_output; k++) {
                        outs[k].want_float = 1;
                        outs[k].index = k;
                    }
                    r = outputs_get(ctx, io.n_output, outs, 0);
                    printf("rknn_outputs_get() = %d (%s):", r, rknn_error(r));
                    for (uint32_t k = 0; k < io.n_output && r == 0; k++)
                        printf(" %u", outs[k].size);
                    printf(" bytes\n");
                    if (r == 0 && out->buf) {
                        /* the five largest values of the first output: for a classifier, its answer */
                        const float *v = out->buf;
                        uint32_t n = out->size / sizeof(float), best[5];
                        int found = 0;
                        for (int k = 0; k < 5 && (uint32_t)k < n; k++, found++) {
                            best[k] = n;
                            for (uint32_t j = 0; j < n; j++) {
                                int taken = 0;
                                for (int q = 0; q < k; q++)
                                    taken |= best[q] == j;
                                if (!taken && (best[k] == n || v[j] > v[best[k]]))
                                    best[k] = j;
                            }
                        }
                        printf("output 0, %u values; the largest:", n);
                        for (int k = 0; k < found; k++)
                            printf(" [%u] %f", best[k], (double)v[best[k]]);
                        printf("\n");
                        if (outputs_release)
                            outputs_release(ctx, io.n_output, outs);
                    }
                }
            }
            free(in.buf);
        }
        r = destroy(ctx);
        printf("rknn_destroy() = %d\n", r);
    }
    return 0;
}

int main(void)
{
    static char line[256];
    char *argv[24];
    int argc = 0;
    if (nsk_cmdline(line, sizeof(line)) < 0)
        line[0] = 0;
    for (char *word = strtok(line, " \t"); word && argc < 23; word = strtok(0, " \t"))
        argv[argc++] = word;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--lib") && i + 1 < argc) lib_dir = argv[++i];
        else if (!strcmp(argv[i], "--model") && i + 1 < argc) model_path = argv[++i];
        else if (!strcmp(argv[i], "--env") && i + 1 < argc) glibc_setenv(argv[++i]);
        else if (!strcmp(argv[i], "--fake-dev")) rknpu_dev_fake = 1;
        else if (!strcmp(argv[i], "--fake-dev=rknpu")) rknpu_dev_fake = 2;
        else if (!strcmp(argv[i], "--run")) do_run = 1;
        else if (!strcmp(argv[i], "--input") && i + 1 < argc) input_path = argv[++i], do_run = 1;
        else if (!strcmp(argv[i], "--core-mask") && i + 1 < argc) core_mask = atoi(argv[++i]), do_run = 1;
        else if (!strcmp(argv[i], "--loops") && i + 1 < argc) loops = atoi(argv[++i]), do_run = 1;
        else if (!strcmp(argv[i], "-v")) glibc_verbose = 1;
        else {
            printf("usage: rknn_load [--lib <dir>] [--model <file.rknn>] [--fake-dev[=rknpu]] [--run] [--input <file>] [--loops <n>] [--core-mask <m>] [--env NAME=value] [-v]\n");
            return 2;
        }
    }
    if (!lib_dir)
        lib_dir = file_exists("/sd/rknn", "librknnrt.so") || !file_exists("/lib/rknn", "librknnrt.so")
                  ? "/sd/rknn" : "/lib/rknn";
    if (!file_exists(lib_dir, "librknnrt.so")) {
        printf("rknn_load: no %s/librknnrt.so. The runtime is not part of NSK: see docs/RKNN.md\n", lib_dir);
        return 1;
    }

    /* The libraries run on a thread with the largest stack NSK gives
     * (960 KiB); the first thread's is 64 KiB. */
    pthread_attr_t attr;
    pthread_t t;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 960 * 1024);
    attr.__flags |= NSK_THREAD_FPU;
    int r = pthread_create(&t, &attr, work, 0);
    if (r) {
        printf("rknn_load: no thread (%d)\n", r);
        return 1;
    }
    pthread_join(t, 0);
    solib_thread_attach();          /* this thread runs the libraries' destructors at exit() */

    const char *stubs[96];
    int n = glibc_stubs_called(stubs, 96);
    printf("device requests logged: %d; C library stubs the libraries called: %d", rknpu_dev_requests(), n);
    for (int i = 0; i < n && i < 96; i++)
        printf("%s%s", i ? ", " : " (", stubs[i]);
    printf("%s\nrknn_load: %s\n", n ? ")" : "", result ? "FAILED" : "done");
    return result;
}
