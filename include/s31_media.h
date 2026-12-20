#pragma once
/* Shared by the S31 microphone, camera and panel drivers. */
#include "kernel.h"

#define REG(a) (*(volatile uint32_t *)(a))
#define GPIO(off) REG(0x20583000u + (off))
#define IO_MUX(pin) REG(0x20582000u + 4 * (pin))
#define CLKRST(off) REG(0x20587000u + (off))
#define PIN_PULLUP (1u << 8)
#define PIN_INPUT (1u << 9)
#define SIG_GPIO 256u       /* output driven by the GPIO registers */

static inline void pin_level(unsigned pin, int high)
{
    GPIO((pin < 32 ? 8 : 0x14) + (high ? 0 : 4)) = 1u << (pin % 32);
}

static inline void pin_output(unsigned pin, unsigned signal)
{
    IO_MUX(pin) = (1 << 12) | (2 << 10);
    GPIO(0xaf4 + pin * 4) = signal | (signal == SIG_GPIO ? 1 << 10 : 0);
    GPIO(pin < 32 ? 0x38 : 0x44) = 1u << (pin % 32);
}

/* Released (high) until driven low. */
static inline void pin_open_drain(unsigned pin, unsigned signal)
{
    GPIO(0xf4 + pin * 4) |= 1 << 2;
    pin_level(pin, 1);
    pin_output(pin, signal);
    IO_MUX(pin) |= PIN_INPUT | PIN_PULLUP;
}

static inline void pin_input(unsigned pin, unsigned signal, int invert)
{
    GPIO(pin < 32 ? 0x3c : 0x48) = 1u << (pin % 32);
    IO_MUX(pin) = (1 << 12) | PIN_INPUT;
    GPIO(0x2f4 + signal * 4) = pin | (invert ? 1 << 8 : 0) | (1 << 9);
}

/* Clear then set field bits. Other bits keep their value. */
static inline void reg_field(uintptr_t addr, uint32_t mask, uint32_t value)
{
    REG(addr) = (REG(addr) & ~mask) | value;
}

/* 100 kHz master. Register address and data must fit the 32-byte FIFO. */
int i2c_init(unsigned port, unsigned sda, unsigned scl);
int i2c_write(unsigned port, unsigned addr, const uint8_t *bytes, unsigned n);
int i2c_read(unsigned port, unsigned addr, const uint8_t *reg, unsigned nreg,
             uint8_t *out, unsigned n);

/* A driver thread's interrupt channel. Interrupts arrive as pulses. */
struct media_irq { int chid, irq; };
int media_irq_attach(struct media_irq *q, unsigned source);
/* 0 after an interrupt, -ETIMEDOUT. Clear the device, then call rearm. */
int media_irq_wait(struct media_irq *q, unsigned ms);
void media_irq_rearm(struct media_irq *q);

/* A read-only device with one client at a time, served by its own thread.
 * read() may block. It returns a byte count and points at the data. */
struct media_device {
    const char *path, *thread;
    int (*open)(void);
    int (*read)(unsigned n, const void **data);
    void (*close)(void);
};
int media_start(const struct media_device *dev);
void *media_alloc(size_t bytes);
void media_free(void *p);

/* Refuses the older board revision, whose pins differ. */
int board_power(void);

int panel_begin(void);
int panel_row(const uint8_t *rgb565be);    /* 480 pixels, 480 times */
