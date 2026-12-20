# INT8 digit recognition on ESP32-S31

This optional NSK firmware runs the TensorFlow Lite Micro interpreter on HP CPU1. It reads a fixed, trusted TFLite FlatBuffer and classifies 32 held-out grayscale images. The default firmware and the IFS contain no demo code, model or test images.

## Run

Install the [S31 build tools and esp-emu](../docs/BSP-ESP32S31.md) first. From the repo root on Linux x86-64 run

```sh
ai-tools/setup.sh
make -j6 BOARD=esp32s31 test-ai
make BOARD=esp32s31 AI_DEMO=1 run
```

At the UART shell type `digits`. The test target runs it twice with the ordinary `accel` self-test in between. The log is in `build/esp32s31-ai/digits.log`. Use `PSRAM_MB=0` to repeat without external RAM. esp32sim 0.4.0 lacks the required PIE instructions.

The setup script checks SHA-256 digests and extracts [ESP-TFLite-Micro 1.4.4](https://github.com/espressif/esp-tflite-micro/tree/131773e66a9860ae88a32bde952676af4615f338) and the Espressif GCC 16.2.0 toolchain under `build/`. To use an existing compatible toolchain, export `ESP_PREFIX` as the absolute path prefix ending in `riscv32-esp-elf-` before setup and build. The regular kernel uses Clang. The demo uses Espressif's assembler and linker for XespV 2.2 and hardware loop relocations. The stripped-down runtime has only the fully connected operator and uses software floating point for preparation.

## What the test checks

- `digits.tflite` is a 3,520-byte signed INT8 MLP with 64 inputs, a 32-unit ReLU layer and ten output scores. Classification uses the largest score.
- `digits.cases` contains 32 records. Each has 64 row-major pixel values, ten signed LiteRT scores and one class label. Pixels from the original 0–16 range are multiplied by seven.
- The model and records are linked in read-only firmware data for the AI build alone. The fixture data and runtime consume SRAM on this port. The interpreter uses 668 bytes of a 1,536-byte static arena with the pinned versions.
- The CPU1 accelerator worker enables PIE and hardware loops around inference. No other thread or interrupt handler can use those extension registers safely. A linker wrapper verifies 64 calls to the ESP-NN PIE kernel on rows at least one vector wide per run.
- All 320 scores must match the independent desktop LiteRT reference exactly. The expected classification result is 31/32, including the original error. This small regression set does not establish accuracy on new data or hardware speed.

## Regenerate the optional fixtures

No host ML packages are required to run the checked-in model. To train again with Python 3.12 and regenerate the reference data, use

```sh
uv venv --python 3.12 build/ai-env
uv pip install --python build/ai-env/bin/python -r ai-tools/requirements.txt
OPENBLAS_NUM_THREADS=1 build/ai-env/bin/python ai-tools/digits.py
```

The generator reserves the first 32 samples of scikit-learn's `load_digits` before training. It transposes and quantizes the learned weights, exports two fully connected operators and computes expected scores with LiteRT's reference kernels. Regenerating on another numerical stack may change the model, so review any fixture changes before updating the expected classification count.

Images and training data are adapted from E. Alpaydin and C. Kaynak (1998), [Optical Recognition of Handwritten Digits](https://doi.org/10.24432/C50P49), UCI Machine Learning Repository, [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/). The original samples are flattened and rescaled for this test.
