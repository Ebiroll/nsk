/* nsktrace.h -- the kernel's event trace: what QNX's instrumented kernel
 * and System Profiler do, small.
 *
 * With tracing compiled in (make TRACE=1, the default) the kernel has a
 * ring of binary records for each CPU. While tracing runs, the scheduler,
 * message passing, the interrupt entry and the kernel lock add a record
 * for each event; the newest overwrite the oldest. A trigger can stop the
 * tracing some events after a chosen event, which leaves a snapshot of
 * what led to it. The `trace` program controls it, shows it live, and
 * hands the records to tools/nsktrace.py on a PC, which writes them as
 * Chrome Trace Event JSON for Perfetto (ui.perfetto.dev).
 *
 * Shared by the kernel and by programs.
 */
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum trace_event {
    TRACE_THREAD_READY,         /* thread made ready.     a: thread that woke it, b: 0 queued, 1 handed the CPU, 2 preempted */
    TRACE_THREAD_RUNNING,       /* thread gets the CPU.   a: thread before it on this CPU, b: that one's pid,
                                   c: NSK_TRACE_UNSEEN if nothing more is recorded of this thread */
    TRACE_THREAD_BLOCKED,       /* thread stops running.  a: its new state (STATE_*), or NSK_TRACE_UNSEEN */
    TRACE_MSG_SEND,             /* MsgSend by thread.     a: channel, b: bytes, c: the server's pid */
    TRACE_MSG_RECEIVE,          /* a message reaches the server thread. a: client thread, b: client pid, c: channel */
    TRACE_MSG_REPLY,            /* MsgReply by thread.    a: client thread, b: client pid */
    TRACE_IRQ_ENTER,            /* a: interrupt number; thread: the one interrupted (c: NSK_TRACE_UNSEEN as above) */
    TRACE_IRQ_EXIT,             /* a: interrupt number */
    TRACE_MUTEX_LOCK,           /* thread waits for a mutex. a: its address (low half), b: owner thread, c: owner priority */
    TRACE_PRIORITY_CHANGE,      /* thread's priority.     a: old, b: new */
    TRACE_KERNEL_LOCK,          /* this CPU got the kernel lock. a: timer counts it waited, b: why (below) */
    TRACE_KERNEL_UNLOCK,        /* and gives it back; thread: who runs on from here (c: NSK_TRACE_UNSEEN as above) */
    TRACE_MSG_PULSE,            /* a pulse is queued.     a: channel, b: code, c: value; thread: the sender, or the one interrupted */
    TRACE_USER,                 /* trace_logi() by thread. a: the event code, b, c: its two values */
    TRACE_USER_STRING,          /* trace_logs()/trace_logf() by thread: up to 8 bytes of the text in b and c
                                   (NUL-padded). a: the code | part << 16 | NSK_TRACE_STRING_LAST on the last part */
    TRACE_NEVENTS
};
/* TRACE_KERNEL_LOCK b: 0 an interrupt, 1 + n kernel call n, 0xffff a fault or trap */

struct trace_record {           /* 32 bytes, little endian */
    uint64_t    time;           /* the timer's counter (CNTPCT_EL0) */
    uint16_t    event;
    uint8_t     cpu;
    uint8_t     prio;           /* the thread's, at that time */
    uint32_t    pid;            /* 0: a kernel thread */
    uint32_t    tid;
    uint32_t    a, b, c;
};

#define NSK_TRACE_OFF       0
#define NSK_TRACE_RUNNING   1
#define NSK_TRACE_TRIGGERED 2   /* the trigger event came; counting down */
#define NSK_TRACE_FROZEN    3   /* stopped by the trigger: a snapshot */

struct nsk_trace_status {
    uint32_t    version;        /* 1 */
    uint32_t    cpus;           /* rings */
    uint32_t    entries;        /* records in each */
    uint32_t    state;
    uint64_t    mask;           /* a bit for each event recorded */
    uint64_t    freq;           /* timer counts a second */
    uint64_t    now;            /* the counter now */
    uint64_t    logged[8];      /* records written to each ring since the start */
    uint32_t    trigger_event;  /* 1 + event; 0: none */
    uint32_t    trigger_value;
    uint32_t    trigger_after;
    uint32_t    trigger_cpu;
    uint64_t    trigger_time;   /* when it came; 0: not yet */
    uint32_t    follow_flags;   /* NSK_FOLLOW_*; 0: everything is recorded */
    uint32_t    follow_root;    /* the process followed; 0: not started yet */
    uint64_t    follow_end;     /* when it ended; 0: not yet */
    uint32_t    follow_pids[16];/* the processes recorded now, 0 ends the list */
};

/* nsk_trace(op, a, b, c) */
#define NSK_TRACE_STATUS    0   /* a: struct nsk_trace_status * */
#define NSK_TRACE_START     1   /* a: event mask (0: all). Empties the rings, forgets the trigger.
                                   b: NSK_FOLLOW_ON | ...: record one process only, c: its pid, or 0: the
                                   next process the caller starts. Tracing stops when that process ends */
#define NSK_FOLLOW_ON       1
#define NSK_FOLLOW_SERVERS  2   /* and a server's thread while it has a message of the process */
#define NSK_FOLLOW_HEAD     4   /* stop when a ring is full: keep the beginning, not the end */
#define NSK_TRACE_STOP      2
#define NSK_TRACE_READ      3   /* a: cpu, b: struct trace_record *, c: how many: the newest, oldest first; returns the count */
#define NSK_TRACE_TRIGGER   4   /* a: event, b: value its `a` must have (0xffffffff: any), c: records to add after it.
                                   a | NSK_TRACE_AT_LEAST: `a` at least the value. Tracing must be running */
#define NSK_TRACE_USER_EVENT 5  /* a: event code, b, c: values, into a TRACE_USER record */
#define NSK_TRACE_GET_NAMES 6   /* a: struct nsk_trace_name[NSK_TRACE_NAMES]: the threads that ran since the start */
#define NSK_TRACE_USER_STRING 7 /* a: event code, b: text, c: its length (at most NSK_TRACE_STRING_MAX bytes are kept),
                                   into TRACE_USER_STRING records, one for each 8 bytes, on one CPU one after another */
#define NSK_TRACE_AT_LEAST  0x100
#define NSK_TRACE_STRING_MAX  96
#define NSK_TRACE_STRING_LAST 0x80000000u
#define NSK_TRACE_USER_CODE(a) ((a) & 0xffffu)
#define NSK_TRACE_USER_PART(a) (((a) >> 16) & 0x7fffu)

#define NSK_TRACE_UNSEEN    255 /* while following a process: this thread is not recorded (any more) */
#define NSK_TRACE_NAMES     256
struct nsk_trace_name { uint32_t tid, pid; char name[16]; };   /* tid 0: an empty place */

#ifndef NSK_KERNEL
#include "neutrino.h"
static inline long nsk_trace(int op, long a, long b, long c)
{ return __kercall(__KER_NSK_TRACE, op, a, b, c, 0); }
/* A mark of your own: event code (0-1023) and two values. <sys/trace.h> has QNX's names for this. */
static inline void nsk_trace_user(unsigned code, unsigned a, unsigned b)
{ nsk_trace(NSK_TRACE_USER_EVENT, (long)code, (long)a, (long)b); }
#endif
#ifdef __cplusplus
}
#endif
