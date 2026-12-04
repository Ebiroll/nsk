# Writing device drivers for NSK, the Neutrino way

## The model

In QNX Neutrino a driver is not part of the kernel. It is an ordinary process that:

1. **maps its device** into its own address space (`mmap_device_memory`);
2. **gets its interrupt as an event** (`InterruptAttachEvent`): the kernel masks the interrupt and sends the driver a pulse; the driver services the device in thread context, at a priority, and calls `InterruptUnmask`;
3. **serves clients by message**: it creates a channel, gives it a name such as `/dev/ser1`, and answers the `_IO_READ` and `_IO_WRITE` messages that the C library's `read` and `write` send;
4. runs **one loop** that waits in `MsgReceive` for both kinds of work: pulses from the interrupt, messages from clients.

NSK drivers work exactly like this. The working example is **`user/devc-ser.c`**, the PL011 serial driver: about 130 lines, at EL0, serving the shell's keyboard input and every program's `printf`.

| Step | QNX | NSK |
|---|---|---|
| Device registers | `mmap_device_memory()` | same call (`<sys/mman.h>`); needs I/O privilege |
| Interrupt as a pulse | `InterruptAttachEvent`, `InterruptUnmask`, `InterruptDetach` | same calls; needs I/O privilege |
| DMA memory | `mmap()` with `MAP_PHYS`, `mem_offset()` | `nsk_dma_alloc(len, &phys)`: contiguous, uncached |
| A name for clients | `resmgr_attach("/dev/...")` | `nsk_path_attach("/dev/...", chid)`; longest prefix wins |
| Clients | `open`, `read`, `write`, `close` | same (`<fcntl.h>`, `<unistd.h>`) |
| I/O messages | `<sys/iomsg.h>` | `include/iomsg.h`: `_IO_CONNECT`, `_IO_READ`, `_IO_WRITE`, `_IO_CLOSE` |
| Who is calling | `struct _msg_info` from `MsgReceive` | same; key per-open state on `info.coid` |
| Privilege | root and `ThreadCtl(_NTO_TCTL_IO)` | started with `nsk_run_io()` |
| Where its device is | command line, e.g. `devc-serpl011 0x107d001000,153` | the two start arguments |

## Adding a driver, step by step

Example: a device `foo` with registers at physical `FOO_BASE` and interrupt `FOO_IRQ`.

**1. Describe the hardware per board**, in `boards/virt.h`, `rpi4.h`, `rpi5.h`:

```c
#define FOO_BASE   0x107d508000UL   /* physical */
#define FOO_IRQ    150              /* GIC interrupt id (SPI n is id n + 32) */
```

The numbers are in the board's device tree; your QNX BSP's `init_intrinfo.c` and build file use the same ones.

**2. Write the driver**, as `user/devc-foo.c`, and add `devc-foo` to `USER_PROGS` in the Makefile:

```c
#include <errno.h>
#include <sys/mman.h>
#include <nsk.h>
#include "neutrino.h"
#include "iomsg.h"

#define FOO_STATUS  (0x00 / 4)
#define FOO_DATA    (0x04 / 4)
#define FOO_IRQ_ACK (0x08 / 4)
#define PULSE_IRQ   1

int main(void)
{
    uint64_t base = (uint64_t)__nsk_arg[0];     /* handed over by whoever starts us */
    int irq = (int)__nsk_arg[1];

    volatile uint32_t *reg = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE, 0, base);
    if (reg == MAP_FAILED)
        return 1;

    int chid = ChannelCreate(0);
    int coid = ConnectAttach(0, 0, chid, 0, 0);
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, 21, PULSE_IRQ, 0);  /* interrupt -> pulse, priority 21 */
    int id = InterruptAttachEvent(irq, &ev, 0);
    nsk_path_attach("/dev/foo", chid);
    /* ... enable the interrupt inside the device itself here ... */

    static union {
        uint16_t         type;
        struct _pulse    pulse;
        struct _io_write wr;
        char             raw[sizeof(struct _io_write) + IO_WRITE_MAX];
    } msg;

    for (;;) {
        int rcvid = MsgReceive(chid, &msg, sizeof(msg), 0);

        if (rcvid == 0) {                               /* a pulse */
            if (msg.pulse.code == PULSE_IRQ) {
                while (reg[FOO_STATUS] & 1) {
                    uint32_t data = reg[FOO_DATA];
                    (void)data;                         /* ... use it ... */
                }
                reg[FOO_IRQ_ACK] = 1;                   /* quiet the device first, */
                InterruptUnmask(irq, id);               /* then let the kernel unmask */
            }
        } else if (msg.type == _IO_WRITE && msg.wr.nbytes <= IO_WRITE_MAX) {
            const char *data = msg.raw + sizeof(msg.wr);
            for (uint32_t i = 0; i < msg.wr.nbytes; i++)
                reg[FOO_DATA] = (uint8_t)data[i];
            MsgReply(rcvid, msg.wr.nbytes, 0, 0);       /* status = bytes written */
        } else if (msg.type == _IO_CONNECT || msg.type == _IO_CLOSE) {
            MsgReply(rcvid, 0, 0, 0);                   /* open() and close() */
        } else {
            MsgError(rcvid, ENOSYS);
        }
    }
}
```

