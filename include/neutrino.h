/*
 * neutrino.h -- the kernel-call API, modelled on QNX Neutrino's
 * <sys/neutrino.h>. Names and argument order follow QNX so code written
 * against this can later be built against real QNX headers and vice versa.
 * AArch64 uses svc #0 with the number in x8. RV32 uses ecall with the
 * number in a7 and up to five arguments in a0-a4.
 *
 * Struct layouts (_thread_attr, sched_param, _thread_local_storage) follow
 * the QNX ones as closely as written from memory allows; check them against
 * your SDP headers before relying on binary layout.
 */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <stddef.h>
#include <stdint.h>

/* Kernel call numbers (ours, not QNX's binary numbers) */
enum {
    __KER_THREAD_CREATE = 0,
    __KER_THREAD_DESTROY,
    __KER_SCHED_YIELD,
    __KER_SCHED_SET,
    __KER_NANOSLEEP,
    __KER_CLOCK_TIME,
    __KER_CHANNEL_CREATE,
    __KER_CONNECT_ATTACH,
    __KER_MSG_SEND,
    __KER_MSG_RECEIVE,
    __KER_MSG_REPLY,
    __KER_MSG_SEND_PULSE,
    __KER_INTERRUPT_ATTACH_EVENT,
    __KER_INTERRUPT_UNMASK,
    __KER_DEBUG_THREADS,
    __KER_THREAD_SELF,
    __KER_THREAD_NAME,
    __KER_NSK_RUN,
    __KER_THREAD_JOIN,
    __KER_SCHED_GET,
    __KER_SYNC_MUTEX_LOCK,
    __KER_SYNC_MUTEX_UNLOCK,
    __KER_SYNC_CONDVAR_WAIT,
    __KER_SYNC_CONDVAR_SIGNAL,
    __KER_SYNC_SEM_WAIT,
    __KER_SYNC_SEM_POST,
    __KER_CHANNEL_DESTROY,
    __KER_CONNECT_DETACH,
    __KER_INTERRUPT_DETACH,
    __KER_MMAP_DEVICE,
    __KER_PATH_ATTACH,
    __KER_PATH_OPEN,
    __KER_NSK_INFO,
    __KER_NSK_STDIO,
    __KER_MMAP_DMA,
    __KER_MMAP_ANON,
    __KER_MUNMAP,
    __KER_NSK_KILL,
    __KER_NSK_LOG,
    __KER_NSK_DEBUG,
    __KER_NSK_RUN_IMAGE,
    __KER_NSK_RUNMASK,
    __KER_NSK_CPU,
    __KER_NSK_POWER,
    __KER_CLOCK_REALTIME,
    __KER_TIMER_CREATE,
    __KER_TIMER_DESTROY,
    __KER_TIMER_SETTIME,
    __KER_TIMER_INFO,
    __KER_TIMER_ALARM,
    __KER_TIMER_TIMEOUT,
    __KER_NSK_CMDLINE,              /* new calls go at the end: programs on a card keep their numbers */
    __KER_NSK_DMA_FREE,         /* (va, len): give a whole nsk_dma_alloc() allocation back */
    __KER_NSK_TRACE,            /* (op, a, b, c): the event trace, see nsktrace.h */
    __KER_THREAD_DETACH,        /* (tid): nobody will join it, see ThreadDetach() */
    __KER_NCALLS
};

/* Scheduling policies, as in <sched.h> */
#define SCHED_FIFO      1
#define SCHED_RR        2

/* Errors are returned as -errno, like the __r variants of QNX calls */
#define EOK             0
#define EPERM           1
#define ENOENT          2
#define ESRCH           3
#define EINTR           4
#define EIO             5
#define ENXIO           6
#define ENOEXEC         8
#define EBADF           9
#define EAGAIN          11
#define EWOULDBLOCK     EAGAIN
#define ENOMEM          12
#define EFAULT          14
#define EBUSY           16
#define EEXIST          17
#define ENODEV          19
#define ENOTDIR         20
#define EISDIR          21
#define EINVAL          22
#define ENFILE          23
#define ENOSPC          28
#define ESPIPE          29
#define ERANGE          34
#define EROFS           30
#define EDEADLK         45
#define EPIPE           32
#define EPROTO          71
#define ENOSYS          89
/* network errors (QNX's numbers) */
#define EOPNOTSUPP      103
#define EINPROGRESS     236
#define ENOTSOCK        238
#define EMSGSIZE        240
#define EAFNOSUPPORT    247
#define EADDRINUSE      248
#define EADDRNOTAVAIL   249
#define ENETUNREACH     251
#define ECONNABORTED    253
#define ECONNRESET      254
#define ENOBUFS         255
#define EISCONN         256
#define ENOTCONN        257
#define ETIMEDOUT       260
#define ECONNREFUSED    261
#define EHOSTUNREACH    264

