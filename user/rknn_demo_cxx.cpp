// rknn_demo_cxx: the same as rknn_demo.c in C++17: std::vector, std::thread,
// a class that owns the context. See docs/RKNN.md, "In a program of your own".
#ifdef __USAGE
%C - classify a picture with Rockchip's RKNN runtime on the NPU, in C++ (ROCK 5B)

runio %C [<model.rknn> [<picture>]]
    model     default /sd/rknn/model.rknn
    picture   the input tensor's bytes; default /sd/rknn/dog.rgb

Needs devrknpu and the runtime's files in /sd/rknn, as rknn_demo.
#endif
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <string>
#include <vector>
#include <fcntl.h>
#include <unistd.h>
#include <nsk.h>
#include "rknn_api.h"
#include "solib/rknn_nsk.h"

static std::vector<unsigned char> read_file(const std::string &path)
{
    std::vector<unsigned char> data;
    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0)
        return data;
    long n = lseek(fd, 0, SEEK_END), done = 0;
    if (n > 0 && lseek(fd, 0, SEEK_SET) == 0) {
        data.resize(static_cast<size_t>(n));
        for (long r; done < n && (r = read(fd, data.data() + done, std::min<long>(n - done, 65536))) > 0;)
            done += r;
    }
    close(fd);
    if (done != n)
        data.clear();
    return data;
}

class Model {
public:
    explicit Model(std::vector<unsigned char> file) : file_(std::move(file))
    {
        if (!file_.empty() && rknn_init(&ctx_, file_.data(), static_cast<uint32_t>(file_.size()), 0, nullptr) != RKNN_SUCC)
            ctx_ = 0;
    }
    ~Model() { if (ctx_) rknn_destroy(ctx_); }
    Model(const Model &) = delete;
    Model &operator=(const Model &) = delete;
    bool ok() const { return ctx_ != 0; }

    // One picture in, the first output as floats out (empty: it failed).
    std::vector<float> run(std::vector<unsigned char> &picture)
    {
        rknn_input in{};
        in.type = RKNN_TENSOR_UINT8;
        in.fmt = RKNN_TENSOR_NHWC;
        in.buf = picture.data();
        in.size = static_cast<uint32_t>(picture.size());
        // all of the model's outputs are fetched in one call
        rknn_input_output_num io{};
        rknn_query(ctx_, RKNN_QUERY_IN_OUT_NUM, &io, sizeof(io));
        std::vector<rknn_output> outs(io.n_output);
        for (uint32_t i = 0; i < io.n_output; i++) {
            outs[i].index = i;
            outs[i].want_float = 1;
        }
        std::vector<float> result;
        if (io.n_output && rknn_inputs_set(ctx_, 1, &in) == RKNN_SUCC && rknn_run(ctx_, nullptr) == RKNN_SUCC &&
            rknn_outputs_get(ctx_, io.n_output, outs.data(), nullptr) == RKNN_SUCC) {
            const float *v = static_cast<const float *>(outs[0].buf);
            result.assign(v, v + outs[0].size / sizeof(float));
            rknn_outputs_release(ctx_, io.n_output, outs.data());
        }
        return result;
    }

private:
    std::vector<unsigned char> file_;
    rknn_context ctx_ = 0;
};

struct Args { std::string model = "/sd/rknn/model.rknn", picture = "/sd/rknn/dog.rgb"; };

static int classify(void *p)
{
    const Args &args = *static_cast<const Args *>(p);
    Model model(read_file(args.model));
    auto picture = read_file(args.picture);
    if (!model.ok() || picture.empty()) {
        std::printf("rknn_demo_cxx: cannot use %s with %s (is devrknpu running, and this started with runio?)\n",
                    args.model.c_str(), args.picture.c_str());
        return 1;
    }
    auto score = model.run(picture);
    std::vector<int> order(score.size());
    std::iota(order.begin(), order.end(), 0);
    auto top = order.begin() + std::min<size_t>(5, order.size());
    std::partial_sort(order.begin(), top, order.end(), [&](int a, int b) { return score[a] > score[b]; });
    for (auto it = order.begin(); it != top; ++it)
        std::printf("class %d: %f\n", *it, static_cast<double>(score[*it]));
    return score.empty();
}

int main()
{
    static char line[256];
    Args args;
    if (nsk_cmdline(line, sizeof(line)) >= 0 && std::strtok(line, " \t")) {
        if (char *word = std::strtok(nullptr, " \t"))
            args.model = word;
        if (char *word = std::strtok(nullptr, " \t"))
            args.picture = word;
    }
    if (rknn_nsk_load(nullptr) != 0) {
        std::printf("rknn_demo_cxx: %s\n", rknn_nsk_error());
        return 1;
    }
    return rknn_nsk_call(classify, &args);  // the runtime needs a deep stack
}
