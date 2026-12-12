/*
 * Rockchip's RKNN API in an NSK program, C or C++.
 *
 * The program is written against Rockchip's own rknn_api.h, as on Linux,
 * and calls rknn_init(), rknn_run() and the rest by name. The functions
 * live in librknnrt.so, which is loaded from files at run time:
 *
 *     #include "rknn_api.h"            (tools/get-rknn.sh puts it in build/rknn/include)
 *     #include "solib/rknn_nsk.h"
 *
 *     if (rknn_nsk_load(0) != 0)       (once, before the first rknn_ call)
 *         printf("%s\n", rknn_nsk_error());
 *
 * The runtime wants a deeper stack than NSK's first thread has (64 KiB):
 * call it from a thread with 512 KiB or more, or let rknn_nsk_call() run a
 * function of the program on one (960 KiB) and wait for it.
 *
 * The NPU's driver for the runtime must run (runio devrknpu), and the
 * program must be started with runio. See docs/RKNN.md.
 */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif

/* Load librknnrt.so and what it needs from `dir` (NULL: /sd/rknn, then
 * /lib/rknn), link and initialise them. 0, or -1 and rknn_nsk_error() says
 * why. Calling an rknn_ function without this returns RKNN_ERR_FAIL. */
int rknn_nsk_load(const char *dir);
const char *rknn_nsk_error(void);

/* Run fn(arg) on a thread with a 960 KiB stack and return what it returns. */
int rknn_nsk_call(int (*fn)(void *arg), void *arg);

#ifdef __cplusplus
}
#endif
