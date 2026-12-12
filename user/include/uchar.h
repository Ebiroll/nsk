/* <uchar.h>: only the type that describes a multibyte conversion's state.
 * There are no wide or multibyte characters in this C library; libc++
 * needs the type's name (std::mbstate_t, std::fpos). */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
typedef struct { unsigned __opaque1, __opaque2; } mbstate_t;
#ifdef __cplusplus
}
#endif
