# Rockchip's RKNN runtime on NSK

The RK3588's NPU has two software stacks. NSK already has the open one: Mesa's "rocket" compiler in `user/nn/rocket` and the server `devrocket` (see [NN.md](NN.md)). The other is Rockchip's own: models converted to `.rknn` files by their toolkit, and run by a closed library, `librknnrt.so`, built for Linux and glibc. This page is about loading that library, unchanged, into an NSK program.

Status in one paragraph: `rknn_load` loads `librknnrt.so` 2.5.0 with GNU `libstdc++.so.6` and `libgcc_s.so.1` from files, links them with no symbol left unresolved, runs their constructors, and calls the rknn API. On a ROCK 5B with `devrknpu` running (NSK's NPU driver for the runtime, a second server next to `devrocket`) it does real inference: Rockchip's MobileNet V1 example gives its reference answer for the example's dog picture, class 156 at 0.884766, in 3 ms for `rknn_inputs_set()` plus `rknn_run()`. Without a driver `rknn_init()` fails the way it does on a Linux board without one: the library's own two log lines and return code -1. In QEMU there is a stand-in for the driver (`--fake-dev`, no NPU behind it) that shows what the runtime asks.

## Run a model on the NPU

On the ROCK 5B, with the three libraries and a model in `/sd/rknn` (next section):

```
nsk# slay devrocket
nsk# runio devrknpu
rknpu: Rockchip NPU version 1179210309, 3 cores, IOMMUs on, interrupts: /dev/rknpu
nsk# runio rknn_load --model /sd/rknn/model.rknn --input /sd/rknn/dog.rgb
...
rknn_init() = 0 (RKNN_SUCC) after 34 ms, context 0x1000aafe60
rknn_query(RKNN_QUERY_SDK_VERSION) = 0: api "2.5.0 (74ea630ce8@2026-09-30T09:41:17)", driver "0.9.8"
rknn_query(RKNN_QUERY_INPUT_ATTR) = 0: "input", 4 dimensions (1, 224, 224, 3), 150528 bytes
rknn_inputs_set() and rknn_run() = 0 (RKNN_SUCC) after 3 ms
rknn_outputs_get() = 0 (RKNN_SUCC): 4004 bytes
output 0, 1001 values; the largest: [156] 0.884766 [155] 0.054016 [205] 0.003677 [284] 0.002974 [285] 0.000189
rknn_destroy() = 0
nsk# cat /dev/rknpu
...
core 0  npu@fdab0000  interrupt 142  50 tasks
jobs    1 run, 0 failed; 50 tasks, 2937 us in all; 0 stopped by the IOMMUs
```

- The NPU has one driver at a time. `devrocket` is started at boot (it serves `net_run --use_npu`, `detect`, `santa`); `devrknpu` refuses to start while `/dev/rocket` is there, or a `devrknpu` already. Back again: `slay devrknpu`, then `runio devrocket`. No restart of the board is needed either way.
- `rknn_load` needs `runio`: the memory objects are DMA memory that the program takes itself.
- `--input <file>` is the input tensor's bytes as they are; for this model 224x224 RGB, 150528 bytes. From a picture on a PC: `python3 -c "from PIL import Image; open('dog.rgb','wb').write(Image.open('dog_224x224.jpg').convert('RGB').tobytes())"` (the pictures are in `rknpu2/examples/rknn_mobilenet_demo/model` of rknn-toolkit2). Without it `--run` uses a grey picture. `--loops <n>` runs n times.
- With the server the device log is quiet unless a request fails; `-v` shows every request.

## Licence

`librknnrt.so` is under Rockchip's "RKNN SDK License" (`LICENSE` in [github.com/airockchip/rknn-toolkit2](https://github.com/airockchip/rknn-toolkit2)). In short, and not as legal advice: it may be used, copied and modified for developing and testing applications for Rockchip's products; it may **not** be decompiled, disassembled or reverse-engineered; Rockchip can end the licence. So:

- The library is **not in this repository** and must not be added. `tools/get-rknn.sh` fetches it into `build/` (which git ignores).
- Nothing here was learned by looking inside it. The loader reads what any dynamic linker reads (ELF headers, the dynamic section, symbol and relocation tables), and the shim sees which C library functions the library calls with which arguments. The names of the driver's requests come from the Linux driver's public header (GPL-2.0), [`rknpu_ioctl.h`](https://github.com/rockchip-linux/kernel/blob/develop-5.10/drivers/rknpu/include/rknpu_ioctl.h).
- An image built with `RKNN_TEST=1` contains the library. It is for a test on your own machine, not for passing on.

`libstdc++.so.6` and `libgcc_s.so.1` are GCC's (GPL-3.0 with the runtime library exception), taken from Debian 12's arm64 packages.

## Fetch and run

```sh
tools/get-rknn.sh                 # librknnrt.so, libstdc++.so.6, libgcc_s.so.1 -> build/rknn (10 MiB, SHA-256 checked)
```

On a board with an SD card: copy `build/rknn/` to the card as `/sd/rknn` (and a model), then

```
nsk# run rknn_load --model /sd/rknn/mobilenet_v1.rknn
```

In QEMU the `virt` boards have no card, so the files go into the image, on request only:

```sh
make BOARD=virt RKNN_TEST=1 RKNN_MODEL=/path/to/mobilenet_v1.rknn     # image grows from 5 to 20 MiB
RKNN_TEST=1 RKNN_MODEL=/path/to/mobilenet_v1.rknn ./run.sh virt       # run.sh calls make: give it the same settings
nsk# run rknn_load --model /lib/rknn/model.rknn
nsk# run rknn_load --model /lib/rknn/model.rknn --fake-dev --run
```

A plain `make` afterwards packs the image without them again. `rknn_load` itself is in every image (209 KiB); without the files it says where to get them. Options: `--lib <dir>` (default `/sd/rknn`, then `/lib/rknn`), `--model <file>` (without it `rknn_init()` gets 1 KiB that is not a model), `--fake-dev` and `--fake-dev=rknpu` (below), `--run`, `--env NAME=value` (for example `RKNN_LOG_LEVEL=5`), `-v` (every file and environment variable the libraries ask for).

`mobilenet_v1.rknn` is in the toolkit's repository under `rknpu2/examples/rknn_mobilenet_demo/model/RK3588/`.

## What it prints

Without a driver (QEMU, `virt`, 4 CPUs; repeats cut):

```
nsk# run rknn_load --model /lib/rknn/model.rknn
glibc printf: 9 formats checked, ok
librknnrt.so: file 7997 KiB, loaded at 0x1000000000, 8068 KiB
    relocations: 27212 RELATIVE, 241 ABS64, 137 GLOB_DAT, 523 JUMP_SLOT, 2 TLSDESC, 0 TPREL, 0 unsupported
    symbol references: 782 to other libraries, 116 to NSK's glibc table, 5 weak and undefined, 0 UNRESOLVED
libstdc++.so.6: file 2123 KiB, loaded at 0x10007f3000, 2136 KiB
    relocations: 988 RELATIVE, 2704 ABS64, 549 GLOB_DAT, 1071 JUMP_SLOT, 3 TLSDESC, 0 TPREL, 0 unsupported
    symbol references: 4155 to other libraries, 160 to NSK's glibc table, 11 weak and undefined, 0 UNRESOLVED
    thread-local storage: 32 bytes (0 initialised) at tp + 128
libgcc_s.so.1: file 130 KiB, loaded at 0x1000a0a000, 196 KiB
    relocations: 3 RELATIVE, 0 ABS64, 5 GLOB_DAT, 51 JUMP_SLOT, 0 TLSDESC, 0 TPREL, 0 unsupported
    symbol references: 33 to other libraries, 19 to NSK's glibc table, 4 weak and undefined, 0 UNRESOLVED
ehtest.so: file 5 KiB, loaded at 0x1000a4d000, 16 KiB
    ...
loaded 10416 KiB in 85 ms, linked in 31 ms against a table of 240 C library symbols; 0 problems
librknnrt.so: 142 constructors run
libstdc++.so.6: 16 constructors run
libgcc_s.so.1: 2 constructors run
exceptions: throw int and catch: 42 (42)  std::out_of_range from vector::at(): 19 (19)  destructors while unwinding 3 frames: 15 (15)
thread-local: main thread 1001, 1002 (1001, 1002)  second thread 1005 (1005)  -> ok
rknn API: 28 of 28 functions found
model /lib/rknn/model.rknn: 4693865 bytes
calling rknn_init()
rknpu_dev: open("/dev/rknpu", O_RDWR) -> ENOENT
rknpu_dev: stat or access("/dev/dri") -> ENOENT
glibc stub: chown: "/dev/dri", 0, 0: nothing done
glibc stub: chmod: "/dev/dri", 0755: nothing done
rknpu_dev: stat or access("/dev/dri/card0") -> ENOENT
glibc stub: __xmknod: "/dev/dri/card0", 020660: ENOSYS
rknpu_dev: open("/dev/dri/card0", O_RDWR) -> ENOENT
rknpu_dev: open("/dev/dri/card0", O_RDWR) -> ENOENT
rknpu_dev: stat or access("/proc/dri/0") -> ENOENT
    ... the same for card0 once more, then card1 to card15 ...
rknpu_dev: open("/proc/dri/0/name", O_RDONLY) -> ENOENT
    ... to /proc/dri/7/name ...
E RKNN: [00:00:08.071] failed to open rknpu module, need to insmod rknpu dirver!
E RKNN: [00:00:08.074] failed to open rknn device!
rknn_init() = -1 (RKNN_ERR_FAIL) after 155 ms, context 0x0
device requests logged: 78; C library stubs the libraries called: 3 (chown, chmod, __xmknod)
rknn_load: done
```

The lines starting `E RKNN:` are the library's own. `ehtest.so` is a test library of ours (below).

## How it works

Everything is in `user/solib`, linked into the program that wants it; `rknn.mk` has the build rules.

**The loader** (`solib.c`, `solib.h`). An NSK program is a static executable; the kernel's ELF loader is not involved. The program reads the library file itself: the `PT_LOAD` segments go into one piece of anonymous memory, then the relocations are applied (`RELATIVE`, `ABS64`, `GLOB_DAT`, `JUMP_SLOT`, `TLSDESC`, `TLS_TPREL`, `IRELATIVE`; every symbol is bound at load time, there is no lazy binding), the instruction cache is brought up to date, and `DT_INIT` and `DT_INIT_ARRAY` are run, a library's dependencies first. A symbol is looked up by name and version (`GLIBCXX_3.4.11` and the like) in the loaded libraries in load order, then in the table the program gives the loader. A weak reference nobody defines stays 0, as on Linux; any other is printed by name, and the libraries are then not run.

**The one kernel change.** The memory must be executable, and `mmap()` only gave out data pages. Now `mmap(..., PROT_READ | PROT_WRITE | PROT_EXEC, MAP_ANON, ...)` maps the pages executable for EL0: `proc_mmap_anon()` got an `exec` argument (`src/proc.c`, `src/kernel.c` at `__KER_MMAP_ANON`, `include/kernel.h`), `mmap()` passes it (`user/lib/unistd.c`), `PROT_EXEC` is in `<sys/mman.h>`. The pages are writable and executable at once; there is no `mprotect()`. Cleaning the caches needs no kernel call: EL0 may already use `dc cvau` and `ic ivau`.

**Thread-local storage.** NSK gives every thread a copy of the program's TLS image at a fixed place before the thread pointer, and nothing can be added later. So the program itself carries a block for the libraries: `solib_tls_block` in `solib.c`, 4 KiB of `.tdata`. Each library with a `PT_TLS` segment gets a part of it, which makes a library's variable sit at the same offset from the thread pointer in every thread. A `TLSDESC` relocation then becomes a three-instruction function that returns that offset. Initial values (`.tdata` of a library) are copied into the calling thread's block and into the program's TLS image in memory, which is where the kernel copies from for every thread created afterwards; for that the program is linked with two `--defsym` options (see `rknn.mk`) that tell the loader where its image is. `libstdc++` has 32 bytes of TLS, all zero; `ehtest.so` tests the initialised kind.

**C++ exceptions.** `librknnrt.so` throws and catches inside itself, with `libstdc++`'s runtime and `libgcc_s`'s unwinder. The unwinder finds a library's unwind tables by asking the dynamic linker, `_dl_find_object()`; the loader answers with the library's `PT_GNU_EH_FRAME`. That is all it takes. The NSK program itself still has no unwind tables: an exception must be caught inside the libraries.

**The C library the libraries expect** (`glibc_*.c`, `glibc.h`). The three libraries import 238 symbols that none of them defines: glibc's. `glibc_tab.c` is a table from each name to either NSK's own function, where the two systems agree (`memcpy`, `malloc`, `sin`, a `FILE *` passed around), or a translating function `g_<name>`:

| File | What it translates |
|---|---|
| `glibc_file.c` | `open` flags, `struct stat` and `struct dirent` in glibc's aarch64 layout, the `__xstat` family, `mmap` (anonymous; a file is copied in), `ioctl`, `poll`; sends every path in `/dev`, `/sys`, `/proc` to the device layer |
| `glibc_pthread.c` | glibc's 48-byte mutex and condition variable and 56-byte rwlock, with NSK's object inside; recursive mutexes from a static initialiser; threads get a 512 KiB stack and the libraries' TLS values |
| `glibc_locale.c` | the "C" locale as a glibc locale object with real `ctype` tables (`libstdc++` reads them directly), `nl_langinfo`, the `_l` functions, 32-bit wide characters for ASCII |
| `glibc_printf.c` | the `printf` family with glibc's flags and sizes (`#`, `+`, `j`, `t`, `%m`, `%n`), any line length; the digits are NSK's |
| `glibc_misc.c` | `errno` (Linux's numbers for NSK's), `getenv` (what `--env` set), `getauxval`, `clock_gettime` clock numbers, glibc's `struct tm`, `syscall`, `dlopen`/`dlsym`, `_dl_find_object` |

A function that is only a stand-in prints `glibc stub: name: arguments: what it did` the first time it is called, and `rknn_load` lists the ones that were called at the end.

**The device layer** (`rknpu_dev.c`). Every `open`, `stat`, `ioctl`, `mmap`, `read`, `poll` and `close` that concerns `/dev`, `/sys` or `/proc` (but NSK's `/proc/boot`) arrives in this one file. It prints the request decoded (`rknpu_dev: ...`) and refuses it. This is where the NPU server gets connected.

**The test library** (`ehtest.cpp`, built as a Linux shared object by `RKNN_TEST=1`): throws an `int` and catches it, lets `libstdc++` throw `std::out_of_range` and catches it as `std::exception&`, unwinds three frames with destructors, and counts in an initialised `thread_local` from two threads.

## What the runtime asks of the driver

Found by running `rknn_load` with a stand-in for the driver, `--fake-dev`: the device nodes exist, version questions are answered as an RK3588 board with driver 0.9.8 answers them, a "memory object" is ordinary memory with an invented device address, power requests are accepted. Nothing computes: a job is refused. In order (model: MobileNet V1, 4.7 MB):

```
rknpu_dev: open("/dev/rknpu", O_RDWR) -> ENOENT
rknpu_dev: stat or access("/dev/dri") (faked) -> 0x0
rknpu_dev: stat or access("/dev/dri/card0") (faked) -> 0x0
rknpu_dev: open("/dev/dri/card0", O_RDWR) (faked) -> 0x4000
rknpu_dev: ioctl(/dev/dri/card0, 0xc0406400 = DRM_IOWR(0x0, 64) DRM_IOCTL_VERSION) (faked) -> 0x0            (twice: lengths, then text)
rknpu_dev: close(/dev/dri/card0) -> 0x0
    ... stat, open, DRM_IOCTL_VERSION twice again ...
rknpu_dev: ioctl(/dev/dri/card0, 0xc0106401 = DRM_IOWR(0x1, 16) DRM_IOCTL_GET_UNIQUE) (faked) -> 0x0         (twice)
rknpu_dev: open("/dev/dri/card0", O_RDWR) (faked) -> 0x4001
rknpu_dev: ioctl(/dev/dri/card0, 0xc0106407 = DRM_IOWR(0x7, 16) DRM_IOCTL_SET_VERSION) (faked) -> 0x0
rknpu_dev: ioctl(/dev/dri/card0, 0xc0106401 = DRM_IOWR(0x1, 16) DRM_IOCTL_GET_UNIQUE) (faked) -> 0x0         (twice)
rknpu_dev: ioctl(/dev/dri/card0, 0xc0086440 = DRM_IOWR(0x40, 8) DRM_IOCTL_RKNPU_ACTION {flags=0 GET_HW_VERSION, value=4294967295}) (faked) -> 0x0
rknpu_dev: ioctl(/dev/dri/card0, 0xc0086440 = DRM_IOWR(0x40, 8) DRM_IOCTL_RKNPU_ACTION {flags=1 GET_DRV_VERSION, value=0}) (faked) -> 0x0
rknpu_dev: ioctl(/dev/dri/card0, 0xc0086440 = DRM_IOWR(0x40, 8) DRM_IOCTL_RKNPU_ACTION {flags=20 POWER_ON, value=0}) (faked) -> 0x0
rknpu_dev: ioctl(/dev/dri/card0, 0xc0086440 = DRM_IOWR(0x40, 8) DRM_IOCTL_RKNPU_ACTION {flags=19 SET_PROC_NICE, value=4294967277}) (faked) -> 0x0
rknpu_dev: ioctl(/dev/dri/card0, 0xc0086440 = DRM_IOWR(0x40, 8) DRM_IOCTL_RKNPU_ACTION {flags=1 GET_DRV_VERSION, value=0}) (faked) -> 0x0
    for each of three memory objects ("task" 9360 bytes flags 0x40b, "weight" 4632832 bytes, "internal" 2157568 bytes, both flags 0x403):
rknpu_dev: ioctl(/dev/dri/card0, 0xc0086440 = DRM_IOWR(0x40, 8) DRM_IOCTL_RKNPU_ACTION {flags=18 GET_IOMMU_EN, value=0}) (faked) -> 0x0
rknpu_dev: ioctl(/dev/dri/card0, 0xc0306442 = DRM_IOWR(0x42, 48) DRM_IOCTL_RKNPU_MEM_CREATE {flags=0x40b, size=9360, sram_size=0, iommu_domain_id=0, core_mask=0x1}) (faked) -> 0x0
rknpu_dev: ioctl(/dev/dri/card0, 0xc008640a = DRM_IOWR(0xa, 8) DRM_IOCTL_GEM_FLINK) (faked) -> 0x0
rknpu_dev: ioctl(/dev/dri/card0, 0xc00c642d = DRM_IOWR(0x2d, 12) DRM_IOCTL_PRIME_HANDLE_TO_FD) (faked) -> 0x0
rknpu_dev: ioctl(/dev/dri/card0, 0xc0106443 = DRM_IOWR(0x43, 16) DRM_IOCTL_RKNPU_MEM_MAP {handle=1}) (faked) -> 0x0
rknpu_dev: mmap(/dev/dri/card0, offset 0x100000000, 9360 bytes, prot 0x3, flags 0x1) (faked) -> 0x1000f35000
rknpu_dev: ioctl(/dev/dri/card0, 0xc0206445 = DRM_IOWR(0x45, 32) DRM_IOCTL_RKNPU_MEM_SYNC {flags=0x3, obj_addr=0x1000f35000, offset=0, size=9360}) (faked) -> 0x0
    ...
rknn_init() = 0 (RKNN_SUCC) after 88 ms, context 0x1000ab4e30
rknn_query(RKNN_QUERY_SDK_VERSION) = 0: api "2.5.0 (74ea630ce8@2026-09-30T09:41:17)", driver "0.9.8"
rknn_query(RKNN_QUERY_IN_OUT_NUM) = 0: 1 inputs, 1 outputs
rknn_query(RKNN_QUERY_INPUT_ATTR) = 0: "input", 4 dimensions (1, 224, 224, 3), 150528 bytes
    rknn_inputs_set(): two more memory objects the same way, 150528 and 2048 bytes
rknn_inputs_set() = 0 (RKNN_SUCC)
calling rknn_run()
rknpu_dev: ioctl(/dev/dri/card0, 0xc0206445 = DRM_IOWR(0x45, 32) DRM_IOCTL_RKNPU_MEM_SYNC {flags=0x1, obj_addr=0x1000f39000, offset=4414400, size=209024}) (faked) -> 0x0
rknpu_dev: ioctl(/dev/dri/card0, 0xc0206445 = DRM_IOWR(0x45, 32) DRM_IOCTL_RKNPU_MEM_SYNC {flags=0x1, obj_addr=0x10015ed000, offset=0, size=150528}) (faked) -> 0x0
rknpu_dev: ioctl(/dev/dri/card0, 0xc0686441 = DRM_IOWR(0x41, 104) DRM_IOCTL_RKNPU_SUBMIT {flags=0x1, timeout=6000, task_start=0, task_number=150, priority=1, task_obj_addr=0x1000f35000, task_base_addr=0x0, core_mask=0x0, fence_fd=-1, subcore_task={0+50, 0+50, 0+50, 0+0, 0+0}}) -> ENODEV
E RKNN: [00:00:05.958] failed to submit!, op id: 1, op name: Conv:MobilenetV1/MobilenetV1/Conv2d_0/Relu6, flags: 0x1, task start: 0, task number: 50, run task counter: 0, int status: 0, ...
rknn_run() = -19 (not one of rknn_api.h's codes)
rknpu_dev: ioctl(/dev/dri/card0, 0xc0086440 = DRM_IOWR(0x40, 8) DRM_IOCTL_RKNPU_ACTION {flags=21 POWER_OFF, value=0}) (faked) -> 0x0
    for each memory object: close(its dma-buf), DRM_IOCTL_RKNPU_MEM_DESTROY {handle, obj_addr=0x0}
rknn_destroy() = 0
```

With `RKNN_LOG_LEVEL=5` the runtime also tries to read `/sys/kernel/debug/rknpu/freq`, `/sys/kernel/debug/clk/clk_scmi_ddr/clk_rate`, `/sys/kernel/debug/clk/scmi_clk_ddr/clk_rate` and `/sys/class/devfreq/dmc/cur_freq`, goes on without them, and submits the model a layer at a time.

The driver's other form, one node `/dev/rknpu` without DRM (`--fake-dev=rknpu`), is tried first by the runtime. There the six requests come with the `'r'` numbers (`IOCTL_RKNPU_ACTION` = `0xc0087200`), but memory is not asked of the driver: the runtime opens `/dev/dma_heap/system` and wants `DMA_HEAP_IOCTL_ALLOC`. That path was not followed further.

Two things seen on the way:

- When a memory object cannot be created, the runtime logs `failed to malloc npu memory` and then writes through a null pointer (the process ends with a data abort inside `memset`, called from the library). The server must not fail there.
- With no driver at all the runtime tries to make the device nodes itself (`chown`, `chmod` and `mknod` on `/dev/dri`), as libdrm does.

## Versions

What the numbers in this document were measured with (ROCK 5B, 12 December 2026):

| Part | Version |
|---|---|
| RKNN runtime, `librknnrt.so` | 2.5.0 (`74ea630ce8@2026-09-30T09:41:17`), from rknn-toolkit2 tag v2.5.0 |
| driver version the runtime is told (`RKNPU_GET_DRV_VERSION`) | 0.9.8, the vendor Linux driver's whose job handling `devrknpu` follows (Rockchip's kernel, branch develop-6.1) |
| NPU hardware version (the cores' version registers) | 1179210309 (0x46495245) |
| converter for the `.rknn` files made here | rknn-toolkit2 2.3.2 (Python 3.10, TensorFlow 2.14.0, ONNX 1.16.1), target `rk3588` |
| Rockchip's own example model | `rknn_mobilenet_demo/model/RK3588/mobilenet_v1.rknn` of rknn-toolkit2 v2.5.0 |
| GNU libraries the runtime needs | `libstdc++.so.6` and `libgcc_s.so.1` of GCC 12.2.0 (Debian 12, arm64) |
| C++ for NSK programs (`rknn_demo_cxx`) | clang 18, libc++ and libc++abi 18.1.8 |
| NSK | 0.17 with the changes of that tree (NSK is 0.21 now) |

`rknn_load` and `rknn_demo` print the first two (`rknn_query(RKNN_QUERY_SDK_VERSION)`); `devrknpu` and `cat /dev/rknpu` print the third.

## Results and times, against net_run

The same models and the same picture on both ways to the NPU: NSK's own `net_run --use_npu` (reads the `.tflite` file, driver `devrocket`) and Rockchip's runtime (reads a `.rknn` file made from that `.tflite` by the converter, driver `devrknpu`). Times are for one inference, the average of 20 to 100; for the runtime it is `rknn_inputs_set()` plus `rknn_run()` measured by the program.

MobileNet V1 1.0 224, quantised (`mobilenet_v1_1.0_224_quant.tflite`), picture `hopper.raw` (Grace Hopper in uniform; class 653 is "military uniform"):

| How | Time | Largest outputs |
|---|---|---|
| `net_run`, CPU, one thread | 1722.6 ms | 653: 218/255 = 0.855, 907: 11/255 = 0.043, 466: 3/255 = 0.012 |
| `net_run --use_npu` (29 of 31 operations on the NPU, 43 tasks) | 5.48 ms | 653: 217/255 = 0.851, 907: 11/255 = 0.043, 466: 3/255 = 0.012 |
| RKNN, the same model converted, one core | 3.16 ms | 653: 0.8125, 907: 0.0430, 466: 0.0117 |
| RKNN, the same model converted, three cores (`--core-mask 7`) | 1.57 ms | the same |
| RKNN, Rockchip's `mobilenet_v1.rknn`, one core / three cores | 3.16 ms / 1.59 ms | 653: 0.8120, 907: 0.0688, 458: 0.0065 |

The answer is the same, to within the last steps of the 8-bit output: 0.8125 is 208/256, where the CPU's exact arithmetic gives 218/255. Rockchip's own file is another quantisation of the network, hence its different second and third values.

MobileNet V2 1.0 224, quantised, the same picture:

| How | Time | Largest outputs |
|---|---|---|
| `net_run --use_npu` (54 of 65 operations on the NPU, 64 tasks) | 26.2 ms | 653, then 458, 753, 835 |
| RKNN, one core / three cores | 3.71 ms / 1.81 ms | 653, then 753, 835, 458 |

PoseNet (MobileNet V1 1.0, 257x257, float), a grey picture, times only:

| How | Time |
|---|---|
| `net_run`, CPU, one thread (`skeleton` with four threads: 608 ms) | 1829 ms |
| `net_run --use_npu` | nothing goes to the NPU: `user/nn/rocket` does quantised models only |
| RKNN (as 16-bit floats on the NPU), one core / three cores | 17.5 ms / 13.4 ms, of which the run itself by the runtime's own count (`RKNN_QUERY_PERF_RUN`) is 7.1 ms / 3.0 ms; the rest is `rknn_inputs_set()` turning the 8-bit picture into floats on the CPU |

The four outputs have the sizes `net_run` gives (5508, 11016, 10368, 10368 bytes); their values were not compared.

What explains the times: `devrocket` starts every task itself, with a message and an interrupt for each (43 for MobileNet V1), and what the NPU cannot do in `user/nn/rocket` runs on one CPU thread in between. The runtime hands a core its whole chain of tasks at once and gets one interrupt back, and its compiler puts every layer of these models on the NPU. With three cores the runtime splits each layer across them.

The SSD detector (`detect.tflite`, 262 ms for an inference with `net_run --use_npu`) could not be compared: the converter refuses the model's `TFLite_Detection_PostProcess` operation, so it would have to be cut off and done in the program.

Commands, for the first table:

```
nsk# runio net_run --container /sd/mnv1.tflite --input_list /sd/mnv1.txt --top 5 --use_npu --iterations 20
nsk# slay devrocket
nsk# runio devrknpu
nsk# runio rknn_load --model /sd/rknn/mnv1.rknn --input /sd/hopper.raw --loops 50
nsk# runio rknn_load --model /sd/rknn/mnv1.rknn --input /sd/hopper.raw --loops 50 --core-mask 7
```

A `.rknn` file is made on a PC (x86-64 Linux, Python 3.8 to 3.12; `pip install rknn-toolkit2`, and TensorFlow for `.tflite` input):

```python
from rknn.api import RKNN
r = RKNN()
r.config(target_platform='rk3588')
r.load_tflite(model='mnv1.tflite')
r.build(do_quantization=False)      # a quantised model keeps its own; a float model runs as 16-bit floats
r.export_rknn('mnv1.rknn')
```

## In a program of your own

A program calls the RKNN API by name, written against Rockchip's `rknn_api.h` as a Linux program would be. `user/solib/rknn_nsk.c` makes every `rknn_` name a function of the program; two calls are NSK's:

```c
#include "rknn_api.h"                   /* Rockchip's; tools/get-rknn.sh puts it in build/rknn/include */
#include "solib/rknn_nsk.h"

static int work(void *arg)
{
    rknn_context ctx;
    if (rknn_init(&ctx, model, model_size, 0, 0) != RKNN_SUCC)
        return 1;

    rknn_input in = { 0 };
    in.type = RKNN_TENSOR_UINT8;
    in.fmt  = RKNN_TENSOR_NHWC;
    in.buf  = picture;                  /* 224 x 224 x 3 bytes for MobileNet */
    in.size = picture_size;
    rknn_inputs_set(ctx, 1, &in);
    rknn_run(ctx, 0);

    rknn_output out = { 0 };            /* a model with n outputs: an array of n, fetched in one call */
    out.want_float = 1;
    rknn_outputs_get(ctx, 1, &out, 0);
    /* ... out.buf holds out.size / 4 floats ... */
    rknn_outputs_release(ctx, 1, &out);
    rknn_destroy(ctx);
    return 0;
}

int main(void)
{
    if (rknn_nsk_load(0) != 0) {        /* loads /sd/rknn/librknnrt.so and what it needs; once */
        printf("%s\n", rknn_nsk_error());
        return 1;
    }
    return rknn_nsk_call(work, 0);      /* runs work() on a thread with a 960 KiB stack */
}
```

- `rknn_nsk_load(dir)` loads and links the three libraries (2.7 s on the ROCK 5B, nearly all of it reading 10 MB from the SD card); `dir` 0 means `/sd/rknn`, then `/lib/rknn`. Before it, every `rknn_` function returns `RKNN_ERR_FAIL`.
- The runtime needs a deep stack; NSK's first thread has 64 KiB. Call the API from a thread with 512 KiB or more, or through `rknn_nsk_call()`.
- To build: put the program's name in `RKNN_PROGS` (C, `user/<name>.c`) or `RKNN_CXX_PROGS` (C++17, `user/<name>.cpp`) in `rknn.mk`. The rules add the include paths, `user/solib` and the two `--defsym` options the loader needs. They build only when `build/rknn/include/rknn_api.h` is there (`tools/get-rknn.sh`), and the C++ one only with libc++ fetched (docs/CXX.md).
- To run: `devrknpu` must be running, and the program is started with `runio`.
- In C++ the header is used as it is. The program itself is built without exceptions (docs/CXX.md); the runtime's own exceptions stay inside the loaded libraries.

Two complete examples, both classify a picture and print the five most likely classes: [user/rknn_demo.c](../user/rknn_demo.c) and, with `std::vector` and a class that owns the context, [user/rknn_demo_cxx.cpp](../user/rknn_demo_cxx.cpp).

```
nsk# runio rknn_demo /sd/rknn/mnv1.rknn /sd/hopper.raw
RKNN runtime 2.5.0 (74ea630ce8@2026-09-30T09:41:17), driver 0.9.8
class 653: 0.812500
class 907: 0.042969
class 466: 0.011719
class 401: 0.007812
class 458: 0.007812
the run took 3075 us
```

### santa_rknn: the camera, the model on the NPU, the hat

`santa_rknn` is `santa` (docs/NN.md) with its pose model computed by the runtime on the NPU: the same camera pictures, the same PoseNet (converted to `posenet.rknn` as shown above), the same decoder for several people, the same hat. It is the example of the API in a program that does something, and the two programs side by side show what the NPU is worth:

```
nsk# runio santa --file /sd/hopper.yuy2 --text
santa: /sd/posenet.tflite (PoseNet), 257 x 257, 31 operations; read in 167 ms; 4 threads
picture 1: 1 person, 1 hat; model 609.6 ms   God Jul!
  person  34 %   left  38 %, top  31 %,  39 % wide,  44 % high; 6 of 17 points; hat at eyes 51 %, 31 %
nsk# runio santa_rknn --file /sd/hopper.yuy2 --text
santa_rknn: /sd/rknn/posenet.rknn (PoseNet on the NPU, 3 cores), 257 x 257; RKNN runtime 2.5.0 (74ea630ce8@2026-09-30T09:41:17), driver 0.9.8; read in 47 ms
picture 1: 1 person, 1 hat; model 15.1 ms   God Jul!
  person  34 %   left  38 %, top  31 %,  39 % wide,  44 % high; 6 of 17 points; hat at eyes 51 %, 31 %
```

| | `santa` (CPU, four threads) | `santa_rknn` (NPU, three cores) | `santa_rknn --cores 1` |
|---|---|---|---|
| the model, one picture | 609 ms | 14.0 ms, of which the run on the NPU 3.1 ms | 19.2 ms, of which 7.2 ms |
| the same picture from a file: person, box, eyes | 34 %, hat at 51 %, 31 % | the same line, digit for digit | the same |
| live from the camera, text only | 641 ms a picture; every ninth or tenth of the camera's pictures | 66 ms a picture: every picture the camera gives, 15 a second | |

The 11 ms of the model's time that is not the NPU's is the runtime on the CPU: turning the picture's 198147 float32 values into the NPU's 16-bit floats, and the four outputs back.

Without `--text` the picture is drawn in the terminal as `santa` draws it. All of the difference between the two programs is in [user/pose.h](../user/pose.h) between the two `---- RKNN ----` lines: `pose_open()` (`rknn_init()`, `rknn_set_core_mask()`, the queries for the input's and outputs' shapes), `pose_run()` (`rknn_inputs_set()` with `RKNN_TENSOR_FLOAT32`, `rknn_run()`, `rknn_outputs_get()` with `want_float`) and `pose_close()`. One thing found on the way: for this model `RKNN_QUERY_OUTPUT_ATTR` says `NCHW` in `fmt` while the dimensions (1 x 9 x 9 x 17) and the data are channels last; the program goes by the dimensions.

For a `.tflite` model without Rockchip's runtime, NSK's own library is `user/nn`: see "Using it from a program" in [NN.md](NN.md).

## The device server: devrknpu

`devrknpu` (`user/devrknpu.c`) is an NSK process that serves `/dev/rknpu`. It is a second version of `devrocket`, which stays as it is: the hardware side (power domains, clocks, reset, the IOMMUs with their one page table, an interrupt per core as a pulse) is `devrocket`'s code, copied. What differs is what a job is. `devrocket` gets single tasks and starts each one; the vendor's Linux driver (`drivers/rknpu` in Rockchip's kernel, GPL-2.0, `rknpu_job.c`), and so `devrknpu`, gives each core a chain of tasks that the core's program counter unit walks by itself, and gets one interrupt at the end of the chain.

The split between the program (`rknpu_dev.c`) and the server (requests in `user/solib/rknpu_msg.h`):

| Request of the runtime | Where it is answered |
|---|---|
| the DRM node: `DRM_IOCTL_VERSION`, `GET_UNIQUE`, `SET_VERSION`, `GEM_FLINK`, `PRIME_HANDLE_TO_FD` | in `rknpu_dev.c`: the node exists when `/dev/rknpu` can be opened |
| `RKNPU_ACTION` | in `rknpu_dev.c`: hardware version and IOMMU state from the server (`DCMD_ROCKET_INFO`), driver version 0.9.8; power and nice requests accepted (the server keeps the NPU on) |
| `RKNPU_MEM_CREATE`, `MEM_DESTROY` | the program takes cached, contiguous DMA memory (`nsk_dma_alloc_cached()`) and asks the server for an NPU address for it (`DCMD_ROCKET_MAP`, `DCMD_ROCKET_UNMAP`, the same requests as `devrocket`'s); that address is `dma_addr` |
| `RKNPU_MEM_MAP` + `mmap()` | the program's own mapping of that memory |
| `RKNPU_MEM_SYNC` | `nsk_dma_sync()` on the range |
| `RKNPU_SUBMIT` | the program reads the first and last task of each core's range out of the task object (`struct rknpu_task`, 40 bytes; `subcore_task[]` and `core_mask` as the vendor driver reads them; no core named means core 0) and sends `DCMD_RKNPU_RUN`. The server writes the registers as `rknpu_job_subcore_commit_pc()` does, waits for each core's interrupt, checks the status against the last task's `int_mask`, and returns status, task counter and time. A fault at the IOMMU, a memory error or the job's timeout ends the job with a message and resets the cores |

The kernel changed in one place for this: one DMA allocation may be 64 MiB (it was 4 MiB), because the runtime wants a model's weights in one object (4.6 MB for MobileNet V1).

## Stubs, and which were called

Stand-ins that log their first call: `chdir`, `link`, `symlink`, `truncate`, `chmod`, `chown`, `fchmod`, `fchmodat`, `utimensat`, `__xmknod`, `statvfs`, `sendfile`, `fpathconf` (other than name and path length), `dirfd`, `fdopendir`, `fdopen`, `poll` (not on a device), `mmap` with `MAP_FIXED` or shared and writable on a file, `openat`/`unlinkat` relative to a directory, `pthread_create` with attributes, `syscall` (other than `gettid`, `getpid`), `system`, `arc4random`/`getentropy` (not entropy: seeded from the clock), `getauxval` for unknown types, `sysconf` for unknown names, `clock_gettime` for CPU-time clocks, `__wcsftime_l`, `iconv_open`, `iconv`. Quiet stand-ins with a fixed answer: `setvbuf`, `setlocale`/`newlocale` (only "C"), `gettext` and friends, `getcwd` ("/"), `geteuid` (0), `readlink` (EINVAL), `dlopen` (only what is loaded), `__cxa_finalize`.

Called by the runtime in the runs above: `chown`, `chmod` and `__xmknod`, and those only when no device node was found. With `--fake-dev` none was called. The runtime also asked `getauxval(AT_HWCAP)` (answered: FP and Advanced SIMD, no more) and for the environment variables `RKNN_LOG_LEVEL`, `RKNN_MIN_TIMEOUT_MS`, `RKNN_INTERNAL_MEM_TYPE`, `RKNN_WEIGHT_MEM_TYPE` and `LIBGL_DEBUG`. It opened no ordinary file and started no thread up to the failed job (with `RKNN_LOG_LEVEL=5` it tries to write `dumps/*.npy`, a relative path, which fails).

## Limits

- Three models have run on the NPU (MobileNet V1 and V2 quantised, PoseNet as 16-bit floats), on one core and on three (`rknn_set_core_mask()`). Not tried: a model with operators the runtime runs on the CPU in threads, `rknn_create_mem()` and the zero-copy API, non-blocking jobs and fences (a job always waits here).
- `getauxval(AT_HWCAP)` hides what the board's cores have beyond ARMv8.0 (half-precision floats, dot product), so the runtime's CPU code paths will not use them.
- A memory object is one contiguous piece of DMA memory, at most 64 MiB, and all programs together have 384 MiB of NPU addresses, given out one after the other and taken back only when every object is gone. A program that crashes loses its DMA memory until the board restarts (the kernel does not take DMA memory back at exit); its NPU addresses are released.
- `devrknpu` and `devrocket` cannot run together.
- The table has what these three libraries import, 240 names. Another library will ask for more; the loader names what is missing.
- Libraries are never unloaded, `DT_FINI` is not run (destructors registered with `__cxa_atexit` run at `exit()`), `dlopen()` loads nothing (the runtime's optional OpenCL path).
- TLS: 4 KiB for all libraries together, alignment up to 64, only the static models (`TLSDESC`, `TPREL`); no `__tls_get_addr`. A thread that existed before `solib_link()` and is not the one that called it has zeros, not initial values, until it calls `solib_thread_attach()`.
- Exceptions cannot pass through NSK code: not out of a callback NSK's C library calls (`pthread_once`, a thread's start function, `qsort`), not out of the API into the program. An uncaught one ends in `std::terminate()` and `abort()`.
- Code memory is writable and executable. Segments are not write-protected after relocation (`PT_GNU_RELRO` is ignored).
- One locale, "C"; wide characters convert only for ASCII.
- A file `mmap()` is a private copy. Linux text files in `/proc` and `/sys` cannot be opened as streams even when the device layer would have them.
- Library threads have 512 KiB stacks (glibc: 8 MiB, on demand); NSK allows 960 KiB and 32 threads per process. `rknn_load` runs the libraries on a 960 KiB stack.

## Sizes

| What | Size |
|---|---|
| `rknn_load`: text, and in the image | 163 KiB, 209 KiB |
| of that `user/solib` (loader 8 KiB, glibc shim 45 KiB, device layer 8 KiB), about | 61 KiB |
| the three libraries as files | 10.0 MiB |
| the three libraries in memory (all pages present, none shared) | 10.2 MiB |
| load and link time in QEMU | 0.1 to 0.5 s (reading the files) + 0.03 s |
| MobileNet V1 after `rknn_init()`: the model file read in 4.5 MiB, "weight" object 4.4 MiB, "internal" 2.1 MiB | 11 MiB |

## Files

```
user/solib/solib.c, solib.h    the loader
user/solib/glibc_*.c, glibc.h  the C library the libraries expect
user/solib/rknpu_dev.c         the device layer: the runtime's requests, to devrknpu or to the log and the stand-in
user/solib/rknpu_msg.h         what a program says to devrknpu
user/devrknpu.c                the NPU's driver for the runtime (ROCK 5B)
user/solib/ehtest.cpp          test library (RKNN_TEST=1)
user/solib/rknn_nsk.c, rknn_nsk.h  the RKNN API's names as functions of a program
user/rknn_load.c               the program
user/rknn_demo.c, rknn_demo_cxx.cpp  examples: inference in a C and in a C++ program
user/santa_rknn.c              santa with its model on the NPU (user/skeleton.c and user/pose.h with POSE_RKNN)
rknn.mk                        build rules; RKNN_TEST=1
tools/get-rknn.sh              fetches the three libraries into build/rknn
```