struct sched_param {
    int32_t     sched_priority;     /* 1..255; 0 = inherit from the creator */
    int32_t     sched_curpriority;
    int32_t     __spare[8];
};

struct _thread_attr {               /* this is what pthread_attr_t is in QNX */
    int         __flags;
    size_t      __stacksize;        /* 0 = default (16 KiB) */
    void       *__stackaddr;        /* lowest address of a caller-supplied stack, or NULL */
    void      (*__exitfunc)(void *status);  /* where the thread function returns to */
    int         __policy;           /* SCHED_FIFO / SCHED_RR; 0 = inherit */
    struct sched_param __param;
    unsigned    __guardsize;        /* ignored until the MMU is on */
    unsigned    __prealloc;
    int         __spare[2];
};

/* _thread_attr.__flags, as in QNX: nobody will join this thread, so the
 * kernel forgets it the moment it ends. */
#define PTHREAD_CREATE_DETACHED 0x1

/* NSK extension flag for _thread_attr.__flags: give the thread a
 * floating-point/SIMD context from the start. Without it the context is
 * created on first use (or the thread is killed, if built FP_STRICT=1). */
#define NSK_THREAD_FPU  0x40000000

/* Per-thread data at the top of each stack. TPIDR_EL0 points at a 16-byte
 * TCB whose first word points here; compiler `__thread` variables follow
 * the TCB (aarch64 local-exec TLS model). RV32 tp points just past the TCB. */
struct _thread_local_storage {
    void      (*__exitfunc)(void *);
    void       *__arg;
    int        *__errptr;
    int         __errval;
    unsigned    __flags;
    int         __pid;
    int         __tid;
    unsigned    __owner;
    void       *__stackaddr;
    unsigned    __reserved1;
    unsigned    __numkeys;
    void      **__keydata;
    void       *__cleanup;
    void       *__fpuemu_data;
    void       *__reserved2[2];
};

static inline struct _thread_local_storage *__tls(void)
{
    void **tp;
#ifdef __riscv
    __asm__("mv %0, tp" : "=r"(tp));
    return (struct _thread_local_storage *)tp[-4];
#else
    __asm__("mrs %0, tpidr_el0" : "=r"(tp));
    return (struct _thread_local_storage *)tp[0];
#endif
}
#define errno (*__tls()->__errptr)

union sigval { int sival_int; void *sival_ptr; };

#define SIGEV_NONE      0       /* a timer that is only read (TimerInfo) */
#define SIGEV_PULSE     4
#define SIGEV_UNBLOCK   5       /* TimerTimeout: the blocked call returns ETIMEDOUT */
struct sigevent {
    int             sigev_notify;
    int             sigev_coid;
    short           sigev_priority;
    short           sigev_code;
    union sigval    sigev_value;
};
#define SIGEV_PULSE_INIT(e, coid, prio, code, val) do { \
    (e)->sigev_notify = SIGEV_PULSE; (e)->sigev_coid = (coid); \
    (e)->sigev_priority = (prio); (e)->sigev_code = (code); \
    (e)->sigev_value.sival_int = (val); } while (0)

#define SIGEV_NONE_INIT(e)      ((e)->sigev_notify = SIGEV_NONE)
#define SIGEV_UNBLOCK_INIT(e)   ((e)->sigev_notify = SIGEV_UNBLOCK)

struct _pulse {                 /* layout as in QNX <sys/neutrino.h> */
    uint16_t        type;
    uint16_t        subtype;
    int8_t          code;
    uint8_t         zero[3];
    union sigval    value;
    int32_t         scoid;
};

