# ESP-NN subset for NSK

Vendored from [Espressif ESP-NN 1.6.0](https://github.com/espressif/esp-nn/tree/52d274223e3df576a56d97846bb851ad4cd43633) under Apache-2.0. See LICENSE. The snapshot includes the upstream public headers, the S31 RISC-V PIE fully connected INT8 implementation and its required internal headers. Only that kernel is built. Other APIs declared by the upstream headers are unavailable.

NSK adds a conditional single-rounding path to `src/common/common_functions.h` to match the host LiteRT reference interpreter. The default upstream double-rounding path remains available when `TFLITE_SINGLE_ROUNDING` is disabled. See [the demo](../../ai-tools/README.md) for reproduction and validation.
