#pragma once
/*
 * The ESP32-S31's trace encoders and the CPU's hardware triggers
 * (src/rv32/trace.c), the trace commands of the debug server
 * (src/rv32/tracecmd.c), and sockets for kernel threads (src/rv32/sock.c).
 */
#include <stdint.h>

/* ---- trace.c: only it touches the registers ---- */

/* rv_trace_setup() options */
#define RV_TRACE_LOOP       1u  /* overwrite the oldest when the buffer is full */
#define RV_TRACE_SIDEBAND   2u  /* the CPU's triggers start and stop it: RV_TRIG_TRACE_ON, _OFF */
#define RV_TRACE_HALT       4u  /* report where a JTAG debugger halted the hart */

struct rv_trace_status {
    uint32_t start, end, current;   /* the buffer: first byte, last word, where the next byte goes */
    uint32_t fifo, intr, config, date;  /* registers as read. date 0: no encoder answers */
    uint8_t  work;                  /* 0 idle, 1 working, 2 waits for a halted hart, 3 lost data */
    uint8_t  fifo_empty, full, overflow, loop;
};

int  rv_trace_setup(unsigned cpu, void *buffer, unsigned size, unsigned options);   /* -ENODEV: no encoder */
void rv_trace_filter(unsigned cpu, uint32_t low, uint32_t high);    /* only instructions in [low, high). Equal: all */
void rv_trace_start(unsigned cpu);      /* a new capture, from the start of the buffer */
void rv_trace_resume(unsigned cpu);     /* go on after rv_trace_freeze() */
void rv_trace_freeze(unsigned cpu);     /* also from a trap: nothing new is taken in */
int  rv_trace_stop(unsigned cpu);       /* freeze and wait until all is in the buffer. -ETIMEDOUT */
void rv_trace_status(unsigned cpu, struct rv_trace_status *st);

/* The CPU's triggers, on instruction addresses. Both harts get the same. */
#define RV_TRIGGERS 4
enum { RV_TRIG_OFF, RV_TRIG_TRAP, RV_TRIG_TRACE_ON, RV_TRIG_TRACE_OFF };
#define RV_TRIG_CAN_TRAP    1   /* rv_trig_probe(): a trigger gives a breakpoint exception */
#define RV_TRIG_CAN_TRACE   2   /* and can start and stop the encoder by itself */
int  rv_trig_probe(void);
void rv_trig_set(unsigned slot, uint32_t address, int action);  /* with the kernel lock */
void rv_trig_load(void);                /* with the kernel lock: this hart's registers */
void rv_trig_kick(void);                /* from a thread: wait until both harts have them */
extern unsigned rv_trig_wanted, rv_trig_seen[];

/* ---- tracecmd.c ---- */

/* The gdb server, and with it the trace commands. esp32sim has neither
 * UART1 nor the network process. */
#ifndef ESP32SIM_RAW_PSRAM
#define NSK_DEBUG_SERVER 1
#endif

struct frame;
int  rv_debug_trap(struct frame *f);    /* kernel, breakpoint exception: 1 if a trace trigger took it */
void rv_debug_stopped(void);            /* kernel: a program stops for its debugger */

int  trace_command(char *text, int program_stopped);    /* "start loop", "on-enter main", ... */
void trace_stopped(void);               /* the program has stopped: before its code is touched */
void trace_resumed(void);               /* it is about to run again */
int  trace_reading(uint32_t address, uint32_t n);   /* 0: a buffer that is still being written */
/* Triggers that are breakpoint instructions, when the CPU's triggers cannot be used */
unsigned trace_soft(uint32_t *addresses, unsigned max);
int  trace_soft_hit(int pid, int tid, uint32_t pc);     /* 1: it was one, and has done its work */
/* Function names whose addresses gdb is asked for */
const char *trace_symbol_wanted(int again);
void trace_symbol(const char *name, uint32_t address, int found);

/* ---- gdb.c ---- */

void debug_say(const char *format, ...);    /* the answer to a command: console or gdb, whoever asked */

/* ---- sock.c: TCP for threads of the kernel image, by messages to io-net ---- */

int ksock_open(void);                       /* a connection that is no socket: for ksock_wait() */
int ksock_listen(unsigned port);            /* a socket, or -ENOSYS without the network process */
int ksock_accept(int listener);             /* a socket. When ksock_wait() has named the listener. */
int ksock_wait(int via, const int *sockets, int n, int ms);     /* bit i: sockets[i] has something. 0: time is up */
int ksock_recv(int socket, void *data, unsigned max);       /* 0: the other side closed */
int ksock_send(int socket, const void *data, unsigned n);
int ksock_nodelay(int socket);
uint32_t ksock_address(void);               /* this machine's, network byte order. 0: none yet */