#define _PULSE_CODE_MINAVAIL 0
/* Sent by the kernel to a server when a process that held a connection to
 * its channel has ended; value.sival_int is the connection id. */
#define _PULSE_CODE_DISCONNECT (-33)

static inline long __kercall(long n, long a0, long a1, long a2, long a3, long a4)
{
#ifdef __riscv
    register long call __asm__("a7") = n;
    register long r0 __asm__("a0") = a0;
    register long r1 __asm__("a1") = a1;
    register long r2 __asm__("a2") = a2;
    register long r3 __asm__("a3") = a3;
    register long r4 __asm__("a4") = a4;
    __asm__ volatile("ecall" : "+r"(r0) : "r"(call), "r"(r1), "r"(r2), "r"(r3), "r"(r4) : "memory");
    return r0;
#else
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    register long x4 __asm__("x4") = a4;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4)
                     : "memory");
    return x0;
#endif
}

/* --- threads ------------------------------------------------------------ */
static inline int ThreadCreate(int pid, void *(*func)(void *), void *arg,
                               const struct _thread_attr *attr)
{ (void)pid; return (int)__kercall(__KER_THREAD_CREATE, (long)func, (long)arg, (long)attr, 0, 0); }

/* tid 0: the calling thread. tid -1: every thread of the calling process,
 * which is how a process exits. `status` is handed to a ThreadJoin(). */
__attribute__((noreturn))
static inline void ThreadDestroy(int tid, int priority, void *status)
{ __kercall(__KER_THREAD_DESTROY, tid, priority, (long)status, 0, 0); for (;;) ; }

/* Wait for a thread of the same process to end and collect its status. */
static inline int ThreadJoin(int tid, void **status)
{ return (int)__kercall(__KER_THREAD_JOIN, tid, (long)status, 0, 0, 0); }

/* Nobody will join this thread of the same process (tid 0: the caller):
 * the kernel forgets it the moment it ends, or now if it has ended already.
 * As PTHREAD_CREATE_DETACHED, but after the thread was made. */
static inline int ThreadDetach(int tid)
{ return (int)__kercall(__KER_THREAD_DETACH, tid, 0, 0, 0, 0); }

static inline int gettid(void)
{ return (int)__kercall(__KER_THREAD_SELF, 0, 0, 0, 0, 0); }

/* QNX does this with ThreadCtl(_NTO_TCTL_NAME); tid 0 = calling thread */
static inline int pthread_setname_np(int tid, const char *name)
{ return (int)__kercall(__KER_THREAD_NAME, tid, (long)name, 0, 0, 0); }

static inline int SchedYield(void)
{ return (int)__kercall(__KER_SCHED_YIELD, 0, 0, 0, 0, 0); }

static inline int SchedSet(int pid, int tid, int policy, int priority)
{ (void)pid; return (int)__kercall(__KER_SCHED_SET, tid, policy, priority, 0, 0); }

/* Returns the policy; *param gets the thread's own priority and, in
 * sched_curpriority, the one it is running at (inherited or not). */
static inline int SchedGet(int pid, int tid, struct sched_param *param)
{ (void)pid; return (int)__kercall(__KER_SCHED_GET, tid, (long)param, 0, 0, 0); }

/* A bit per logical CPU. Return the previous mask; zero only queries it.
 * New threads inherit the creator's mask. A new process starts unrestricted. */
static inline int nsk_runmask(unsigned mask)
{ return (int)__kercall(__KER_NSK_RUNMASK, mask, 0, 0, 0, 0); }

/* CPU on which this call was handled. Pin the caller for a stable CPU ID. */
static inline int nsk_cpu(void)
{ return (int)__kercall(__KER_NSK_CPU, 0, 0, 0, 0, 0); }

/* --- time --------------------------------------------------------------- */
static inline uint64_t ClockTime(void)          /* ns since boot */
{
#ifdef __riscv
    uint64_t ns;
    __kercall(__KER_CLOCK_TIME, (long)&ns, 0, 0, 0, 0);
    return ns;
#else
    return (uint64_t)__kercall(__KER_CLOCK_TIME, 0, 0, 0, 0, 0);
#endif
}

