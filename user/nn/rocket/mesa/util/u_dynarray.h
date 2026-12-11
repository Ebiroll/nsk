/* NSK: Mesa's util/u_dynarray.h, the part the rocket compiler uses.
 * SPDX-License-Identifier: MIT */
#ifndef NSK_U_DYNARRAY_H
#define NSK_U_DYNARRAY_H
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct util_dynarray {
   void *data;
   unsigned size;       /* bytes in use */
   unsigned capacity;
};

#define UTIL_DYNARRAY_INIT ((struct util_dynarray){0, 0, 0})

static inline void *
util_dynarray_grow_bytes(struct util_dynarray *buf, unsigned bytes)
{
   if (buf->size + bytes > buf->capacity) {
      unsigned capacity = buf->capacity ? buf->capacity * 2 : 256;
      while (capacity < buf->size + bytes)
         capacity *= 2;
      void *data = realloc(buf->data, capacity);
      if (!data)
         return NULL;
      buf->data = data;
      buf->capacity = capacity;
   }
   void *p = (char *)buf->data + buf->size;
   buf->size += bytes;
   return p;
}

static inline bool
util_dynarray_resize_bytes(struct util_dynarray *buf, unsigned bytes)
{
   if (bytes > buf->size)
      return util_dynarray_grow_bytes(buf, bytes - buf->size) != NULL;
   buf->size = bytes;
   return true;
}

static inline void
util_dynarray_fini(struct util_dynarray *buf)
{
   free(buf->data);
   *buf = UTIL_DYNARRAY_INIT;
}

#define util_dynarray_append_typed(buf, type, v)                             \
   do {                                                                      \
      type *nsk_slot = util_dynarray_grow_bytes((buf), sizeof(type));        \
      if (nsk_slot)                                                          \
         *nsk_slot = (v);                                                    \
   } while (0)
#define util_dynarray_append(buf, v) util_dynarray_append_typed(buf, __typeof__(v), v)
#define util_dynarray_resize(buf, type, n) util_dynarray_resize_bytes((buf), (unsigned)((n) * sizeof(type)))
#define util_dynarray_begin(buf) ((buf)->data)
#define util_dynarray_num_elements(buf, type) ((buf)->size / (unsigned)sizeof(type))
#define util_dynarray_element(buf, type, idx) ((type *)(buf)->data + (idx))
#define util_dynarray_pop_ptr(buf, type) ((buf)->size -= sizeof(type), (type *)((char *)(buf)->data + (buf)->size))
#define util_dynarray_foreach(buf, type, elem)                               \
   for (type *elem = (type *)(buf)->data;                                    \
        elem && elem < (type *)((char *)(buf)->data + (buf)->size); elem++)
#endif
