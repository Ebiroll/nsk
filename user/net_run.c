/*
 * net_run: run a TensorFlow Lite model on input files and write what it
 * computes, in the manner of Qualcomm's snpe-net-run.
 *
 *     net_run --container model.tflite --input_list inputs.txt --output_dir out
 *
 * Each line of the input list names one raw file for each input of the
 * model, separated by spaces: the tensor's bytes, nothing else. For line n
 * the outputs go to <output_dir>/Result_<n>/<output name>.raw, again as the
 * tensor's bytes.
 *
 * The model is run by user/nn (a reader for the file and TensorFlow Lite's
 * own arithmetic in C), on the CPU.
 *
 * The same source builds for the PC (make host-net_run), where its output
 * can be compared with TensorFlow's: tools/net_run_check.py.
 */
#ifdef __USAGE
%C - run a TensorFlow Lite model on raw input files (after snpe-net-run)

%C --container <model.tflite> [--input_list <file>] [--output_dir <dir>]
        [--iterations <n>] [--top <n>] [--profile] [--use_npu] [--npu_one_core] [--verify]

    --container    the model
    --input_list   a text file: on each line one raw file for each input of
                   the model. Without it the model is run once on zeros.
    --output_dir   outputs are written to <dir>/Result_<line>/<name>.raw;
                   without it nothing is written
    --iterations   run each line this many times (for timing; default 1)
    --top          print the <n> largest elements of the first output
    --profile      print the time each operation took
    --use_npu      ROCK 5B: let the NPU of the RK3588 compute what it can
                   (the convolutions and average pooling of uint8 models);
                   the rest stays on the CPU. Needs I/O privilege: the net_run
                   command of the shell gives it, otherwise start with runio.
    --npu_one_core with --use_npu: keep the tasks of an operation on one core,
                   in order, so that they share the weights loaded by the
                   first (as Linux does). Without it they go to all three
                   cores at once, which is a little faster.
    --npu_calibrate  find by trying how the NPU must be set for each
                   operation of this model (see docs/NN.md), write the plan
                   to <model>.npu; --use_npu reads that file when it is there
    --verify       with --use_npu: compute each result on the CPU too and
                   say how far the result of the NPU is from it
                   (how many cores, interrupts or polling, the IOMMUs: these
                   are arguments of the driver, see "use devrocket")

Example: net_run --container /sd/mobilenet.tflite --input_list /sd/in.txt --top 5
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include "nn/nn.h"
#include "nn/rocket/rocket.h"

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000;
}

/* A whole file in memory from malloc(); NULL if it cannot be read. */
static void *read_file(const char *path, size_t *size)
{
    int fd = open(path, O_RDONLY);
    size_t room = 1 << 16, n = 0;
    char *buf = fd < 0 ? 0 : malloc(room);
    while (buf) {
        if (n + 1 >= room) {                    /* room for a zero after the last byte */
            char *bigger = realloc(buf, room *= 2);
            if (!bigger) {
                free(buf);
                buf = 0;
                break;
            }
            buf = bigger;
        }
        long r = read(fd, buf + n, room - n - 1);
        if (r < 0) {
            free(buf);
            buf = 0;
        }
        if (r <= 0)
            break;
        n += (size_t)r;
    }
    if (fd >= 0)
        close(fd);
    if (buf)
        buf[n] = 0;
    *size = n;
    return buf;
}

static int write_file(const char *path, const void *data, size_t size)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return -1;
    size_t done = 0;
    while (done < size) {
        long r = write(fd, (const char *)data + done, size - done > 32768 ? 32768 : size - done);
        if (r <= 0)
            break;
        done += (size_t)r;
    }
    close(fd);
    return done == size ? 0 : -1;
}

static uint32_t checksum(const void *data, size_t size)    /* FNV-1a */
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < size; i++)
        h = (h ^ ((const uint8_t *)data)[i]) * 16777619u;
    return h;
}