/* The real-time clock: nanoseconds since 1970 (UTC), as QNX's
 * ClockTime(CLOCK_REALTIME, new, old). It runs from 0 at boot until someone
 * sets it (a process needs I/O privilege for that; else -EPERM). *old gets
 * the time before the change. clock_gettime() and clock_settime() use it. */
static inline int nsk_clock_realtime(const uint64_t *new_ns, uint64_t *old_ns)
{
#ifdef __riscv
    return (int)__kercall(__KER_CLOCK_REALTIME, (long)new_ns, (long)old_ns, 0, 0, 0);
#else
    if (old_ns)
        *old_ns = (uint64_t)__kercall(__KER_CLOCK_REALTIME, 0, 0, 0, 0, 0);
    if (new_ns)
        return (int)__kercall(__KER_CLOCK_REALTIME, 1, (long)*new_ns, 0, 0, 0);
    return 0;
#endif
}

static inline int nanosleep_ns(uint64_t ns)
{ return (int)__kercall(__KER_NANOSLEEP, (long)ns, (long)(ns >> 32), 0, 0, 0); }

static inline unsigned delay(unsigned ms)       /* QNX's delay() */
{ nanosleep_ns((uint64_t)ms * 1000000ULL); return 0; }

/* --- timers: QNX's calls ---------------------------------------------------
 * A timer belongs to the process that made it and delivers its event, a
 * pulse, when it expires: once, or every interval_nsec after that. Times are
 * nanoseconds; the clock tick is 1 ms, and a timer never fires early.
 * Clocks: CLOCK_REALTIME (0), CLOCK_MONOTONIC (2). A timer set to an
 * absolute CLOCK_REALTIME time follows changes of that clock; all others
 * count on the monotonic clock. */
struct _itimer {
    uint64_t    nsec;               /* when (TIMER_ABSTIME) or in how long; 0: stopped */
    uint64_t    interval_nsec;      /* then every so often; 0: once */
};
#define TIMER_ABSTIME               0x80000000u
#define _NTO_TIMER_RESET_OVERRUNS   0x20000000u     /* TimerInfo: count from 0 again */

struct _timer_info {
    struct _itimer  itime;          /* when it expires next (on its clock), and the interval */
    struct _itimer  otime;          /* how long until then */
    uint32_t        flags;          /* _NTO_TI_* */
    int32_t         tid;            /* who made it */
    int32_t         notify;         /* SIGEV_* */
    int32_t         clockid;
    uint32_t        overruns;       /* expiries that gave no event of their own: the thread was too
                                       slow for the interval, or the channel's pulse queue was full */
    struct sigevent event;
};
#define _NTO_TI_ACTIVE              0x0001
#define _NTO_TI_ABSOLUTE            0x0002
#define _NTO_TI_TOD_BASED           0x0004          /* follows the real-time clock */
#define _NTO_TI_EXPIRED             0x0008          /* was set, has fired, is not set again */

static inline int TimerCreate(int clockid, const struct sigevent *event)        /* returns the timer's id */
{ return (int)__kercall(__KER_TIMER_CREATE, clockid, (long)event, 0, 0, 0); }
static inline int TimerDestroy(int id)
{ return (int)__kercall(__KER_TIMER_DESTROY, id, 0, 0, 0, 0); }
static inline int TimerSettime(int id, unsigned flags, const struct _itimer *itime, struct _itimer *oitime)
{ return (int)__kercall(__KER_TIMER_SETTIME, id, flags, (long)itime, (long)oitime, 0); }
static inline int TimerInfo(int pid, int id, unsigned flags, struct _timer_info *info)
{ return (int)__kercall(__KER_TIMER_INFO, pid, id, flags, (long)info, 0); }
/* The process's alarm. NSK has no signals, so what happens when it expires
 * is SIGALRM's default action: the process ends. itime 0 or nsec 0: cancel. */
static inline int TimerAlarm(int clockid, const struct _itimer *itime, struct _itimer *otime)
{ return (int)__kercall(__KER_TIMER_ALARM, clockid, (long)itime, (long)otime, 0, 0); }