**3. Start it** with I/O privilege, from `init_main()` in `apps/init.c`:

```c
nsk_run_io("/proc/boot/devc-foo", (long)FOO_BASE, FOO_IRQ);
```

**4. Use it** from any program:

```c
int fd = open("/dev/foo", O_RDWR);
write(fd, "abc", 3);
```

A kernel thread does the same with `nsk_path_open()` and `MsgSend()`; see `console_main()` in `apps/console.c`, which reads keys from `/dev/ser1`.

## Rules that keep it a Neutrino driver

- **No work in interrupt context.** There is no ISR to write: the kernel masks, pulses and returns. All device handling is in the thread.
- **Always quiet the device before `InterruptUnmask`**, or the interrupt fires again at once.
- **Block only in `MsgReceive`.** If a request cannot finish now (a read with no data), keep the `rcvid`, go back to `MsgReceive`, and `MsgReply` later from the pulse branch. The client stays REPLY-blocked meanwhile; that is the whole flow-control mechanism. `devc-ser.c` does this for `read`.
- **Priorities come with the work.** The driver runs at its client's priority while serving a message and at the pulse's priority while serving an interrupt. Choose the pulse priority as you would choose an interrupt priority.
- **A driver may die.** When its process ends, for any reason, the kernel detaches its interrupts, removes its names, closes connections to its channels and fails every client blocked on them with `ESRCH`. Its device mappings go with its address space. The `driver process cleanup` self test checks all of this with `user/devtest.c`.

## What the kernel checks

- `mmap_device_memory` and `InterruptAttachEvent` need I/O privilege, which only a kernel thread or another privileged process can pass on at start (`nsk_run_io`).
- Device mappings cannot cover the RAM the kernel manages.
- An interrupt can have one owner; only the owner can unmask or detach it.
- The kernel never reads or writes a process's device mappings on its behalf, so a device register cannot be used as a message buffer.

## Larger examples

- `apps/ifs_server.c`: a file server with per-open state (`_IO_CONNECT`, reads with an offset, directory reads, `_IO_CLOSE`), registered as `/`.
- `user/net/`: the network process. A driver with DMA rings (`genet.c`) and a socket service (`sock.c`) whose blocking calls are held back, by not replying, until lwIP calls back.
- `user/telnetd.c`: a terminal device per TCP connection, with the shared line discipline (`user/lib/tty.c`) and clean-up when its last client goes (`_IO_CLOSE` or `_PULSE_CODE_DISCONNECT`).

## Still missing

- `_IO_DEVCTL`, `stat`, and multi-part messages (`MsgSendv`, `MsgReadv`) so data need not be copied into one buffer.
- A server is not told when a client dies without closing; its per-open state for that connection stays until the connection id is reused.
- **Per-process connection ids.** They are global for now, so a descriptor number means the same in every process.
- **Finer privilege** (QNX's procmgr abilities), `InterruptAttach` with a real handler, `mmap_device_io`, and interrupt-driven transmit in `devc-ser` (it polls).

## Porting a driver from a QNX BSP

The drivers in a QNX BSP (for example `devc-serpl011`, `devb-sdmmc`) are built on QNX's driver frameworks (`io-char`, `io-blk`, `libresmgr`) and are under QNX's licence, so they cannot be dropped into NSK. What carries over is the hardware knowledge in them: register sequences, clock setup, interrupt numbers. The shape above is where that knowledge goes.
