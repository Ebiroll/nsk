// TFLM micro_speech on a live 16 kHz stream: 30 ms windows every 20 ms go
// through the int8 audio preprocessor model, and a one second history of
// features through the yes/no model.
#include <new>
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/micro/kernels/conv.h"
#include "tensorflow/lite/micro/kernels/depthwise_conv.h"
#include "tensorflow/lite/micro/kernels/kernel_util.h"
#include "audio_preprocessor_int8_model_data.h"
#include "micro_model_settings.h"
#include "model.h"

extern "C" void *media_alloc(size_t bytes);
// 16 * groups signed products, both operands 16-byte aligned.
extern "C" int64_t rv_mac8(const void *a, const void *b, unsigned groups);

namespace {
constexpr unsigned kWindow = 480, kStride = 320;
constexpr unsigned kInferEvery = 5;     // strides, 100 ms
constexpr size_t kFeatureArena = 16 * 1024, kModelArena = 30 * 1024;

using FeatureOps = tflite::MicroMutableOpResolver<18>;
using ModelOps = tflite::MicroMutableOpResolver<4>;

// No destructors or guard variables run on NSK. Objects are built in place.
template <class T> struct Slot {
    alignas(T) unsigned char bytes[sizeof(T)];
    T *get() { return reinterpret_cast<T *>(bytes); }
};
Slot<FeatureOps> feature_ops;
Slot<ModelOps> model_ops;
Slot<tflite::MicroInterpreter> feature_slot, model_slot;
tflite::MicroInterpreter *features, *classifier;
int8_t history[kFeatureCount][kFeatureSize];
int16_t window[kWindow];
unsigned filled, strides;

// The one convolution holds nearly all the multiplications. TFLM's portable
// kernel does them one by one. Here the input has a single channel, so each
// output is a dot product of one patch and one filter.
TFLMRegistration depthwise;
TfLiteStatus (*portable_depthwise)(TfLiteContext *, TfLiteNode *);

TfLiteStatus pie_depthwise(TfLiteContext *context, TfLiteNode *node) {
    const auto &p = *static_cast<const TfLiteDepthwiseConvParams *>(node->builtin_data);
    const auto &d = *static_cast<const tflite::OpDataConv *>(node->user_data);
    const auto *in = tflite::micro::GetEvalInput(context, node, 0);
    const auto *filter = tflite::micro::GetEvalInput(context, node, 1);
    const auto *bias = tflite::micro::GetEvalInput(context, node, 2);
    auto *out = tflite::micro::GetEvalOutput(context, node, 0);
    constexpr int kMaxChannels = 8, kMaxPatch = 80;
    const int rows = in->dims->data[1], cols = in->dims->data[2];
    const int high = filter->dims->data[1], wide = filter->dims->data[2];
    const int channels = filter->dims->data[3], patch_size = high * wide;
    if (in->type != kTfLiteInt8 || filter->type != kTfLiteInt8 || !bias ||
        bias->type != kTfLiteInt32 || in->dims->data[0] != 1 || in->dims->data[3] != 1 ||
        channels > kMaxChannels || patch_size > kMaxPatch || patch_size % 16 ||
        p.dilation_height_factor != 1 || p.dilation_width_factor != 1)
        return portable_depthwise(context, node);

    alignas(16) static int8_t weights[kMaxChannels][kMaxPatch], patch[kMaxPatch];
    int32_t sums[kMaxChannels] = {};
    const int8_t *w = filter->data.int8;
    for (int i = 0; i < patch_size; ++i)
        for (int c = 0; c < channels; ++c) sums[c] += weights[c][i] = *w++;

    const int32_t offset = -d.input_zero_point;
    int8_t *result = out->data.int8;
    for (int y = 0; y < out->dims->data[1]; ++y)
        for (int x = 0; x < out->dims->data[2]; ++x) {
            const int top = y * p.stride_height - d.padding.height;
            const int left = x * p.stride_width - d.padding.width;
            int8_t *to = patch;
            for (int r = top; r < top + high; ++r)
                for (int c = left; c < left + wide; ++c)
                    // Padding holds the zero point and so contributes nothing.
                    *to++ = r < 0 || r >= rows || c < 0 || c >= cols
                        ? d.input_zero_point : in->data.int8[r * cols + c];
            for (int c = 0; c < channels; ++c) {
                int32_t sum = rv_mac8(patch, weights[c], patch_size / 16) +
                              offset * sums[c] + bias->data.i32[c];
                sum = tflite::MultiplyByQuantizedMultiplier(
                    sum, d.per_channel_output_multiplier[c], d.per_channel_output_shift[c]);
                sum += d.output_zero_point;
                if (sum < d.output_activation_min) sum = d.output_activation_min;
                if (sum > d.output_activation_max) sum = d.output_activation_max;
                *result++ = sum;
            }
        }
    // rv_mac8 leaves PIE off. The next layer needs it on.
    __asm__ volatile("csrwi 0x7f2, 1" ::: "memory");
    return kTfLiteOk;
}

bool register_ops(FeatureOps &o, ModelOps &m) {
    depthwise = tflite::Register_DEPTHWISE_CONV_2D();
    portable_depthwise = depthwise.invoke;
    depthwise.invoke = pie_depthwise;
    TfLiteStatus results[] = {
        o.AddReshape(), o.AddCast(), o.AddStridedSlice(), o.AddConcatenation(),
        o.AddMul(), o.AddAdd(), o.AddDiv(), o.AddMinimum(), o.AddMaximum(),
        o.AddWindow(), o.AddFftAutoScale(), o.AddRfft(), o.AddEnergy(),
        o.AddFilterBank(), o.AddFilterBankSquareRoot(),
        o.AddFilterBankSpectralSubtraction(), o.AddPCAN(), o.AddFilterBankLog(),
        m.AddDepthwiseConv2D(depthwise), m.AddFullyConnected(), m.AddSoftmax(), m.AddReshape(),
    };
    for (auto r : results) if (r != kTfLiteOk) return false;
    return true;
}

int initialize() {
    static uint8_t *memory;
    if (!memory) memory = static_cast<uint8_t *>(media_alloc(kFeatureArena + kModelArena));
    if (!memory) return -1;
    const auto *front = tflite::GetModel(g_audio_preprocessor_int8_tflite);
    const auto *model = tflite::GetModel(g_model);
    if (front->version() != TFLITE_SCHEMA_VERSION ||
        model->version() != TFLITE_SCHEMA_VERSION) return -2;
    new (feature_ops.bytes) FeatureOps;
    new (model_ops.bytes) ModelOps;
    if (!register_ops(*feature_ops.get(), *model_ops.get())) return -3;
    auto *f = new (feature_slot.bytes)
        tflite::MicroInterpreter(front, *feature_ops.get(), memory, kFeatureArena);
    auto *c = new (model_slot.bytes)
        tflite::MicroInterpreter(model, *model_ops.get(), memory + kFeatureArena, kModelArena);
    if (f->AllocateTensors() != kTfLiteOk || c->AllocateTensors() != kTfLiteOk) return -4;
    if (f->input(0)->bytes != sizeof(window) || f->output(0)->bytes != kFeatureSize ||
        c->input(0)->bytes != sizeof(history) || c->input(0)->type != kTfLiteInt8 ||
        c->output(0)->bytes != kCategoryCount) return -5;
    features = f;
    classifier = c;
    return 0;
}
}  // namespace