/* A timeout for the next kernel call of this thread, if that call blocks in
 * one of the states in `flags`: it then returns -ETIMEDOUT at the given time.
 * Armed inside the kernel together with the blocking, so the time cannot run
 * out unnoticed between the two calls. It holds for one kernel call only,
 * whether that blocks or not. The time counts from this call (*ntime: ns
 * from now, or with TIMER_ABSTIME a time on the clock; ntime 0: do not wait
 * at all). notify: 0 or an event of SIGEV_UNBLOCK. flags 0: cancel. */
#define _NTO_TIMEOUT_SEND       (1u << 3)
#define _NTO_TIMEOUT_REPLY      (1u << 4)
#define _NTO_TIMEOUT_RECEIVE    (1u << 5)
#define _NTO_TIMEOUT_NANOSLEEP  (1u << 6)
#define _NTO_TIMEOUT_JOIN       (1u << 7)
#define _NTO_TIMEOUT_MUTEX      (1u << 9)
#define _NTO_TIMEOUT_CONDVAR    (1u << 10)
#define _NTO_TIMEOUT_SEM        (1u << 11)
static inline int TimerTimeout(int clockid, unsigned flags, const struct sigevent *notify,
                               const uint64_t *ntime, uint64_t *otime)
{ return (int)__kercall(__KER_TIMER_TIMEOUT, clockid, flags, (long)notify, (long)ntime, (long)otime); }

/* --- message passing ---------------------------------------------------- */
static inline int ChannelCreate(unsigned flags)
{ return (int)__kercall(__KER_CHANNEL_CREATE, flags, 0, 0, 0, 0); }

static inline int ConnectAttach(uint32_t nd, int pid, int chid, unsigned index, int flags)
{ (void)nd; (void)pid; (void)index; (void)flags;
  return (int)__kercall(__KER_CONNECT_ATTACH, chid, 0, 0, 0, 0); }

static inline long MsgSend(int coid, const void *smsg, size_t sbytes, void *rmsg, size_t rbytes)
{ return __kercall(__KER_MSG_SEND, coid, (long)smsg, (long)sbytes, (long)rmsg, (long)rbytes); }

/* Destroying a channel fails everyone blocked on it with -ESRCH and
 * closes the connections to it. The kernel does this for all channels of
 * a process that ends. */
static inline int ChannelDestroy(int chid)
{ return (int)__kercall(__KER_CHANNEL_DESTROY, chid, 0, 0, 0, 0); }

static inline int ConnectDetach(int coid)
{ return (int)__kercall(__KER_CONNECT_DETACH, coid, 0, 0, 0, 0); }

/* Who sent a message, filled in by MsgReceive when `info` is not NULL.
 * Fields as in QNX. A server tells its clients' opens apart by `coid`
 * (connection ids are global in NSK, so it also serves as QNX's scoid). */
struct _msg_info {
    uint32_t    nd, srcnd;
    int32_t     pid, tid;           /* the sender; pid 0 is a kernel thread */
    int32_t     chid, scoid, coid;
    int32_t     msglen;             /* bytes copied to the receiver */
    int32_t     srcmsglen;          /* bytes the sender sent */
    int32_t     dstmsglen;          /* size of the sender's reply buffer */
    int16_t     priority;
    int16_t     flags;
    uint32_t    reserved;
};

/* Returns rcvid > 0 for a message, 0 for a pulse. */
static inline int MsgReceive(int chid, void *msg, size_t bytes, struct _msg_info *info)
{ return (int)__kercall(__KER_MSG_RECEIVE, chid, (long)msg, (long)bytes, (long)info, 0); }

static inline int MsgReply(int rcvid, long status, const void *msg, size_t bytes)
{ return (int)__kercall(__KER_MSG_REPLY, rcvid, status, (long)msg, (long)bytes, 0); }

static inline int MsgError(int rcvid, int err)
{ return MsgReply(rcvid, -err, 0, 0); }

static inline int MsgSendPulse(int coid, int priority, int code, int value)
{ return (int)__kercall(__KER_MSG_SEND_PULSE, coid, priority, code, value, 0); }

