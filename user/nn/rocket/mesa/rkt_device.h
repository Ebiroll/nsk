/*
 * NSK: what Mesa's rocket compiler (rkt_coefs.c, rkt_task.c, rkt_regcmd.c,
 * rkt_ml.h) needs from the rest of Mesa, cut down to that: the tensor and
 * operation descriptions of pipe/p_state.h, a buffer type in place of
 * pipe_resource, and a few macros. Buffers are NPU-visible memory from
 * rocket_bo_create() in ../rocket.c.
 *
 * The structures are from Mesa (src/gallium/include/pipe/p_state.h,
 * src/gallium/drivers/rocket/rkt_device.h), Copyright (c) 2024 Tomeu Vizoso
 * and others. SPDX-License-Identifier: MIT
 */
#ifndef RKT_SCREEN_H
#define RKT_SCREEN_H

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX2(a, b) ((a) > (b) ? (a) : (b))
#define MIN2(a, b) ((a) < (b) ? (a) : (b))
#define DIV_ROUND_UP(a, b) (((a) + (b) - 1) / (b))
#define unlikely(x) __builtin_expect(!!(x), 0)
#define UNREACHABLE(why) assert(!why)

static inline unsigned align(unsigned value, unsigned alignment)
{
   return (value + alignment - 1) & ~(alignment - 1);
}

static inline uint32_t fui(float f)
{
   uint32_t u;
   memcpy(&u, &f, sizeof(u));
   return u;
}

/* ceil(log2(|v|)) + 1, as rkt_coefs.c computes it with libm. */
static inline unsigned rkt_num_bits(int32_t v)
{
   uint32_t a = v < 0 ? 0u - (uint32_t)v : (uint32_t)v;
   return a <= 1 ? 1 : (unsigned)(32 - __builtin_clz(a - 1)) + 1;
}

#define ROCKET_DBG_MSGS     1
#define ROCKET_DBG_DUMP_BOS 2
#define DBG_ENABLED(flag) 0
#define DBG(...) do { } while (0)
#define rkt_dump_buffer(...) ((void)0)       /* behind DBG_ENABLED(): never called */

/* ---- pipe/p_state.h ---- */

struct pipe_tensor {
   uint8_t *data;
   unsigned index;
   unsigned dims[4];            /* batch, height, width, channels */
   unsigned rank;
   float scale;
   float *scales;               /* per-axis quantization; NULL: per-tensor */
   int zero_point;
   int *zero_points;
   bool is_signed;
   bool is_constant;
   bool is_external_output;
   uint8_t type_size;
};

enum pipe_ml_operation_type {
   PIPE_ML_OPERATION_TYPE_ADD,
   PIPE_ML_OPERATION_TYPE_CONVOLUTION,
   PIPE_ML_OPERATION_TYPE_POOLING,
};

enum pipe_ml_pooling_type {
   PIPE_ML_POOLING_TYPE_AVG,
   PIPE_ML_POOLING_TYPE_MAX,
};

struct pipe_ml_operation {
   enum pipe_ml_operation_type type;

   struct pipe_tensor **input_tensors;
   unsigned input_count;

   struct pipe_tensor **output_tensors;
   unsigned output_count;

   union {
      struct {
         struct pipe_tensor *weight_tensor;
         struct pipe_tensor *bias_tensor;
         unsigned stride_x;
         unsigned stride_y;
         unsigned padding_top;
         unsigned padding_bottom;
         unsigned padding_left;
         unsigned padding_right;
         bool pointwise;
         bool depthwise;
         int activation_min;
         int activation_max;
         bool relu;
         unsigned dilation_width_factor;
         unsigned dilation_height_factor;
         int nsk_truncate_plus1;    /* NSK: 0 = Mesa decides; n + 1 = CLIP_TRUNCATE n (see rocket.h) */
      } conv;
      struct {
         enum pipe_ml_pooling_type type;
         unsigned stride_x;
         unsigned stride_y;
         unsigned filter_width;
         unsigned filter_height;
         unsigned padding_top;
         unsigned padding_bottom;
         unsigned padding_left;
         unsigned padding_right;
      } pooling;
      struct {
         bool relu;
      } add;
   };
};

struct pipe_ml_device { int unused; };
struct pipe_ml_subgraph { struct pipe_ml_device *device; };
struct pipe_screen { int unused; };
struct pipe_context { struct pipe_screen *screen; };
struct pipe_transfer;

/* ---- buffers: pipe_resource, as much as the compiler touches ---- */

struct pipe_resource { unsigned width0; };

struct rkt_resource {
   struct pipe_resource base;

   uint32_t handle;
   uint64_t phys_addr;          /* the address the NPU uses */
   uint64_t bo_size;
   void *map;
};

static inline struct rkt_resource *
rkt_resource(struct pipe_resource *p)
{
   return (struct rkt_resource *)p;
}

/* ../rocket.c */
struct rkt_resource *rocket_bo_create(unsigned size);
void rocket_bo_free(struct rkt_resource *bo);
void rocket_bo_to_device(struct rkt_resource *bo);      /* the CPU wrote it: the NPU will read it */
void rocket_bo_from_device(struct rkt_resource *bo);    /* the NPU wrote it: the CPU will read it */

#define PIPE_USAGE_DEFAULT 0
#define PIPE_MAP_READ  1
#define PIPE_MAP_WRITE 2

static inline struct pipe_resource *
pipe_buffer_create(struct pipe_screen *screen, unsigned bind, unsigned usage, unsigned size)
{
   (void)screen, (void)bind, (void)usage;
   struct rkt_resource *bo = rocket_bo_create(size);
   return bo ? &bo->base : NULL;
}

static inline unsigned pipe_buffer_size(struct pipe_resource *res) { return res->width0; }

/* The transfer is the buffer itself, with the access in its lowest bit. */
static inline void *
pipe_buffer_map(struct pipe_context *pcontext, struct pipe_resource *res, unsigned access,
                struct pipe_transfer **transfer)
{
   (void)pcontext;
   if (!res) {                  /* out of NPU memory: rocket_bo_create() has noted it */
      *transfer = NULL;
      return NULL;
   }
   if (access & PIPE_MAP_READ)
      rocket_bo_from_device(rkt_resource(res));
   *transfer = (struct pipe_transfer *)((uintptr_t)res | ((access & PIPE_MAP_WRITE) ? 1 : 0));
   return rkt_resource(res)->map;
}

static inline void
pipe_buffer_unmap(struct pipe_context *pcontext, struct pipe_transfer *transfer)
{
   (void)pcontext;
   if ((uintptr_t)transfer & 1)
      rocket_bo_to_device((struct rkt_resource *)((uintptr_t)transfer & ~(uintptr_t)1));
}

static inline void
pipe_resource_reference(struct pipe_resource **dst, struct pipe_resource *src)
{
   if (*dst && !src)
      rocket_bo_free(rkt_resource(*dst));
   *dst = src;
}

#endif /* RKT_SCREEN_H */
