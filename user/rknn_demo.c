/*
 * rknn_demo: inference with Rockchip's RKNN API in a C program, as short as
 * it gets. The same calls as in a Linux program (compare Rockchip's
 * rknn_mobilenet_demo); what is NSK's is rknn_nsk_load() and
 * rknn_nsk_call(). See docs/RKNN.md, "In a program of your own".
 */
#ifdef __USAGE
%C - classify a picture with Rockchip's RKNN runtime on the NPU (ROCK 5B)

runio %C [<model.rknn> [<picture>]]
    model     default /sd/rknn/model.rknn
    picture   the input tensor's bytes (224x224 RGB for MobileNet);
              default /sd/rknn/dog.rgb

Needs devrknpu ("slay devrocket", "runio devrknpu") and the runtime's files
in /sd/rknn. Prints the five most likely classes.
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <nsk.h>
#include "rknn_api.h"
#include "solib/rknn_nsk.h"

static const char *model_path = "/sd/rknn/model.rknn", *picture_path = "/sd/rknn/dog.rgb";

static void *read_file(const char *path, size_t *size)
{
    int fd = open(path, O_RDONLY);
    long n = fd < 0 ? -1 : lseek(fd, 0, SEEK_END), done = 0;
    char *buf = n > 0 ? malloc((size_t)n) : 0;
    if (buf && lseek(fd, 0, SEEK_SET) == 0)
        for (long r; done < n && (r = read(fd, buf + done, (size_t)(n - done) > 65536 ? 65536 : (size_t)(n - done))) > 0;)
            done += r;
    if (fd >= 0)
        close(fd);
    if (!buf || done != n) {
        free(buf);
        return 0;
    }
    *size = (size_t)n;
    return buf;
}

static int classify(void *arg)
{
    size_t model_size = 0, picture_size = 0;
    void *model = read_file(model_path, &model_size), *picture = read_file(picture_path, &picture_size);
    rknn_context ctx = 0;
    (void)arg;
    if (!model || !picture) {
        printf("rknn_demo: cannot read %s\n", model ? picture_path : model_path);
        return 1;
    }
    int r = rknn_init(&ctx, model, (uint32_t)model_size, 0, 0);
    if (r != RKNN_SUCC) {
        printf("rknn_demo: rknn_init() = %d (is devrknpu running, and this started with runio?)\n", r);
        return 1;
    }

    rknn_sdk_version version;
    memset(&version, 0, sizeof(version));
    if (rknn_query(ctx, RKNN_QUERY_SDK_VERSION, &version, sizeof(version)) == RKNN_SUCC)
        printf("RKNN runtime %s, driver %s\n", version.api_version, version.drv_version);

    rknn_input in;
    memset(&in, 0, sizeof(in));
    in.index = 0;
    in.type = RKNN_TENSOR_UINT8;
    in.fmt = RKNN_TENSOR_NHWC;
    in.buf = picture;
    in.size = (uint32_t)picture_size;
    /* all of the model's outputs are fetched in one call; a classifier has one */
    rknn_input_output_num io = { 0, 0 };
    rknn_output outs[8];
    rknn_query(ctx, RKNN_QUERY_IN_OUT_NUM, &io, sizeof(io));
    memset(outs, 0, sizeof(outs));
    for (uint32_t i = 0; i < io.n_output && i < 8; i++) {
        outs[i].index = i;
        outs[i].want_float = 1;
    }
    if (io.n_output < 1 || io.n_output > 8 ||
        (r = rknn_inputs_set(ctx, 1, &in)) != RKNN_SUCC || (r = rknn_run(ctx, 0)) != RKNN_SUCC ||
        (r = rknn_outputs_get(ctx, io.n_output, outs, 0)) != RKNN_SUCC) {
        printf("rknn_demo: the run failed: %d\n", r);
        rknn_destroy(ctx);
        return 1;
    }

    const float *score = outs[0].buf;
    int n = (int)(outs[0].size / sizeof(float));
    for (int place = 0, last = -1; place < 5; place++) {
        int best = -1;
        for (int i = 0; i < n; i++)
            if ((last < 0 || score[i] < score[last] || (score[i] == score[last] && i > last)) &&
                (best < 0 || score[i] > score[best]))
                best = i;
        if (best < 0)
            break;
        printf("class %d: %f\n", best, (double)score[best]);
        last = best;
    }
    rknn_perf_run perf = { 0 };
    if (rknn_query(ctx, RKNN_QUERY_PERF_RUN, &perf, sizeof(perf)) == RKNN_SUCC)
        printf("the run took %ld us\n", (long)perf.run_duration);
    rknn_outputs_release(ctx, io.n_output, outs);
    rknn_destroy(ctx);
    return 0;
}

int main(void)
{
    static char line[256];
    char *word;
    if (nsk_cmdline(line, sizeof(line)) >= 0 && strtok(line, " \t")) {
        if ((word = strtok(0, " \t")))
            model_path = word;
        if ((word = strtok(0, " \t")))
            picture_path = word;
    }
    if (rknn_nsk_load(0) != 0) {
        printf("rknn_demo: %s\n", rknn_nsk_error());
        return 1;
    }
    return rknn_nsk_call(classify, 0);      /* the runtime needs a deep stack */
}