/* --- interrupts ----------------------------------------------------------
 * As in QNX: the kernel masks the interrupt, delivers the event, and the
 * driver thread unmasks it once it has serviced the device. */
/* NSK: the line is edge triggered (an MSI turned into an interrupt, as
 * the Pi 5's RP1 sends them). Without it, level triggered. */
#define NSK_INTR_FLAGS_EDGE 0x10000
static inline int InterruptAttachEvent(int intr, const struct sigevent *event, unsigned flags)
{ return (int)__kercall(__KER_INTERRUPT_ATTACH_EVENT, intr, (long)event, flags, 0, 0); }

static inline int InterruptUnmask(int intr, int id)
{ return (int)__kercall(__KER_INTERRUPT_UNMASK, intr, id, 0, 0, 0); }

static inline int InterruptDetach(int id)
{ return (int)__kercall(__KER_INTERRUPT_DETACH, id, 0, 0, 0, 0); }

/* --- path manager -----------------------------------------------------------
 * A server gives its channel a name; clients turn the name into a
 * connection. In QNX these are resmgr_attach() and the connect message
 * that open() sends to the process manager. */
static inline int nsk_path_attach(const char *path, int chid)
{ return (int)__kercall(__KER_PATH_ATTACH, (long)path, chid, 0, 0, 0); }

static inline int nsk_path_open(const char *path)       /* returns a coid */
{ return (int)__kercall(__KER_PATH_OPEN, (long)path, 0, 0, 0, 0); }

/* --- debug -------------------------------------------------------------- */
static inline void DebugThreads(void)
{ __kercall(__KER_DEBUG_THREADS, 0, 0, 0, 0, 0); }

/* --- NSK: start a program from the image filesystem as a new EL0 process.
 * The program's _start receives arg0 and arg1. Returns the pid. (In QNX
 * this is a message to the process manager, wrapped by spawn().) */
static inline int nsk_run(const char *path, long arg0, long arg1)
{ return (int)__kercall(__KER_NSK_RUN, (long)path, arg0, arg1, 0, 0); }

/* The same, with I/O privilege: the process may map device memory and
 * attach interrupts. Only kernel threads and privileged processes can
 * give it. (QNX: root plus ThreadCtl(_NTO_TCTL_IO).) */
#define NSK_RUN_IO      1
static inline int nsk_run_io(const char *path, long arg0, long arg1)
{ return (int)__kercall(__KER_NSK_RUN, (long)path, arg0, arg1, NSK_RUN_IO, 0); }

/* The general form. `stdio` names the device the program's descriptors 0,
 * 1 and 2 are opened on, e.g. "/dev/ser1"; NULL means the same as the
 * caller's. */
static inline int nsk_run_on(const char *path, long arg0, long arg1, int flags, const char *stdio)
{ return (int)__kercall(__KER_NSK_RUN, (long)path, arg0, arg1, flags, (long)stdio); }

/* End process `pid` and everything it holds, as a fault in it would. This
 * is what the shell's slay uses. (QNX: SignalKill() with SIGTERM/SIGKILL;
 * NSK has no signals, so there is nothing for the process to catch.) */
/* Reset (0) or power off (1) the board through the firmware (PSCI), on boards
 * without a board server. Returns only if that is not possible: -ENOSYS. */
static inline int nsk_power(int off)
{ return (int)__kercall(__KER_NSK_POWER, off, 0, 0, 0, 0); }

static inline int nsk_kill(int pid)
{ return (int)__kercall(__KER_NSK_KILL, pid, 0, 0, 0, 0); }

/* --- NSK: the system log. Everything the kernel prints, and what the serial
 * driver adds with nsk_log_add (all console output), is kept in a ring
 * buffer. nsk_log_read copies up to `len` bytes starting at position *pos
 * (0 = the oldest kept) and moves *pos on; it returns 0 at the end. */
static inline long nsk_log_read(uint64_t *pos, char *buf, size_t len)
{ return __kercall(__KER_NSK_LOG, 0, (long)pos, (long)buf, (long)len, 0); }
static inline long nsk_log_add(const char *buf, size_t len)
{ return __kercall(__KER_NSK_LOG, 1, 0, (long)buf, (long)len, 0); }

