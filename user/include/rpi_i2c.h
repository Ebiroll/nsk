/* The generic I2C client calls of QNX's Raspberry Pi samples (rpi_i2c.h):
 * SMBus style register access to a device on bus /dev/i2c<bus_number>.
 * The bus is opened at the first call and kept until smbus_cleanup().
 * All return I2C_SUCCESS or a negative I2C_ERROR_ value. */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <stdint.h>

#define I2C_SUCCESS                 0
#define I2C_ERROR_NOT_CONNECTED     (-1)    /* no /dev/i2c<bus_number>: is the driver running? */
#define I2C_ERROR_ALLOC_FAILED      (-2)
#define I2C_ERROR_OPERATION_FAILED  (-3)    /* no answer from the device (errno says more: ENXIO = no acknowledge) */
#define I2C_ERROR_CLEANING_UP       (-4)

int smbus_read_byte_data(unsigned bus_number, uint8_t i2c_address, uint8_t register_val, uint8_t *value);
int smbus_write_byte_data(unsigned bus_number, uint8_t i2c_address, uint8_t register_val, const uint8_t value);
int smbus_read_block_data(unsigned bus_number, uint8_t i2c_address, uint8_t register_val,
                          uint8_t *block_buffer, uint8_t block_size);
int smbus_write_block_data(unsigned bus_number, uint8_t i2c_address, uint8_t register_val,
                           const uint8_t *block_buffer, uint8_t block_size);
int smbus_cleanup(unsigned bus_number);
#ifdef __cplusplus
}
#endif
