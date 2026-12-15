# I2C and SPI on the Raspberry Pi 5

Both are built the way QNX builds them, so that a driver or a client written for QNX needs little change.

| | QNX | here |
|---|---|---|
| I2C driver | `i2c-bcm2711` = hardware functions + the `i2c-master` library, which has `main()` and the resource manager | `i2c-rp1` = `user/i2c/rp1.c` + `user/i2c/master.c` |
| what the hardware part provides | `i2c_master_getfuncs()` filling an `i2c_master_funcs_t`: `init`, `fini`, `send`, `recv`, `set_slave_addr`, `set_bus_speed`, `version_info`, `driver_info`, `bus_reset` | the same, same signatures (`user/include/hw/i2c.h`) |
| I2C clients | `devctl()` with `DCMD_I2C_SENDRECV`, `_SEND`, `_RECV`, `_SET_SLAVE_ADDR`, `_SET_BUS_SPEED`, `_MASTER_SEND`, `_MASTER_RECV`, `_DRIVER_INFO`, `_BUS_RESET` on `/dev/i2c<n>` | the same structures and commands; `read()` and `write()` too |
| SMBus helper | `smbus_read_byte_data()` ... of the Raspberry Pi samples | `user/include/rpi_i2c.h`, `user/lib/i2c.c` |
| SPI driver (SDP 8.0's SPI framework) | one program `spi-XXX`: the driver with the `io-spi` resource manager compiled in | `spi-rp1` = `user/spi/rp1.c` + `user/spi/io-spi.c` |
| what the SPI driver provides | `spi_init(bus)`, which fills in `bus->funcs` (`spi_fini`, `drvinfo`, `devinfo`, `setcfg`, `xfer(hdl, spi_dev, buf, tnbytes, rnbytes)`, `dma_...`), configures the devices, calls `spi_create_devs(bus->devlist)` and sets `bus->drvhdl`; devices are `spi_dev_t`; `spi_slogf()` for its messages | the same, same signatures (`user/include/hw/io-spi.h`); the DMA entries are never called |
| SPI configuration | `spi.conf`, by default `/etc/system/config/spi/spi.conf`, or `-c config_file`: `[globals]`, `[bus]` and `[dev]` sections; a path per device, `/dev/io-spi/spi0/dev0` | the same file, parameters and rules (`ifs/etc/system/config/spi/spi.conf`); in place of `-c`, a file `/sd/spi.conf` is used instead if there is one |
| SPI clients | `open()`, `close()`, `read()`, `write()`, and `devctl()` with `DCMD_SPI_SET_CONFIG`, `DCMD_SPI_GET_DRVINFO`, `DCMD_SPI_GET_DEVINFO`, `DCMD_SPI_DATA_XCHNG` | the same |

`devctl()` itself is new (`user/include/devctl.h`): one `_IO_DEVCTL` message, the data after the header, and it returns `EOK` or an errno value as in QNX.

What differs from QNX:

- A program has two numbers for arguments, not a command line: `runio i2c-rp1 <controller base> <unit>`. The I2C driver's `init(argc, argv)` gets them as `argv[1]` and `argv[2]`. For `spi-rp1 [base [busno]]` a base given replaces `base=` of that bus in `spi.conf`: init passes it, since RP1 is at another address under QEMU.
- The SPI header was written from QNX's documentation and from the way an SDP 8.0 driver uses the framework (the DesignWare SPI driver in the Pi 5 BSP, `src/hardware/spi/dwc`), not from QNX's header file. Names, call signatures, the `spi.conf` format and the structure fields that driver uses (`bus->pbase`, `irq`, `input_clk`, `bs`, `devlist`, `funcs`, `drvhdl`, `spi_ctrl`; `devinfo.devno`, `name`, `cfg`, `current_clkrate`; `drvinfo.version`, `name`, `verbosity`) follow them. The numbers behind the `DCMD_` names and the layout of `spi_xchng_t` (a length, then the bytes, which are replaced by those that came back) are this system's own. Source compatible, not binary compatible.
- `spi.conf` is checked by QNX's rules: a `[bus]` needs `busno name base irq input_clock`, a `[dev]` needs `parent_busno devno name clock_rate` and comes after its bus; numbers and names must not repeat; a bus needs a device. A section that breaks one is left out with a message, the rest is used. `base` may be above 4 GB (RP1 is). `irq` and the `dma_` parameters are read and not used. `spi-rp1` does 8 bit words, MSB first only: a `[dev]` asking for something else is left out.
- `DCMD_I2C_LOCK`/`UNLOCK` and SPI's DMA transfers are not there. There is one thread per bus, so one call is never interleaved with another anyway.
- A device that does not acknowledge gives `ENXIO` (QNX's drivers differ among themselves here).

## The drivers

On the Pi 4, `start spi` starts `spi-bcm2835` (`user/spi/bcm2835.c`): the same framework and pins on the BCM2711's SPI0, polled, with the clock from an assumed 500 MHz core clock and no loopback inside the controller (`spi loopback` needs a wire from pin 19 to pin 21). init starts both on the Pi 5; `use i2c-rp1` and `use spi-rp1` say the same in short.

| name | controller | header pins |
|---|---|---|
| `/dev/i2c1` | RP1 I2C1 at RP1 + 0x74000 (DesignWare I2C) | SDA 3 (GPIO2), SCL 5 (GPIO3), 100 kHz, `i2c speed` up to 400 kHz |
| `/dev/io-spi/spi0/dev0`, `dev1` | RP1 SPI0 at RP1 + 0x50000 (DesignWare SSI 4.02) | MOSI 19, MISO 21, SCLK 23, CE0 24 (dev0), CE1 26 (dev1) |

Both controllers are clocked with RP1's 200 MHz system clock and both are polled: a transfer keeps the driver's thread busy for as long as it takes. SPI words are 8 bits, most significant bit first, 3052 Hz to 50 MHz, modes 0 to 3; a device starts as `spi.conf` says (1 MHz, mode 0 in the file of the image). The chip selects are driven as plain outputs (as Linux does on the Pi), active for exactly one call. `SPI_MODE_NSK_LOOPBACK` in `spi_cfg_t.mode` is an addition: the controller's output joined to its input inside, for a test without wires.

## From the shell

    nsk# i2c scan                       which addresses answer (a one byte read each)
    nsk# i2c read 0x51 0                register 0 of the device at 0x51
    nsk# i2c read 0x51 80 7             seven bytes from register 80 on, if the device counts on
    nsk# i2c write 0x54 0x16 0          a register number and bytes
    nsk# i2c speed 400000
    nsk# spi info                       the devices of spi.conf and their settings
    nsk# spi loopback [Hz]              1000 bytes through the controller, compared and timed
    nsk# spi 0 0x9f 0 0 0               bytes to dev0, prints what came back
    nsk# spi speed 1 8000000 3          dev1: 8 MHz (the divider gives 7692307), mode 3
    nsk# run wittypi                    state of a Witty Pi 5 HAT
    nsk# runio wittypi 2                set the system time from the HAT's clock (QNX: wittypi -g)
    nsk# run wittypi 3                  set the HAT's clock from the system time (QNX: wittypi -s)

At boot init runs `wittypi 4` (QNX: `wittypi -g -q`): with a Witty Pi
attached the board knows the time of day from its battery-backed clock;
without one nothing happens. See `date` in the shell.

## From a program

The QNX sample for the SN3218A LED driver works as written:

    #include <rpi_i2c.h>
    rc = smbus_write_byte_data(1, 0x54, 0x13 + i, 0x3F);      /* bus 1, address, register, value */
    if (rc != I2C_SUCCESS) ...

and so does the plain form (`user/wittypi.c`, whose I2C and clock functions are copied unchanged from the tool in the QNX BSP for the Pi 5; what is missing against it is `getopt` and the watch mode `-w`):

    struct { i2c_sendrecv_t hdr; uint8_t data[4]; } msg = { { { 0x51, I2C_ADDRFMT_7BIT }, 1, 1, 1 }, { reg } };
    err = devctl(fd, DCMD_I2C_SENDRECV, &msg, sizeof(msg), NULL);       /* the byte read is msg.data[0] */

SPI:

    #include <hw/io-spi.h>
    int fd = open("/dev/io-spi/spi0/dev0", O_RDWR);
    spi_cfg_t cfg = { 8 | SPI_MODE_BODER_MSB | SPI_MODE_CPHA_1, 2000000 };
    devctl(fd, DCMD_SPI_SET_CONFIG, &cfg, sizeof(cfg), NULL);
    write(fd, out, n);                                         /* n bytes out */
    read(fd, in, n);                                           /* zeros out, n bytes in */
    struct { spi_xchng_t x; uint8_t data[4]; } m = { { 4, 0 }, { 0x9f } };
    devctl(fd, DCMD_SPI_DATA_XCHNG, &m, sizeof(m), NULL);      /* both at once: m.data now holds what came back */

## Tested (Pi 5, 2026-12-09)

- I2C: `i2c scan` finds the Witty Pi 5 HAT at 0x51 and nothing else; `run wittypi` reads its firmware id (0x51, version 1.0), voltages, clock (the right date and weekday) and temperature, 100 registers without an error. Only reads were tried on the HAT; a write (`DCMD_I2C_SEND`) has not been tried against a device.
- SPI: a `/sd/spi.conf` with other names and settings and with mistakes in it (a device of a bus that is not there, one without a clock rate, one with 16 bit words) gave the one valid device and a message for each of the others. `spi info` lists dev0 and dev1 from the image's `spi.conf`, `spi speed` changes one of them, and `spi loopback` at 100 kHz, 1 MHz and 10 MHz: all 1000 bytes right, in 80.05 ms, 8.05 ms and 1.19 ms, which is what a 200 MHz clock and the divider give. That is the controller's internal loopback: the pins, the chip selects and a real SPI device have not been tried.
- Under QEMU the Pi 5 model has neither controller; the drivers notice and end without a word.