static const char *type_name(int type)
{
    return type == NN_UINT8 ? "uint8" : type == NN_INT8 ? "int8" : type == NN_INT32 ? "int32" :
           type == NN_FLOAT32 ? "float32" : type == NN_INT64 ? "int64" : "?";
}

static void describe(const char *what, int i, const struct nn_tensor_info *t)
{
    printf("  %s %d: %-28s %s [", what, i, t->name, type_name(t->type));
    for (int d = 0; d < t->ndims; d++)
        printf("%s%d", d ? "x" : "", t->dims[d]);
    printf("], %lu bytes\n", (unsigned long)t->bytes);
}

/* The n largest elements of a uint8 or int8 tensor, largest first. */
static void print_top(const struct nn_tensor_info *t, const void *data, int n)
{
    if (t->type != NN_UINT8 && t->type != NN_INT8)
        return;
    int last = 1000, last_index = -1;
    for (int k = 0; k < n; k++) {
        int best = -1000, best_index = -1;
        for (size_t i = 0; i < t->bytes; i++) {
            int v = t->type == NN_UINT8 ? ((const uint8_t *)data)[i] : ((const int8_t *)data)[i];
            if ((v < last || (v == last && (int)i > last_index)) && v > best)
                best = v, best_index = (int)i;
        }
        if (best_index < 0)
            break;
        printf("    top %d: element %d, value %d\n", k + 1, best_index, best);
        last = best;
        last_index = best_index;
    }
}

static void safe_name(char *out, size_t size, const char *name)
{
    size_t n = 0;
    for (; *name && n < size - 1; name++)
        out[n++] = *name == '/' || *name == ':' || *name == ' ' || *name == '\\' ? '_' : *name;
    out[n] = 0;
}

/* The first line of the input list into the inputs of m. */
static int first_inputs(nn_model *m, const char *input_list)
{
    size_t size = 0;
    char *list = input_list ? read_file(input_list, &size) : 0, *line = list;
    if (!list)
        return 0;                               /* no list: the inputs as they are, zero */
    while (*line == '#' || *line == '\n' || *line == '\r') {
        line += strcspn(line, "\n");
        line += *line == '\n';
    }
    line[strcspn(line, "\r\n")] = 0;
    int bad = 0;
    char *word = strtok(line, " \t");
    for (int i = 0; i < nn_input_count(m) && !bad; i++, word = strtok(0, " \t")) {
        size_t got = 0;
        void *bytes = word ? read_file(word, &got) : 0;
        if (!bytes || got != nn_input(m, i)->bytes)
            bad = 1;
        else
            memcpy(nn_input_data(m, i), bytes, got);
        free(bytes);
    }
    free(list);
    return bad ? -1 : 0;
}

static void calibrate_report(int op, const char *name, int setting, const unsigned *most, const unsigned long *differ)
{
    printf("  operation %3d %-18s", op, name);
    for (int t = 0; t < ROCKET_SETTINGS; t++)
        if (most[t] == 999)
            printf("  %d: -          ", t);
        else
            printf("  %d: %3u (%6lu)", t, most[t], differ[t]);
    if (setting == ROCKET_ON_CPU)
        printf("  -> CPU\n");
    else
        printf("  -> %d\n", setting);
}

/* The plan of the NPU for this model: read from <model>.npu, or with
 * calibrate found by trying (on the first inputs of the list) and written
 * there. No plan file: Mesa's list decides, as before. */