// Called by the CPU1 accelerator worker, with exclusive PIE use. A null pcm
// starts a new stream. Writes four scores, 0..255, when the model has run.
// Returns 1 in that case, 0 if it needs more audio, or a negative status.
extern "C" int run_speech(const int16_t *pcm, unsigned count, uint8_t *scores) {
    if (!pcm) {
        if (!features) {
            if (int rc = initialize()) return rc;
        } else if (features->Reset() != kTfLiteOk) return -6;
        memset(history, -128, sizeof(history));
        filled = strides = 0;
        return 0;
    }
    if (!features) return -7;
    int ran = 0;
    while (count) {
        unsigned n = kWindow - filled;
        if (n > count) n = count;
        memcpy(window + filled, pcm, n * sizeof(*pcm));
        pcm += n;
        count -= n;
        filled += n;
        if (filled < kWindow) break;
        memcpy(features->input(0)->data.i16, window, sizeof(window));
        if (features->Invoke() != kTfLiteOk) return -8;
        memmove(history[0], history[1], sizeof(history) - kFeatureSize);
        memcpy(history[kFeatureCount - 1], features->output(0)->data.int8, kFeatureSize);
        memmove(window, window + kStride, (kWindow - kStride) * sizeof(*window));
        filled = kWindow - kStride;
        if (++strides % kInferEvery) continue;
        memcpy(classifier->input(0)->data.int8, history, sizeof(history));
        if (classifier->Invoke() != kTfLiteOk) return -9;
        for (int i = 0; i < kCategoryCount; ++i)
            scores[i] = classifier->output(0)->data.int8[i] + 128;
        ran = 1;
    }
    return ran;
}
