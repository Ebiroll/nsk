/* I2C, after QNX's <hw/i2c.h>: what a client says to an I2C driver with
 * devctl() on /dev/i2c<n>, and what a hardware driver gives the i2c-master
 * library (user/i2c/master.c), which has main() and the resource manager.
 *
 * A hardware driver is one function, i2c_master_getfuncs(), that fills in
 * the table; see user/i2c/rp1.c. Clients that want less to type use the
 * smbus_ calls of rpi_i2c.h. */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <stdint.h>
#include <stddef.h>
#include <devctl.h>

typedef enum { I2C_ADDRFMT_10BIT = 0x0001, I2C_ADDRFMT_7BIT = 0x0002 } i2c_addrfmt_t;

typedef uint32_t i2c_status_t;
#define I2C_STATUS_DONE     0x00000001u
#define I2C_STATUS_ERROR    0x00000002u
#define I2C_STATUS_NACK     0x00000004u     /* no device answered, or it refused a byte */
#define I2C_STATUS_ARBL     0x00000008u     /* arbitration lost */
#define I2C_STATUS_BUSY     0x00000010u
#define I2C_STATUS_ABORT    0x00000020u

#define I2C_SPEED_STANDARD  0x0001          /* 100 kHz */
#define I2C_SPEED_FAST      0x0002          /* 400 kHz */
#define I2C_SPEED_HIGH      0x0004

typedef struct { uint32_t addr; uint32_t fmt; } i2c_addr_t;
typedef struct { i2c_addr_t slave; uint32_t len; uint32_t stop; } i2c_send_t;       /* the bytes follow */
typedef struct { i2c_addr_t slave; uint32_t len; uint32_t stop; } i2c_recv_t;       /* the bytes follow, in the reply */
typedef struct { i2c_addr_t slave; uint32_t send_len; uint32_t recv_len; uint32_t stop; } i2c_sendrecv_t;
typedef struct { uint32_t len; uint32_t stop; } i2c_masterhdr_t;                    /* to the address set before */
typedef struct { uint32_t speed_mode, addr_mode, verbosity, reserved; } i2c_driver_info_t;
typedef struct { unsigned char major, minor, revision; } i2c_libversion_t;

#define DCMD_I2C_SET_SLAVE_ADDR __DIOT (_DCMD_I2C, 1, i2c_addr_t)
#define DCMD_I2C_SET_BUS_SPEED  __DIOT (_DCMD_I2C, 2, uint32_t)
#define DCMD_I2C_MASTER_SEND    __DIOT (_DCMD_I2C, 3, i2c_masterhdr_t)
#define DCMD_I2C_MASTER_RECV    __DIOTF(_DCMD_I2C, 4, i2c_masterhdr_t)
#define DCMD_I2C_SEND           __DIOT (_DCMD_I2C, 5, i2c_send_t)
#define DCMD_I2C_RECV           __DIOTF(_DCMD_I2C, 6, i2c_recv_t)
#define DCMD_I2C_SENDRECV       __DIOTF(_DCMD_I2C, 7, i2c_sendrecv_t)
#define DCMD_I2C_LOCK           __DION (_DCMD_I2C, 8)       /* not implemented */
#define DCMD_I2C_UNLOCK         __DION (_DCMD_I2C, 9)
#define DCMD_I2C_DRIVER_INFO    __DIOF (_DCMD_I2C, 10, i2c_driver_info_t)
#define DCMD_I2C_BUS_RESET      __DION (_DCMD_I2C, 12)

/* ---- the driver's side ---- */
#define I2CLIB_VERSION_MAJOR    1
#define I2CLIB_VERSION_MINOR    0
#define I2CLIB_REVISION         0

typedef struct {
    size_t size;                /* of this structure */
    int (*version_info)(i2c_libversion_t *version);
    void *(*init)(int argc, char *argv[]);      /* returns the handle for all others, or 0 */
    void (*fini)(void *hdl);
    i2c_status_t (*send)(void *hdl, void *buf, unsigned int len, unsigned int stop);
    i2c_status_t (*recv)(void *hdl, void *buf, unsigned int len, unsigned int stop);
    int (*abort)(void *hdl, int rcvid);         /* not used by the library */
    int (*set_slave_addr)(void *hdl, unsigned int addr, i2c_addrfmt_t fmt);
    int (*set_bus_speed)(void *hdl, unsigned int speed, unsigned int *ospeed);
    int (*driver_info)(void *hdl, i2c_driver_info_t *info);
    int (*ctl)(void *hdl, int cmd, void *msg, int msglen, int *nbytes, int *info);  /* not used */
    int (*bus_reset)(void *hdl);
} i2c_master_funcs_t;

/* The hardware driver's one entry: set its functions in the table. */
int i2c_master_getfuncs(i2c_master_funcs_t *funcs, int tabsize);

#define I2C_ADD_FUNC(tabletype, table, entry, func, limit) \
    if (((size_t)&(((tabletype *)0)->entry)) + sizeof(void (*)()) <= (size_t)(limit)) \
        (table)->entry = (func);
#ifdef __cplusplus
}
#endif
