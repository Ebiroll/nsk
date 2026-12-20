#pragma once
#include <stdint.h>

/* Synchronous thread calls in NSK's shared address space. Keep buffers live
 * until completion and use disjoint output storage. Do not arm IPC timeouts.
 * 16-byte aligned inputs use XespV for complete vectors. Other inputs need
 * only their normal C alignment. Return 0 or a negative NSK error. */
int s31_dot_i8(const int8_t *a, const int8_t *b, unsigned n, int64_t *sum);
int s31_dot_i16(const int16_t *a, const int16_t *b, unsigned n, int64_t *sum);

/* Raw signed INT8 dense layer with row-major weights, no zero point,
 * bias or requantization. Stride is in bytes and may include padding.
 * out[r] = dot(input, weights + r * stride, columns). */
int s31_dense_i8(const int8_t *input, const int8_t *weights, unsigned rows,
                 unsigned columns, unsigned stride, int64_t *out);

#ifdef NSK_TFLM
/* micro_speech on the worker. A null pcm starts a new stream. Returns 1
 * with silence, unknown, yes and no scores (0..255) after an inference. */
int accel_speech(const int16_t *pcm, unsigned count, uint8_t scores[4]);
#endif
