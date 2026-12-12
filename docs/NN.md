# Running TensorFlow Lite models: user/nn and net_run

NSK runs `.tflite` model files without TensorFlow Lite. `user/nn` is a reader for the model file and the operations of a quantised convolutional network, in about 600 lines of C. `net_run` is a command built on it, after Qualcomm's `snpe-net-run`.

On the ROCK 5B the convolutions can run on the RK3588's NPU (`--use_npu`): see "The NPU of the ROCK 5B". Elsewhere everything runs on the CPU; the BeagleY-AI's DSP cores (`devthames`) are not connected yet.

## net_run

    net_run --container <model.tflite> [--input_list <file>] [--output_dir <dir>]
            [--iterations <n>] [--top <n>] [--profile] [--use_npu] [--verify]

| Option | Meaning |
| --- | --- |
| `--container` | The model file. |
| `--input_list` | A text file. Each line names one raw file for each input of the model, separated by spaces. Lines starting with `#` are skipped. Without the option the model runs once on zeros. |
| `--output_dir` | Outputs are written to `<dir>/Result_<n>/<output name>.raw`, `n` counting the lines from 0. Without the option nothing is written. |
| `--iterations` | Run each line this many times, for timing. |
| `--top` | Print the largest elements of the first output (the classes of a classifier). |
| `--profile` | Print the time of each operation of the last run. |
| `--use_npu` | ROCK 5B: let the NPU compute what it can. The program then needs I/O privilege: the shell's `net_run` command gives it; a copy on the card is started with `runio /sd/net_run ...`. |
| `--verify` | With `--use_npu`: compute each result on the CPU too and say how far the NPU's is from it. |

A raw file is the tensor's bytes and nothing else: for an image input of 1x128x128x3 uint8, 49152 bytes of RGB. Output files are the same. For each output a checksum (FNV-1a) is printed, so two runs can be compared without moving files.

    nsk# net_run --container /sd/mobilenet.tflite --input_list /sd/in.txt --top 3
    net_run: /sd/mobilenet.tflite, 497264 bytes, 31 operations, prepared in 4908 us
      input  0: input                        uint8 [1x128x128x3], 49152 bytes
      output 0: MobilenetV1/Predictions/Reshape_1 uint8 [1x1001], 1001 bytes
    Result_0:
      MobilenetV1/Predictions/Reshape_1: 1001 bytes, checksum c35f5ef7
        top 1: element 534, value 136
    net_run: 1 inference, 106881 us each on average

Differences from `snpe-net-run`: the container is a `.tflite` file, not a DLC; raw files hold the tensor's own type (uint8 or int8), not float32; nothing is written unless `--output_dir` is given, because the image filesystem is read-only (write to `/sd`); there are no `--use_gpu` / `--use_dsp` options yet.

Models and inputs reach the board on the SD card (`tools/netupdate.py <ip> model.tflite --name model.tflite --no-reboot`), or go into the image as `/lib/models/...`:

    make BOARD=virt NN_MODELS=<directory>

## What is provided

| Operation | Data types |
| --- | --- |
| CONV_2D, DEPTHWISE_CONV_2D | uint8; int8 with a scale for each output channel |
| AVERAGE_POOL_2D | uint8, int8 |
| ADD (same shapes) | uint8, int8 |
| RESHAPE, SQUEEZE | any |
| SOFTMAX, LOGISTIC | uint8 |
| CONCATENATION | uint8 (inputs with other scales are rescaled) |
| TFLite_Detection_PostProcess (custom) | uint8 boxes and scores in, float out; the "fast" non-maximum suppression |

Float models (`nn_float.h`) have their own kernels, for float32 tensors and the index arithmetic (int64) an exported detector carries:

| Operation | Notes |
| --- | --- |
| CONV_2D, DEPTHWISE_CONV_2D | weights float32, or int8 with a scale per output channel (a "dynamic range" model); grouped convolutions |
| MAX_POOL_2D, RESIZE_NEAREST_NEIGHBOR, PAD | |
| LOGISTIC, SOFTMAX, ADD, SUB, MUL | the smaller input repeated (broadcasting) |
| BATCH_MATMUL, REDUCE_MAX, TOPK_V2 | |
| CONCATENATION, STRIDED_SLICE, TRANSPOSE, TILE, GATHER, GATHER_ND, CAST, RESHAPE | any element type |
| ADD, MUL, FLOOR_MOD, LESS | int64 |

That is all of MobileNet V1 and V2 and of SSD MobileNet V1 (quantised), and of Ultralytics' YOLO pose models exported with the selection step inside (float). A model with another operation, a float model, or one with several graphs is refused when it is loaded, with a message naming the operation.

The arithmetic is TensorFlow Lite's own fixed-point arithmetic, so the output is the same bytes. This is checked on the PC:

    make host-net_run
    tools/net_run_check.py mobilenet_v1_1.0_224_quant.tflite

The script runs three random inputs through TensorFlow's interpreter with its reference kernels and through `build/host/net_run`, and compares the outputs byte for byte. The three models tried (MobileNet V1 0.25/128 and 1.0/224, MobileNet V2 1.0/224, all uint8) give no difference. The int8 kernels have not been checked against a model yet.

The SSD model (`detect.tflite`, COCO, 300 x 300) was compared with TensorFlow 2.21 in the same way, picture and detections: the boxes, classes and scores are the same.

The float kernels were compared on a yolo26n-pose model (256 x 256, int8 weights, 470 operations) and one picture: the person's score is 0.948, TensorFlow's default kernels give 0.948 and its reference kernels 0.956; boxes and points differ by 0.017 at most, as much as TensorFlow's two sets of kernels differ from each other. For int8 weights TensorFlow quantises each convolution's input to 8 bits; here the weights are made float when the model is loaded and the arithmetic is float.

Two things are there for large float models:

- `nn_load_lean()` in place of `nn_load()`: tensors between operations share memory (one's memory is reused after the last operation that reads it). The pose model's tensors are 52 MB when each has its own, which a program on the ROCK 5B does not get. Such a model takes no delegate.
- `nn_set_threads(n)`: convolution and logistic run in n threads.

The kernels are plain loops, written to be right, not fast; the float convolution is laid out so that the compiler makes its inner loop SIMD.

## Using it from a program

The library is two files, `user/nn/nn.h` and `user/nn/nn.c`. It needs `malloc`, `free`, `memcpy`, `memset`, `memcmp`, `strlen` and nothing else; it must be compiled with the floating-point registers allowed (it computes scales in floating point when a model is loaded).

In C:

```c
#include "nn/nn.h"

char error[160];
nn_model *m = nn_load(file_bytes, file_size, error, sizeof(error));
if (!m) { printf("%s\n", error); return 1; }

const struct nn_tensor_info *in = nn_input(m, 0);     /* dims, type, bytes, scale, zero_point */
memcpy(nn_input_data(m, 0), pixels, in->bytes);

if (nn_invoke(m)) { printf("%s\n", nn_error(m)); return 1; }

const uint8_t *scores = nn_output_data(m, 0);
/* real value = scale * (stored value - zero_point) */
nn_free(m);
```

`file_bytes` must stay in memory until `nn_free()`: weights are read from it in place. `nn_invoke()` may be called any number of times; inputs and outputs keep their addresses.

### From C++

`nn.h` is wrapped in `extern "C"`, so a C++ program includes it and calls the same functions. Compile `nn.c` as C and your own files as C++, and link them together:

```cpp
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>
#include "nn/nn.h"

class Model {
public:
    explicit Model(std::vector<uint8_t> file) : file_(std::move(file)) {
        char error[160];
        m_ = nn_load(file_.data(), file_.size(), error, sizeof(error));
        if (!m_) throw std::runtime_error(error);
    }
    ~Model() { nn_free(m_); }
    Model(const Model &) = delete;
    Model &operator=(const Model &) = delete;

    // One inference: input 0 in, a copy of output 0 back.
    std::vector<uint8_t> run(const uint8_t *input) {
        std::memcpy(nn_input_data(m_, 0), input, nn_input(m_, 0)->bytes);
        if (nn_invoke(m_)) throw std::runtime_error(nn_error(m_));
        auto *out = static_cast<const uint8_t *>(nn_output_data(m_, 0));
        return std::vector<uint8_t>(out, out + nn_output(m_, 0)->bytes);
    }

private:
    std::vector<uint8_t> file_;     // the model's bytes: weights are read from here
    nn_model *m_ = nullptr;
};
```

On Linux or QNX:

    cc  -O2 -c user/nn/nn.c -Iuser
    c++ -O2 -Iuser myapp.cpp nn.o -o myapp

On NSK itself there is no C++ yet: the build has no C++ compiler rule and no C++ runtime (no `new`, no standard library). A C++ program for NSK needs that first; a program written without the standard library and without exceptions (`-ffreestanding -fno-exceptions -fno-rtti`, its own `operator new` on `malloc`) could be built with a new Makefile rule, and would call `nn.h` exactly as above.

The same calls as TensorFlow Lite's C API, side by side, for code that is to run on both:

| TensorFlow Lite (C API) | user/nn |
| --- | --- |
| `TfLiteModelCreate(data, size)` | `nn_load(data, size, error, sizeof(error))` |
| `TfLiteInterpreterCreate`, `TfLiteInterpreterAllocateTensors` | done by `nn_load` |
| `TfLiteInterpreterGetInputTensor`, `TfLiteTensorCopyFromBuffer` | `nn_input_data` and `memcpy` |
| `TfLiteInterpreterInvoke` | `nn_invoke` |
| `TfLiteInterpreterGetOutputTensor`, `TfLiteTensorData` | `nn_output_data` |
| `TfLiteTensorQuantizationParams` | `nn_input(m, i)->scale`, `->zero_point` |
| `TfLiteInterpreterDelete`, `TfLiteModelDelete` | `nn_free` |

## Command lines for programs

`net_run` needed something NSK programs did not have: arguments as words. A program is still entered with two numbers; what is new is that the line it was started with is kept by the kernel, and `nsk_cmdline(buf, size)` returns it (the program's path, then whatever followed). The shell passes on what is typed after `run <program>`, and `net_run ...` is a shell command that starts `/proc/boot/net_run` with its arguments.

## The NPU of the ROCK 5B

    net_run --container /sd/mnv1.tflite --input_list /sd/mnv1.txt --top 3 --use_npu --verify

`user/nn/rocket` is a delegate for `nn`, in the sense TensorFlow Lite uses the word: `nn` asks it about each operation, and every run of consecutive operations it accepts becomes one step that it compiles once and then runs. It has three parts:

| Part | Files | What it does |
| --- | --- | --- |
| Delegate | the end of `rocket.c` | Describes `nn`'s operations the way Mesa's Teflon frontend describes TensorFlow Lite's. |
| Compiler | `mesa/` | Mesa's rocket driver (`rkt_coefs.c`, `rkt_task.c`, `rkt_regcmd.c` unchanged but for two lines, `rkt_ml.c` adapted): lays out weights and biases for the NPU and writes lists of register writes, split into tasks. MIT licence, Mesa commit fa4b2995 of the thames-v4 branch. `rkt_registers.h` is generated from Mesa's `registers.xml`. |
| Client | the start of `rocket.c`, `rocket_msg.h` | Allocates DMA memory for the buffers and talks to the driver with `devctl()` messages: map a buffer, unmap it, run a list of tasks, tell the state. |
| Driver | `user/devrocket.c`, `rocket_power.h` | A server, started by the board's `/etc/init.sh`, that registers `/dev/rocket`. What Linux's `drivers/accel/rocket` does in the kernel: power domains, clocks and reset, the IOMMUs, interrupts, and a scheduler that hands tasks to the three cores. `cat /dev/rocket` shows its state. The same server is also `/dev/accel/accel0`, the name Linux gives its first compute accelerator. |

It takes CONV_2D, DEPTHWISE_CONV_2D (depth multiplier 1) and AVERAGE_POOL_2D (odd square windows, no padding) of uint8 models with one scale per tensor. ADD stays on the CPU for now, although Mesa can fuse it into the convolution before it.

Measured on the board, MobileNet V1 1.0 224 on one picture:

| | Time per inference | Result |
| --- | --- | --- |
| CPU (one Cortex-A55, about 1.2 GHz) | 1720 ms | element 653, value 218 |
| NPU (29 of 31 operations), three cores | 5.5 ms | element 653, value 217; 2 of 1001 values differ from the CPU's, by 1 |
| NPU, `--npu_one_core` | 6.0 ms | the same |

Of the 5.5 ms, about 3 ms is the NPU working (43 tasks); the rest is the CPU rearranging the input picture into the NPU's layout and the messages to the driver. MobileNet V2 runs too (54 of 65 operations on the NPU, 26 ms against 1520 ms), with the same top class but larger differences: 596 of 1001 values, by 5 at most.

### Calibration: a plan for each model

Mesa's compiler sets one field, CLIP_TRUNCATE (how many low bits of a convolution's sum the NPU drops before scaling), from a list of weight scales of the models it was tested with. For another model nothing says the value is right, and some layers come out wrong whatever it is. So the delegate can find out by trying:

    net_run --container /sd/detect.tflite --input_list /sd/ssd.txt --npu_calibrate

runs the model on the CPU, then every operation the NPU could take alone, on the input the CPU had for it, with CLIP_TRUNCATE 0, 1 and 2, and compares with the CPU's output. An operation gets the setting that agrees within 3 (of 0..255), or stays on the CPU when none does. The result is written next to the model as `<model>.npu`, a text file, and `--use_npu` reads it when it is there (`rocket_calibrate()`, `rocket_plan_text()`, `rocket_plan_parse()` in `rocket.h`). It takes about 4 s for the SSD model. Without a plan file Mesa's list decides, as for the MobileNets above.

SSD MobileNet V1 on the board, one picture:

| | Time per inference | Result |
| --- | --- | --- |
| CPU | 2315 ms | 3 detections |
| NPU with the plan (37 of 64 operations) | 261 ms | the same 3 classes; 3 of the scores differ, by 6 of 255 at most |
| NPU without a plan (39 operations) | 88 ms | wrong detections |

Every layer agrees with the CPU within 1 at setting 0, except two: operations 3 and 4, the depthwise and the pointwise convolution with a 75 x 75 output, are wrong at every setting. Why is not known (the MobileNets have no layer of an odd size that large). They stay on the CPU and cost 154 of the 261 ms. Operations 27 to 34 stay on the CPU too: their RELU6 has an output zero point other than 0, which Mesa refuses.

Other options for looking into such things: `--npu_skip 3,4` (these stay on the CPU), `--npu_limit <n>` (only operations before n go to the NPU), and `--verify`, which now also names each operation at the end of an NPU run whose output differs from the CPU's.

How the driver works:

- **IOMMU.** Each core has a Rockchip IOMMU (core 0 has two). The driver gives all of them one page table: a buffer the client maps gets an address from 0x10000000 up, with an unmapped page after it, and the NPU sees nothing else. A task that reads or writes outside its buffers stops with a page fault, which the driver reports with the address ("stopped by the IOMMUs" in `/dev/rocket`), instead of touching other memory.
- **Interrupts.** Each core's interrupt (142, 143, 144) arrives as a pulse; the driver waits for it with Linux's 500 ms timeout. A core that times out or faults is reset.
- **Scheduler, three cores.** A client sends all the tasks of an inference in one message, in groups: one group per operation. Groups run one after the other, since each needs the output of the one before. Inside a group every free core takes the next task. MobileNet V1 has 43 tasks in 29 operations, so only the operations split into several tasks gain: of 2150 tasks in 50 inferences, core 0 ran 1450, core 1 600 and core 2 100.
- **Weights.** Mesa lets the tasks of one operation share the weights the first of them loaded into the core's buffer, which ties them to one core and one order. By default the delegate switches that off, so each task loads the weights itself and any core can run it. `--npu_one_core` (`rocket_spread_tasks = 0`) keeps Mesa's way; the results are the same.

`devrocket` takes two numbers: the cores to use (1 to 3; 0: all) and mode bits (1: poll instead of interrupts, 2: IOMMUs off, the NPU then gets physical addresses, 8: only look, change nothing). For example `slay devrocket`, then `runio /proc/boot/devrocket 1 3`.

What still differs from Linux:

- **One address space** for the NPU, shared by all clients, where Linux has one per open file. A client can therefore name another client's buffer in a task.
- **A submit waits** until its tasks are done; the driver serves one message at a time, so two programs take turns per inference.
- **Clients need I/O privilege**, because they allocate the DMA memory themselves (`net_run` from the shell gets it with `--use_npu`). A buffer is at most 4 MiB (one DMA allocation), which the two MobileNets fit.
- A program that ends without `nn_free()` has its buffers unmapped from the NPU by the driver, but the DMA memory itself is lost until the next boot: the kernel does not take it back on its own. `nn_free()` gives it back (`nsk_dma_free()`, new).

From a program:

```c
#include "nn/nn.h"
#include "nn/rocket/rocket.h"

nn_model *m = nn_load(file, size, error, sizeof(error));
const char *bad = rocket_open();                /* opens /dev/rocket */
if (!bad)
    nn_set_delegate(m, rocket_delegate(), 0);   /* returns how many operations the NPU took */
nn_invoke(m);
```

On the PC (`make host-net_run`) `--use_npu` is a dry run: Mesa's compiler runs, the tasks do nothing and the outputs are not computed.

The shell's `clock` prints the cores' clock and the range `clock <MHz>` may set, from `/dev/board`. On this board that is served by `rkboard` and the range is one value: the A55 cores run at about 1.25 GHz from a ring oscillator, the most their start-up voltage allows, and NSK has no driver for the regulator. So the CPU kernels cannot be made faster that way.

## detect: a camera, the model and the picture in the terminal

    runio /proc/boot/devusb 0xfc880000 6     the camera driver (the ROCK 5B's /etc/init.sh starts it)
    detect                                   until Ctrl-C; detect --frames 20

`detect` reads pictures from the USB camera driver (TCP port 5151 on the board itself), runs `/sd/detect.tflite` (SSD MobileNet V1, COCO, with `/sd/labelmap.txt`) on each, and prints the picture with a box around what it found, people in green, the name and score written on the box, and under the picture a line for each thing: class, score, place.

- **The picture** is sent with the kitty graphics protocol (320 x 240, RGB, redrawn in place), so the terminal must know it: kitty, WezTerm, Ghostty or Konsole, through ssh or telnet. `--text` leaves the picture out and works in any terminal; `--cols <n>` sets its width in character cells (64).
- **The camera driver** is `devusb` in mode 6: a UVC camera with a bulk endpoint on a USB 2 (EHCI) port, 640 x 480, 8-bit grey (Y8) or YUY2. A whole picture is queued as one chain of transfers; about 15 pictures a second reach a client. A camera without a bulk stream (most webcams; tried with a Microsoft LifeCam HD-3000, YUY2) is read over its isochronous endpoint instead, as mode 4 does. `tools/uvcview.py <board> --png x.png` fetches a picture to the PC.
- **The NPU** is used with the model's plan (above). When `/sd/detect.tflite.npu` is not there, the first picture makes it, which takes about 6 s. `--cpu` computes on the CPU.
- A grey picture is stretched in contrast (1 % to 99 %) before the model sees it, since the model was trained on colour photographs.

Measured with the e-con See3CAM_20CUG: 277 ms a picture (262 ms the model, 6 ms reading the picture, 5 ms converting it) without the picture in the terminal, so about 3.6 pictures a second; 2.3 s a picture with `--cpu`.

Known problems: about one picture in 40 arrives 640 bytes short and is dropped by the driver. If the camera driver ends, port 5151 stays taken until the next boot.

## skeleton: people and their skeletons

    skeleton                                 until "slay skeleton"; skeleton --frames 20

`skeleton` is `detect`'s sibling for a pose model. The default is PoseNet, TensorFlow's open pose model (Apache 2.0), as `/sd/posenet.tflite`:

    curl -LO https://storage.googleapis.com/download.tensorflow.org/models/tflite/posenet_mobilenet_v1_100_257x257_multi_kpt_stripped.tflite
    python3 tools/netupdate.py <board> posenet_mobilenet_v1_100_257x257_multi_kpt_stripped.tflite --name posenet.tflite --no-reboot --board rock5b

It is a float MobileNet V1 for 257 x 257 pictures (31 operations, 13 MiB) that gives heat maps, offsets and displacements on a 9 x 9 grid; `user/pose.h` turns them into people as PoseNet's own multi-person decoder does. An Ultralytics pose model with its selection step inside is understood as well (`--model`; tried: yolo26n-pose, 256 x 256, float with int8 weights). For each person `skeleton` draws the box with "person" and the score on it, and the skeleton: the points the model is at least 40 % sure of (`--points`), joined by lines, the person's left side orange, the right blue. The 17 points are COCO's (nose, eyes, ears, shoulders, elbows, wrists, hips, knees, ankles). Camera, terminal and options are as for `detect` (both use `user/campic.h`); `--threshold` is 25 by default.

The camera's 4 : 3 picture goes into the model's square one unsqueezed, with grey bars above and below.

It is a float model, so the NPU cannot take it; it runs on the CPU, in four threads by default (`--threads`). Measured on the ROCK 5B:

| | Model, per picture |
| --- | --- |
| 1 thread | 1657 ms |
| 2 threads | 876 ms |
| 4 threads | 496 ms |

These are for yolo26n-pose. PoseNet takes 608 ms a picture in four threads (682 ms with camera and terminal).

## santa: a red hat on every head

    santa                                    until "slay santa"; santa --skeleton draws the skeletons too

`santa` is `skeleton` under another name (`user/santa.c` includes `user/skeleton.c`) with `--hats` on: for every person whose two eyes the model sees, it draws a Father Christmas hat into the picture. The white band sits above the eyes, as wide as the head (from the ears if they are seen, else from the eyes) and turned as the line between the eyes is; the red cone falls to one side and ends in a white ball. The text under the picture says where each hat went.

With the camera that is 590 ms a picture, 1.7 pictures a second.

`santa_rknn` is the same program with the model computed on the NPU by Rockchip's RKNN runtime, 14 ms a picture in place of 609 ms: see [RKNN.md](RKNN.md).

## What is missing

- The BeagleY-AI's DSP cores: `devthames` starts them and stops there. Mesa's thames compiler would be connected the way rocket's is.
- On the NPU: ADD, int8 models, an address space per client; the two layers of the SSD model above.
- More operations: MAX_POOL_2D, PAD, int8 SOFTMAX, the regular (not "fast") non-maximum suppression.
- Speed: the 8-bit kernels have no SIMD and no threads.
- Float models on the NPU: it computes in 8 bits, so they would have to be quantised models.
- `net_run` does not wait at the shell: the prompt comes back at once and the output follows.
