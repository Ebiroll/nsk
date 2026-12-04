/* lwIP's view of the NSK C library and compiler. */
#pragma once
#include <stdio.h>
#include <stdlib.h>

#define LWIP_NO_INTTYPES_H  1
#define LWIP_NO_CTYPE_H     1
#define LWIP_NO_UNISTD_H    1
#define SSIZE_MAX           0x7fffffffffffffffL
typedef long ssize_t;

/* printf formats for lwIP's integer types */
#define X8_F    "02x"
#define U16_F   "u"
#define S16_F   "d"
#define X16_F   "x"
#define U32_F   "u"
#define S32_F   "d"
#define X32_F   "x"
#define SZT_F   "zu"

#define BYTE_ORDER          LITTLE_ENDIAN
#define LWIP_PLATFORM_DIAG(x)   do { printf x; } while (0)
#define LWIP_PLATFORM_ASSERT(x) do { printf("lwIP assertion failed: %s (%s:%d)\n", \
                                            x, __FILE__, __LINE__); exit(1); } while (0)

unsigned nsk_rand(void);
#define LWIP_RAND()         nsk_rand()
