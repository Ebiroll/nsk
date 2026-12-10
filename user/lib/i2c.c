/* rpi_i2c.h: SMBus style calls on top of devctl() to an I2C driver. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <hw/i2c.h>
#include <rpi_i2c.h>

#define NBUS 8
static int bus_fd[NBUS];                /* descriptor + 1 */

static int bus(unsigned n)
{
    char path[24];
    if (n >= NBUS)
        return -1;
    if (!bus_fd[n]) {
        snprintf(path, sizeof(path), "/dev/i2c%u", n);
        int fd = open(path, O_RDWR);
        if (fd < 0)
            return -1;
        bus_fd[n] = fd + 1;
    }
    return bus_fd[n] - 1;
}

/* the register number out, then, after a repeated start, the bytes in */
int smbus_read_block_data(unsigned bus_number, uint8_t addr, uint8_t reg, uint8_t *buf, uint8_t size)
{
    struct { i2c_sendrecv_t h; uint8_t data[256]; } m;
    int fd = bus(bus_number), e;
    if (fd < 0)
        return I2C_ERROR_NOT_CONNECTED;
    m.h = (i2c_sendrecv_t){ { addr, I2C_ADDRFMT_7BIT }, 1, size, 1 };
    m.data[0] = reg;
    if ((e = devctl(fd, DCMD_I2C_SENDRECV, &m, sizeof(m.h) + (size ? size : 1), 0)) != EOK) {
        errno = e;
        return I2C_ERROR_OPERATION_FAILED;
    }
    memcpy(buf, m.data, size);
    return I2C_SUCCESS;
}

int smbus_write_block_data(unsigned bus_number, uint8_t addr, uint8_t reg, const uint8_t *buf, uint8_t size)
{
    struct { i2c_send_t h; uint8_t data[257]; } m;
    int fd = bus(bus_number), e;
    if (fd < 0)
        return I2C_ERROR_NOT_CONNECTED;
    m.h = (i2c_send_t){ { addr, I2C_ADDRFMT_7BIT }, 1u + size, 1 };
    m.data[0] = reg;
    memcpy(m.data + 1, buf, size);
    if ((e = devctl(fd, DCMD_I2C_SEND, &m, sizeof(m.h) + 1 + size, 0)) != EOK) {
        errno = e;
        return I2C_ERROR_OPERATION_FAILED;
    }
    return I2C_SUCCESS;
}

int smbus_read_byte_data(unsigned bus_number, uint8_t addr, uint8_t reg, uint8_t *value)
{
    return smbus_read_block_data(bus_number, addr, reg, value, 1);
}

int smbus_write_byte_data(unsigned bus_number, uint8_t addr, uint8_t reg, const uint8_t value)
{
    return smbus_write_block_data(bus_number, addr, reg, &value, 1);
}

int smbus_cleanup(unsigned bus_number)
{
    if (bus_number >= NBUS || !bus_fd[bus_number])
        return I2C_ERROR_CLEANING_UP;
    close(bus_fd[bus_number] - 1);
    bus_fd[bus_number] = 0;
    return I2C_SUCCESS;
}