static int npu_plan(const char *container, const void *file, size_t size, int nops, int calibrate,
                    const char *input_list)
{
    char path[256], error[160];
    static char text[ROCKET_PLAN_MAX * 8 + 128];
    snprintf(path, sizeof(path), "%s.npu", container);
    if (!calibrate) {
        size_t got = 0;
        char *plan = read_file(path, &got);
        if (!plan)
            return 0;
        if (rocket_plan_parse(plan, size, nops) < 0)
            printf("net_run: %s is for another model; not used\n", path);
        else
            printf("net_run: NPU plan from %s\n", path);
        free(plan);
        return 0;
    }
    nn_model *reference = nn_load(file, size, error, sizeof(error));
    if (!reference || first_inputs(reference, input_list) < 0 || nn_invoke(reference)) {
        printf("net_run: calibrate: %s\n", !reference ? error : *nn_error(reference) ? nn_error(reference) :
               "the first line of the input list does not fit the model");
        return -1;
    }
    printf("net_run: calibrating: largest difference from the CPU (values differing by more than 1),\n"
           "         for CLIP_TRUNCATE 0, 1, 2\n");
    uint64_t t0 = now_us();
    const char *bad = rocket_calibrate(file, size, reference, calibrate_report);
    nn_free(reference);
    if (bad) {
        printf("net_run: calibrate: %s\n", bad);
        return -1;
    }
    int n = rocket_plan_text(text, sizeof(text), size, nops);
    FILE *f = n > 0 ? fopen(path, "w") : 0;
    if (!f || fwrite(text, 1, (size_t)n, f) != (size_t)n)
        printf("net_run: calibrated in %lu ms; cannot write %s\n", (unsigned long)((now_us() - t0) / 1000), path);
    else
        printf("net_run: calibrated in %lu ms; plan written to %s\n", (unsigned long)((now_us() - t0) / 1000), path);
    if (f)
        fclose(f);
    return 0;
}