/* --- NSK: debugging another process (what a gdb server and a dumper need;
 * QNX offers this through /proc/<pid>/as and devctl). A stopped process
 * runs none of its threads. The debugger is told of stops by a pulse on
 * the connection it gave: code NSK_PULSE_STOPPED or NSK_PULSE_EXITED,
 * value = pid. */
#define NSK_RUN_STOPPED     2           /* nsk_run_on flag: stopped before its first instruction */
#define NSK_PULSE_STOPPED   20
#define NSK_PULSE_EXITED    21
enum {
    NSK_DBG_ATTACH,     /* a = coid for the pulses. pid 0: for every process that faults
                           and has no debugger of its own (the dumper) */
    NSK_DBG_STOP,
    NSK_DBG_CONT,       /* a = tid to single-step, or 0 */
    NSK_DBG_STATUS,     /* a = struct nsk_dbg_status * */
    NSK_DBG_GETREGS,    /* a = tid, b = struct nsk_dbg_regs * */
    NSK_DBG_SETREGS,
    NSK_DBG_READ,       /* a = address, b = buffer, c = bytes (at most 1024) */
    NSK_DBG_WRITE,      /* also into read-only pages: breakpoints */
    NSK_DBG_NEXTPAGE,   /* a = address, b = uint64_t *: the next mapped page at or after it */
    NSK_DBG_THREAD,     /* RV32: a = tid, b = text buffer, c = its size: name and state.
                           RV32 has no READ, WRITE and NEXTPAGE, as all memory is shared, and
                           CONT with a tid lets only that thread run, without a step. */
};
struct nsk_dbg_status {
    int         stopped;
    int         tid;                    /* the thread that caused the stop, or 0 */
    int         signal;                 /* as gdb names them: 5 trap, 11 segv, 4 ill, 7 bus, 2 int */
    int         nthreads;
    uint64_t    addr;                   /* fault address, or pc for a trap */
    char        name[16];
};
struct nsk_dbg_regs {
#ifdef __riscv
    uint32_t    x[32], pc;
#else
    uint64_t    x[31], sp, pc, pstate;
#endif
};
static inline long nsk_debug(int op, int pid, long a, long b, long c)
{ return __kercall(__KER_NSK_DEBUG, op, pid, a, b, c); }

/* Start a program from an ELF image in the caller's memory, for programs
 * that are not in the image filesystem: the shell reads a file from the SD
 * card and hands it over. `name` is what ps shows. Flags as for nsk_run_on. */
struct nsk_run_image {
    const void *image;
    size_t      size;               /* at most 2 MiB */
    const char *name;
    long        arg0, arg1;
    int         flags;
};
static inline int nsk_run_image(const struct nsk_run_image *r)
{ return (int)__kercall(__KER_NSK_RUN_IMAGE, (long)r, 0, 0, 0, 0); }

/* The line this process was started with: its program's path and, after a
 * space, whatever followed it (nsk_run("/proc/boot/prog --flag value", ...)).
 * NSK passes two numbers to a program, not argv: a program that wants words
 * asks for the line and cuts it up. */
static inline int nsk_cmdline(char *buf, size_t len)
{ return (int)__kercall(__KER_NSK_CMDLINE, (long)buf, (long)len, 0, 0, 0); }

/* The stdio device this process was started on. */
static inline int nsk_stdio_path(char *buf, size_t len)
{ return (int)__kercall(__KER_NSK_STDIO, (long)buf, (long)len, 0, 0, 0); }

/* --- NSK convenience: create a named thread in one call ------------------ */
static inline int nsk_spawn(void *(*fn)(void *), void *arg, int prio, int policy,
                            const char *name, int flags, size_t stacksize, void *stackaddr)
{
    struct _thread_attr a = { 0 };
    a.__flags = flags;
    a.__stacksize = stacksize;
    a.__stackaddr = stackaddr;
    a.__policy = policy;
    a.__param.sched_priority = prio;
    /* the name rides along in x3 so the thread is named before it first runs */
    return (int)__kercall(__KER_THREAD_CREATE, (long)fn, (long)arg, (long)&a, (long)name, 0);
}
#ifdef __cplusplus
}
#endif
