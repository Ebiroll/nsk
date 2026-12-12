#pragma once
#ifdef __cplusplus
extern "C" {
#endif

#define O_RDONLY    0
#define O_WRONLY    1
#define O_RDWR      2
#define O_APPEND    0x008       /* QNX's values */
#define O_CREAT     0x100
#define O_TRUNC     0x200
#define O_EXCL      0x400
#define O_NOCTTY    0x800       /* accepted: there are no controlling terminals */

/* Turns a registered name (see nsk_path_attach) into a descriptor. As in
 * QNX, a descriptor is a connection id. */
int open(const char *path, int flags, ...);
#ifdef __cplusplus
}
#endif
