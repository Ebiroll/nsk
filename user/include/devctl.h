/* devctl(), as QNX's <devctl.h>: device-specific commands on a descriptor. */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <stddef.h>
#include <stdint.h>

#define _POSIX_DEVDIR_NONE  0u
#define _POSIX_DEVDIR_TO    0x80000000u     /* data goes to the device */
#define _POSIX_DEVDIR_FROM  0x40000000u     /* data comes back */
#define _POSIX_DEVDIR_TOFROM (_POSIX_DEVDIR_TO | _POSIX_DEVDIR_FROM)

#define __DIOF(class, cmd, data)    ((int)((sizeof(data) << 16) + ((class) << 8) + (cmd) + _POSIX_DEVDIR_FROM))
#define __DIOT(class, cmd, data)    ((int)((sizeof(data) << 16) + ((class) << 8) + (cmd) + _POSIX_DEVDIR_TO))
#define __DIOTF(class, cmd, data)   ((int)((sizeof(data) << 16) + ((class) << 8) + (cmd) + _POSIX_DEVDIR_TOFROM))
#define __DION(class, cmd)          ((int)(((class) << 8) + (cmd) + _POSIX_DEVDIR_NONE))

#define _DCMD_MISC      0x05
#define _DCMD_I2C       0x0f
#define _DCMD_SPI       0x13                /* NSK's own class number */

/* Returns EOK or an errno value (it does not set errno), as in QNX.
 * n_bytes is the size of the buffer, for the data in either direction. */
int devctl(int fd, int dcmd, void *dev_data_ptr, size_t n_bytes, int *dev_info_ptr);
#ifdef __cplusplus
}
#endif
