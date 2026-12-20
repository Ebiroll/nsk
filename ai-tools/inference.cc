#include <esp_nn.h>
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"

extern "C" {
extern const unsigned char digits_model[], digits_cases[], digits_end[];
int kprintf(const char *, ...);
}

// Check that TFLM actually dispatches both layers to the vendor PIE kernel.
static unsigned pie_calls;
extern "C" decltype(esp_nn_fully_connected_s8_riscv_pie) __real_esp_nn_fully_connected_s8_riscv_pie;
extern "C" void __wrap_esp_nn_fully_connected_s8_riscv_pie(
    const int8_t *input, int32_t offset, uint16_t width, const int8_t *weights,
    int32_t weight_offset, const int32_t *bias, int8_t *output, uint16_t channels,
    int32_t zero, int32_t shift, int32_t multiplier, int32_t low, int32_t high) {
    if (width >= 16) ++pie_calls;
    __real_esp_nn_fully_connected_s8_riscv_pie(input, offset, width, weights,
        weight_offset, bias, output, channels, zero, shift, multiplier, low, high);
}

// Called synchronously by the CPU1 accelerator worker, with exclusive PIE use.
extern "C" int run_digits() {
    constexpr unsigned count = 32, pixels = 64, classes = 10;
    constexpr unsigned record = pixels + classes + 1;
    if (digits_cases + count * record != digits_end) return -1;
    const auto *model = tflite::GetModel(digits_model);
    if (model->version() != TFLITE_SCHEMA_VERSION) return -2;
    tflite::MicroMutableOpResolver<1> ops;
    if (ops.AddFullyConnected() != kTfLiteOk) return -3;
    alignas(16) static uint8_t arena[1536];
    tflite::MicroInterpreter interpreter(model, ops, arena, sizeof(arena));
    if (interpreter.AllocateTensors() != kTfLiteOk) return -4;
    auto *input = interpreter.input(0);
    auto *output = interpreter.output(0);
    if (!input || !output || input->type != kTfLiteInt8 || input->bytes != pixels ||
        output->type != kTfLiteInt8 || output->bytes != classes) return -5;
    pie_calls = 0;
    unsigned correct = 0;
    for (unsigned i = 0; i < count; ++i) {
        const auto *image = digits_cases + i * record;
        memcpy(input->data.int8, image, pixels);
        if (interpreter.Invoke() != kTfLiteOk) return -6;
        unsigned best = 0;
        for (unsigned j = 0; j < classes; ++j) {
            int8_t score = output->data.int8[j];
            if (score != static_cast<int8_t>(image[pixels + j])) {
                kprintf("digits mismatch image %u class %u got %d expected %d\n",
                        i, j, score, static_cast<int8_t>(image[pixels + j]));
                return -7;
            }
            if (score > output->data.int8[best]) best = j;
        }
        correct += best == image[pixels + classes];
    }
    if (pie_calls != count * 2) return -8;
    kprintf("TFLM ESP-NN digits %u/%u correct, %u scores match LiteRT, %u PIE calls, arena %u bytes\n",
            correct, count, count * classes, pie_calls, interpreter.arena_used_bytes());
    return 0;
}

// TFLM uses placement new in a fixed arena. Deleting destructors are emitted
// for virtual classes but no heap objects should ever be freed.
extern "C" [[noreturn]] void abort() noexcept {
    kprintf("TFLM fatal error\n");
    __builtin_trap();
}
void operator delete(void*, size_t) noexcept { abort(); }
void operator delete(void*) noexcept { abort(); }