static int net_run(int argc, char **argv)
{
    const char *container = 0, *input_list = 0, *output_dir = 0;
    int iterations = 1, top = 0, profile = 0, use_npu = 0, verify = 0, calibrate = 0;
    const char *skip = 0;

    for (int i = 1; i < argc; i++) {
        const char *value = i + 1 < argc ? argv[i + 1] : 0;
        if (!strcmp(argv[i], "--container") && value) container = value, i++;
        else if (!strcmp(argv[i], "--input_list") && value) input_list = value, i++;
        else if (!strcmp(argv[i], "--output_dir") && value) output_dir = value, i++;
        else if (!strcmp(argv[i], "--iterations") && value) iterations = (int)strtoul(value, 0, 0), i++;
        else if (!strcmp(argv[i], "--top") && value) top = (int)strtoul(value, 0, 0), i++;
        else if (!strcmp(argv[i], "--profile")) profile = 1;
        else if (!strcmp(argv[i], "--use_npu")) use_npu = 1;
        else if (!strcmp(argv[i], "--verify")) verify = 1;
        else if (!strcmp(argv[i], "--npu_one_core")) rocket_spread_tasks = 0;
        else if (!strcmp(argv[i], "--npu_spread")) rocket_spread_tasks = 1;
        else if (!strcmp(argv[i], "--npu_limit") && value) rocket_limit_ops = atoi(value), i++;
        else if (!strcmp(argv[i], "--npu_skip") && value) skip = value, i++;   /* 3,7,11: these stay on the CPU */
        else if (!strcmp(argv[i], "--npu_calibrate")) calibrate = use_npu = 1;
        else {
            printf("net_run: what is \"%s\"?\n", argv[i]);
            container = 0;
            break;
        }
    }
    if (!container || iterations < 1) {
        printf("usage: net_run --container <model.tflite> [--input_list <file>] [--output_dir <dir>]\n"
               "               [--iterations <n>] [--top <n>] [--profile] [--use_npu] [--npu_one_core] [--verify]\n");
        return 2;
    }

    size_t size;
    char error[160];
    void *file = read_file(container, &size);
    if (!file) {
        printf("net_run: cannot read %s\n", container);
        return 1;
    }
    uint64_t t0 = now_us();
    nn_model *m = nn_load(file, size, error, sizeof(error));
    if (!m) {
        printf("net_run: %s: %s\n", container, error);
        return 1;
    }
    nn_set_clock(m, now_us);
    printf("net_run: %s, %lu bytes, %d operations, prepared in %lu us\n", container, (unsigned long)size,
           nn_operation_count(m), (unsigned long)(now_us() - t0));
    struct rocket_stats npu_before = { 0 };
    if (use_npu) {
        struct rocket_stats st;
        const char *bad = rocket_open();
        if (bad) {
            printf("net_run: the NPU cannot be used: %s\n", bad);
            return 1;
        }
        if (npu_plan(container, file, size, nn_operation_count(m), calibrate, input_list))
            return 1;
        if (skip) {
            for (const char *p = skip; *p; p += strcspn(p, ","), p += *p == ',')
                if (atoi(p) >= 0 && atoi(p) < ROCKET_PLAN_MAX)
                    rocket_plan[atoi(p)] = ROCKET_ON_CPU;
            rocket_plan_use();
        }
        t0 = now_us();
        int taken = nn_set_delegate(m, rocket_delegate(), 0);
        rocket_stats(&st);
        npu_before = st;
        if (taken < 0 || *nn_error(m))
            printf("net_run: NPU: %s\n", nn_error(m));
        if (!st.dry)
            printf("net_run: NPU: %u core%s, %s, %s\n", st.cores, st.cores == 1 ? "" : "s",
                   st.iommu ? "IOMMU on" : "IOMMU off (physical addresses)",
                   st.interrupts ? "interrupts" : "polling");
        printf("net_run: NPU (rocket, version %u): %d of %d operations, as %u NPU operations in %u tasks;\n"
               "         %u buffers, %lu KiB; compiled in %lu us%s\n", st.version, taken < 0 ? 0 : taken,
               nn_operation_count(m), st.operations, st.tasks, st.buffers, (unsigned long)(st.buffer_bytes >> 10),
               (unsigned long)(now_us() - t0), st.dry ? "\n         DRY RUN: this build has no NPU, the outputs are not computed" : "");
    }
    /* --verify: the same model once more, left to the kernels of user/nn */
    nn_model *reference = use_npu && verify ? nn_load(file, size, error, sizeof(error)) : 0;
    for (int i = 0; i < nn_input_count(m); i++)
        describe("input ", i, nn_input(m, i));
    for (int i = 0; i < nn_output_count(m); i++)
        describe("output", i, nn_output(m, i));

    size_t list_size = 0;
    char *list = input_list ? read_file(input_list, &list_size) : 0, *line = list, *end = list + list_size;
    if (input_list && !list) {
        printf("net_run: cannot read %s\n", input_list);
        return 1;
    }
    if (output_dir && mkdir(output_dir, 0755) < 0 && errno != EEXIST) {
        printf("net_run: cannot make the directory %s\n", output_dir);
        return 1;
    }

    int results = 0, failed = 0;
    uint64_t total_us = 0, runs = 0;
    for (int number = 0; !failed && (number == 0 || (list && line < end)); number++) {
        if (list) {                             /* this line's files into the inputs */
            char *eol = line;
            while (eol < end && *eol != '\n')
                eol++;
            char *next = eol < end ? eol + 1 : end;
            while (eol > line && (eol[-1] == '\r' || eol[-1] == ' '))
                eol--;
            *eol = 0;                           /* at worst the zero read_file() put after the file */
            int blank = !*line || *line == '#';
            char *word = blank ? 0 : strtok(line, " \t");
            for (int i = 0; !blank && i < nn_input_count(m); i++, word = strtok(0, " \t")) {
                const struct nn_tensor_info *t = nn_input(m, i);
                size_t got = 0;
                void *bytes = word ? read_file(word, &got) : 0;
                if (!bytes || got != t->bytes) {
                    printf("net_run: line %d: input %d (%s) needs a file of %lu bytes; %s%s\n", number + 1, i,
                           t->name, (unsigned long)t->bytes, word ? word : "the line names none",
                           !word ? "" : bytes ? " has another size" : " cannot be read");
                    failed = 1;
                    break;
                }
                memcpy(nn_input_data(m, i), bytes, got);
                free(bytes);
            }
            line = next;
            if (blank) {
                number--;
                if (line >= end)
                    break;
                continue;
            }
            if (failed)
                break;
        }

        uint64_t start = now_us();
        for (int k = 0; k < iterations && !failed; k++)
            if (nn_invoke(m)) {
                printf("net_run: %s\n", nn_error(m));
                failed = 1;
            }
        if (failed)
            break;
        total_us += now_us() - start;
        runs += (uint64_t)iterations;

        printf("Result_%d:\n", results);
        if (reference) {
            for (int i = 0; i < nn_input_count(m); i++)
                memcpy(nn_input_data(reference, i), nn_input_data(m, i), nn_input(m, i)->bytes);
            uint64_t t1 = now_us();
            if (nn_invoke(reference)) {
                printf("net_run: on the CPU: %s\n", nn_error(reference));
                failed = 1;
                break;
            }
            t1 = now_us() - t1;
            for (int i = 0; i < nn_output_count(m); i++) {
                const struct nn_tensor_info *t = nn_output(m, i);
                const uint8_t *a = nn_output_data(m, i), *b = nn_output_data(reference, i);
                size_t differ = 0, best_a = 0, best_b = 0;
                int most = 0;
                for (size_t k = 0; k < t->bytes; k++) {
                    int d = t->type == NN_INT8 ? (int8_t)a[k] - (int8_t)b[k] : a[k] - b[k];
                    d = d < 0 ? -d : d;
                    differ += d != 0;
                    most = d > most ? d : most;
                    if (t->type == NN_INT8 ? (int8_t)a[k] > (int8_t)a[best_a] : a[k] > a[best_a]) best_a = k;
                    if (t->type == NN_INT8 ? (int8_t)b[k] > (int8_t)b[best_b] : b[k] > b[best_b]) best_b = k;
                }
                printf("  verify %s: %lu of %lu values differ from the CPU's, by %d at most; largest element %lu, "
                       "on the CPU %lu (%s); the CPU took %lu us\n", t->name, (unsigned long)differ,
                       (unsigned long)t->bytes, most, (unsigned long)best_a, (unsigned long)best_b,
                       best_a == best_b ? "the same" : "ANOTHER", (unsigned long)t1);
            }
        }
        /* where the NPU and the CPU part: every tensor a run of the NPU hands on */
        for (int i = 0; reference && i < nn_operation_count(m); i++) {
            int out = nn_operation_output(m, i);
            const struct nn_tensor_info *t = nn_tensor(m, out);
            if (!nn_operation_delegated(m, i) || !t || t->type != NN_UINT8 ||
                (i + 1 < nn_operation_count(m) && nn_operation_delegated(m, i + 1) == 2))
                continue;
            const uint8_t *a = nn_tensor_data(m, out), *b = nn_tensor_data(reference, out);
            size_t differ = 0;
            int most = 0;
            for (size_t k = 0; k < t->bytes; k++) {
                int d = a[k] - b[k];
                d = d < 0 ? -d : d;
                differ += d != 0;
                most = d > most ? d : most;
            }
            if (most > 1 && t->ndims == 4) {                    /* where: at the edges? in which channels? */
                const int h = t->dims[1], w = t->dims[2], c = t->dims[3];
                size_t edge = 0, shown = 0;
                static size_t by_channel[2048];
                memset(by_channel, 0, sizeof(by_channel));
                for (size_t k = 0; k < t->bytes; k++) {
                    if (a[k] == b[k])
                        continue;
                    const int ch = (int)(k % (size_t)c), x = (int)(k / (size_t)c % (size_t)w), y = (int)(k / (size_t)c / (size_t)w);
                    edge += y == 0 || y == h - 1 || x == 0 || x == w - 1;
                    by_channel[ch < 2048 ? ch : 2047]++;
                    if (shown++ < 6)
                        printf("    y %d x %d channel %d: NPU %d, CPU %d\n", y, x, ch, a[k], b[k]);
                }
                printf("    %lu of them at the edge of the %d x %d picture; by channel:", (unsigned long)edge, w, h);
                for (int ch = 0; ch < c && ch < 48; ch++)
                    printf(" %lu", (unsigned long)by_channel[ch]);
                printf("\n");
            }
            if (most > 1)
                printf("  verify operation %d (%s, tensor %d, zero point %d): %lu of %lu values differ, by %d at most\n", i,
                       nn_operation_name(m, i), out, t->zero_point, (unsigned long)differ, (unsigned long)t->bytes, most);
        }
        char dir[160] = "";
        if (output_dir) {
            snprintf(dir, sizeof(dir), "%s/Result_%d", output_dir, results);
            if (mkdir(dir, 0755) < 0 && errno != EEXIST) {
                printf("net_run: cannot make the directory %s\n", dir);
                failed = 1;
                break;
            }
        }
        for (int i = 0; i < nn_output_count(m); i++) {
            const struct nn_tensor_info *t = nn_output(m, i);
            printf("  %s: %lu bytes, checksum %08x\n", t->name, (unsigned long)t->bytes,
                   checksum(nn_output_data(m, i), t->bytes));
            if (output_dir) {
                char name[80], path[260];
                safe_name(name, sizeof(name), t->name);
                snprintf(path, sizeof(path), "%s/%s.raw", dir, name);
                if (write_file(path, nn_output_data(m, i), t->bytes)) {
                    printf("net_run: cannot write %s\n", path);
                    failed = 1;
                }
            }
        }
        if (top > 0)
            print_top(nn_output(m, 0), nn_output_data(m, 0), top);
        results++;
        if (!list)
            break;
    }

    if (runs)
        printf("net_run: %lu inference%s, %lu us each on average\n", (unsigned long)runs, runs == 1 ? "" : "s",
               (unsigned long)(total_us / runs));
    if (profile && !failed) {
        printf("the last inference, by operation:\n");
        for (int i = 0; i < nn_operation_count(m); i++) {
            int where = nn_operation_delegated(m, i);
            if (where == 2)
                printf("  %3d %-20s        - (NPU, in the time above)\n", i, nn_operation_name(m, i));
            else
                printf("  %3d %-20s %8lu us%s\n", i, nn_operation_name(m, i), (unsigned long)nn_operation_time(m, i),
                       where ? " (NPU, with the operations below)" : "");
        }
    }
    if (use_npu && runs) {
        struct rocket_stats st;
        rocket_stats(&st);
        st.tasks_run -= npu_before.tasks_run, st.task_us -= npu_before.task_us;
        for (int i = 0; i < 3; i++)
            st.core_tasks[i] -= npu_before.core_tasks[i];
        printf("net_run: NPU: %lu tasks run (core 0: %lu, core 1: %lu, core 2: %lu), %lu us of task time in all\n",
               (unsigned long)st.tasks_run, (unsigned long)st.core_tasks[0], (unsigned long)st.core_tasks[1],
               (unsigned long)st.core_tasks[2], (unsigned long)st.task_us);
    }
    nn_free(reference);
    nn_free(m);
    free(file);
    return failed;
}

#ifdef NN_HOST
int main(int argc, char **argv)
{
    return net_run(argc, argv);
}
#else
#include <nsk.h>
#include "neutrino.h"

/* NSK programs have no argv: the command line as it was typed is asked for
 * and cut at its spaces here. */
int main(void)
{
    static char line[256];
    static char *argv[24];
    int argc = 0;
    if (nsk_cmdline(line, sizeof(line)) < 0)
        line[0] = 0;
    for (char *word = strtok(line, " \t"); word && argc < 23; word = strtok(0, " \t"))
        argv[argc++] = word;
    if (!argc)
        argv[argc++] = "net_run";
    return net_run(argc, argv);
}
#endif
