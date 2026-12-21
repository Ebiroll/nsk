/* Kernel-internal definitions. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>
#include "board.h"
#include "neutrino.h"
#include "sync.h"
#include "smp.h"

#define NSK_VERSION     "0.21"

#ifdef NSK_RV32                     /* these tables are in the 512 KB of SRAM */
#define MAX_THREADS     48
#define MAX_IRQS        (32 + 169)
#else
#define MAX_THREADS     96          /* an idle system on four cores uses 26 */
#define MAX_IRQS        512
#endif
#define MAX_CHANNELS    32
#define MAX_CONNECTS    64
#define MAX_NAMES       32
#define NAME_LEN        32
#define CMDLINE_LEN     224             /* a program with its arguments */
#define DEFAULT_STACK   (16 * 1024)
#define MIN_STACK       4096
#define PAGE_SIZE       4096UL
#define MAX_PROCS       16

/* Address space. The kernel lives in the upper half at KERNEL_BASE +
 * physical address; processes get the lower half. */
#define KERNEL_BASE     0xFFFFFF8000000000UL
#define USER_LIMIT      0x0000008000000000UL    /* 2^39 */
#define USER_STACK_TOP  0x0000007FF0000000UL
#define USER_STACK_SIZE (64 * 1024UL)
#define USER_MMAP_BASE  0x0000001000000000UL    /* anonymous memory: mmap(), malloc() */
#define USER_DEV_BASE   0x0000004000000000UL    /* device mappings of a process */
/* The page pool runs from the end of the kernel image to POOL_END, which
 * each board header sets to RAM it is sure of. */
extern uint64_t kva_off;                        /* 0 until the MMU is on, then KERNEL_BASE */
#define P2V(pa)         ((void *)((uint64_t)(pa) + kva_off))
#define V2P(va)         ((uint64_t)(va) - kva_off)
#define STACK_MAGIC     0x4e534b5f53544b21ULL   /* "NSK_STK!" at the stack base */
#define NPRIO           256
#define TICK_HZ         1000
#define RR_TICKS        4           /* QNX default timeslice: 4 x 1 ms */
#define PULSE_QLEN      32
#define THREAD_NAME_LEN 16

/* FP_STRICT=0: a thread's FP/SIMD context is created on first use.
 * FP_STRICT=1: only threads created with NSK_THREAD_FPU may use FP/SIMD;
 *              any other thread that tries is killed. */
#ifndef FP_STRICT
#define FP_STRICT 0
#endif

#ifdef NSK_RV32
/* start.S saves a0-a7, t0-t6, s0-s11, gp, tp, padding, ra, sp, mepc. */
struct frame {
    uint32_t x[31], sp_el0, elr;
};
_Static_assert(sizeof(struct frame) == 132, "RV32 frame layout");
/* The places start.S (context, trap, exc_return) and k_debug()'s register table count on. */
_Static_assert(__builtin_offsetof(struct frame, x[7]) == 28, "a7, the kernel call number");
_Static_assert(__builtin_offsetof(struct frame, x[28]) == 112, "tp");
_Static_assert(__builtin_offsetof(struct frame, x[30]) == 120, "ra");
_Static_assert(__builtin_offsetof(struct frame, sp_el0) == 124, "sp");
_Static_assert(__builtin_offsetof(struct frame, elr) == 128, "mepc");
#else
/* Saved general-purpose state; layout must match vectors.S (272 bytes). */
struct frame {
    uint64_t x[31];
    uint64_t sp_el0;
    uint64_t elr;
    uint64_t spsr;
};
_Static_assert(sizeof(struct frame) == 272, "frame layout");

#endif

#ifdef NSK_RV32
struct fpctx { uint32_t f[32], fcsr; };     /* layout as in src/rv32/fpu.S */
void rv_fp_save(struct fpctx *fp);
void rv_fp_restore(const struct fpctx *fp);
void rv_fp_off(void);
#else
/* Saved FP/SIMD state; layout must match fpu.S (528 bytes). */
struct fpctx {
    uint64_t v[64];                 /* q0..q31 */
    uint64_t fpcr, fpsr;
} __attribute__((aligned(16)));
#endif

/* Thread states, named after QNX's STATE_* */
enum tstate {
    STATE_DEAD = 0,
    STATE_RUNNING,
    STATE_READY,
    STATE_SEND,         /* MsgSend, server has not received yet */
    STATE_REPLY,        /* MsgSend, server received, waiting for MsgReply */
    STATE_RECEIVE,      /* MsgReceive, nothing to receive */
    STATE_NANOSLEEP,
    STATE_JOIN,         /* ThreadJoin, target still alive */
    STATE_ZOMBIE,       /* ended, exit status kept for a ThreadJoin */
    STATE_MUTEX,        /* waiting for a mutex */
    STATE_CONDVAR,      /* waiting on a condition variable */
    STATE_SEM,          /* waiting on a semaphore */
    STATE_STOPPED,      /* would be ready, but its process is stopped by a debugger */
};

struct channel;

struct process {
    int         used;
    int         pid;
    uint64_t   *l1;                 /* lower-half translation table */
    int         nthreads;
    uint32_t    stack_slots;        /* bitmap of thread-stack slots in use */
    uint64_t    tls_vaddr;          /* PT_TLS: initial image of __thread variables */
    uint64_t    tls_filesz, tls_memsz, tls_align;
    int         io;                 /* may map devices and attach interrupts */
    uint64_t    dev_next;           /* next free address for device mappings */
    uint64_t    mmap_next;          /* next free address for anonymous memory (the heap) */
    char        stdio[NAME_LEN];    /* device its descriptors 0-2 are opened on */
    char        cmdline[CMDLINE_LEN];   /* the program and its arguments, as given to run it */
    char        name[THREAD_NAME_LEN];  /* the program */
    int         debugger;           /* coid for stop and exit pulses, or 0 */
    int         stopped;            /* no thread of it runs */
    int         only;               /* stopped, except this thread (RV32 single step) */
    int         fpu;                /* RV32: built for hardware floating point */
    int         exit_code, exit_signal; /* how it ended */
    int         stop_tid, stop_signal;
    uint64_t    stop_addr;
};

/* Thread stacks of a process: slot n ends at USER_STACK_TOP - n * spacing.
 * The unmapped rest of each slot is the guard area. */
#define USER_STACK_SPACING  (1UL << 20)
#define USER_STACK_MAX      (USER_STACK_SPACING - 64 * 1024UL)
#define USER_STACK_SLOTS    32

struct uthread_args {
    uint64_t    entry, sp, tp, lr;
    long        arg0, arg1;
    int         prio, policy;
    const char *name;
    uint64_t    stack;              /* lowest address */
    size_t      stack_size;
    int         slot;               /* stack slot, or -1 for a caller-supplied stack */
    int         fpu;                /* NSK_THREAD_FPU: FP context from the start */
    int         detached;           /* PTHREAD_CREATE_DETACHED */
};

struct thread {
    _Alignas(16) struct frame frame;          /* saved registers; SP_EL1 points past it while running */
    struct frame   *ctx;            /* = &frame */
    int             tid;
    uint8_t         prio;           /* effective priority */
    uint8_t         base_prio;      /* priority set by the thread itself */
    uint8_t         run_prio;       /* base, or a client's while serving its message */
    uint8_t         policy;
    uint8_t         state;
    unsigned        runmask;
    uint8_t         cpu;            /* where it runs, or last ran */
    int             slice;          /* RR ticks left */
    int             yield;          /* go to the tail of the ready queue */
    char            name[THREAD_NAME_LEN];
    uint64_t        cpu_ticks;

    uint8_t        *stack_base;     /* lowest address */
    size_t          stack_size;
    int             stack_owned;    /* allocated by the kernel */
    uint8_t        *stack_raw;      /* what kmalloc returned */
    uint8_t        *guard;          /* unmapped page below the stack, or NULL */
    uint64_t        tpidr;          /* TPIDR_EL0 while not running */
    struct fpctx   *fp;             /* NULL: general registers only */
    struct process *proc;           /* NULL: kernel thread (EL1); else runs at EL0 */
    uint64_t        ustack;         /* EL0 threads: stack in the process */
    size_t          ustack_size;
    int             uslot;
    int             detached;
    void           *exit_status;
    struct thread  *joiners;        /* threads in ThreadJoin on this one */
    struct thread  *join_target;
    struct process *zproc;          /* zombies: the process they belonged to */

    /* waiting on a sync object: the key is (process, address) */
    struct process *sync_proc;
    uint64_t        sync_addr;
    uint64_t        sync_mutex;     /* condvar waiters: the mutex to take back */
    struct thread  *sync_owner;     /* mutex waiters: who holds it (inherits our priority) */
    void          **join_status;

    int             step;           /* single-step: one instruction, then stop the process */
    struct thread  *rq_next, *rq_prev;  /* ready queue */
    struct thread  *wnext;              /* sleep list / channel queues */
    uint64_t        wake_tick;

    /* TimerTimeout */
    unsigned        tmo_flags;      /* states the next kernel call may time out in; 0: none asked */
    uint64_t        tmo_deadline;   /* ns on the monotonic clock */
    uint8_t         tmo_active;     /* blocked with the timeout running */
    uint8_t         tmo_state;      /* the state it blocked in */
    unsigned        tmo_mask;       /* the states asked for */
    long            wake_status;    /* what a mutex wait returns when the mutex comes (0, or -ETIMEDOUT
                                       for a condvar wait that timed out and now takes its mutex back) */
    uint16_t        send_seq;       /* MsgSend: which send this is; part of the rcvid, so that a late
                                       MsgReply to a send that timed out cannot answer the next one */

    /* MsgSend side */
    struct channel *chan;
    const void     *smsg;  size_t sbytes;
    void           *rmsg;  size_t rbytes;
    /* MsgReceive side */
    void           *rbuf;  size_t rbuf_len;
    struct _msg_info *rinfo;
    int             send_coid;
};

struct channel {
    int             used;
    struct process *owner;          /* NULL: a kernel thread's */
    struct thread  *send_q;         /* SEND-blocked clients, by priority */
    struct thread  *recv_q;         /* RECEIVE-blocked servers, FIFO */
    struct _pulse   pulses[PULSE_QLEN];
    uint8_t         pulse_prio[PULSE_QLEN];
    int             p_head, p_count;
};


extern volatile uint64_t ticks;

/* kernel.c */
void  kernel_init(void);
int   kthread_create(void *(*fn)(void *), void *arg, const struct _thread_attr *attr,
                     int def_prio, int def_policy, const char *name);
void  kernel_start(void) __attribute__((noreturn));
struct frame *exc_sync(struct frame *f);
struct frame *exc_irq(struct frame *f);
struct frame *exc_bad(struct frame *f);
void  exc_kernel(struct frame *f);

/* mmu.c */
void  mmu_init(void);
void  mmu_enable(void);
void  mmu_drop_identity(void);
void  mmu_user_switch(struct process *p);
int   mmu_user_map(struct process *p, uint64_t va, void *page, int writable, int executable);
int   mmu_user_map_device(struct process *p, uint64_t va, uint64_t pa);
int   mmu_user_map_shared(struct process *p, uint64_t va, uint64_t pa);
int   mmu_user_map_dma(struct process *p, uint64_t va, void *page, int cached);
void *mmu_user_unmap_dma(struct process *p, uint64_t va, size_t pages);
void  page_free_contig(void *mem, size_t pages);
void *page_alloc_contig(size_t pages);
void *mmu_user_ptr(struct process *p, uint64_t va, int write);
void  mmu_user_destroy(struct process *p);
void  mmu_user_unmap(struct process *p, uint64_t va, size_t pages);
extern _Atomic int fault_expected;      /* faults the self tests are about to cause */
struct process *proc_by_pid(int pid);
uint64_t mmu_user_next(struct process *p, uint64_t va);
size_t page_total_count(void);
void  page_reserve(uint64_t start, uint64_t end);
void  page_init_high(uint64_t start_pa, uint64_t end_pa);
void  mmu_map_ram(uint64_t pa, uint64_t size);
void  klog_add(const char *s, size_t n);
long  klog_read(uint64_t *pos, char *buf, size_t len);
void  mmu_flush_icache(void);
void  mmu_sync_code(void *p, size_t len);
void  page_init(uint64_t start_pa, uint64_t end_pa);
void *page_alloc(void);
void  page_free(void *page);
size_t page_free_count(void);

/* proc.c */
int   proc_spawn(const char *cmdline, long arg0, long arg1, int io, const char *stdio);
int   proc_spawn_image(const uint8_t *image, size_t size, const char *cmdline, long arg0, long arg1,
                       int io, const char *stdio);
long  proc_mmap_dma(struct process *p, size_t len, uint64_t *phys, int cached);
long  proc_munmap_dma(struct process *p, uint64_t va, size_t len);
long  proc_mmap_anon(struct process *p, size_t len, int exec);
long  proc_munmap(struct process *p, uint64_t va, size_t len);
long  proc_mmap_device(struct process *p, uint64_t pa, size_t len);
int   user_ok(struct thread *t, const void *p, size_t n, int write);
int   xcopy(struct thread *dt, void *dst, struct thread *st, const void *src, size_t n);
int   copy_in_str(struct thread *t, char *dst, const char *src, size_t max);
int   proc_ok(struct process *p, uint64_t va, size_t n, int write);
int   xcopy_p(struct process *dp, void *dst, struct process *sp, const void *src, size_t n);
int   proc_thread_create(struct process *p, uint64_t entry, long arg0, long arg1,
                         const struct _thread_attr *attr, int def_prio, int def_policy,
                         const char *name);
int   proc_thread_gone(struct process *p, uint64_t stack, size_t size, int slot);
int   uthread_create(struct process *p, const struct uthread_args *a);
void  mmu_guard(void *page, int on);
int   mmu_tables_used(void);
void  exc_return(struct frame *f) __attribute__((noreturn));

/* fpu.S */
void  fp_save(struct fpctx *c);
void  fp_restore(const struct fpctx *c);

/* kmalloc.c */
void  kmalloc_init(void);
void *kmalloc(size_t n);            /* 16-byte aligned */
void  kfree(void *p);
size_t kheap_free(void);
size_t kheap_size(void);

/* ifs.c: read-only image filesystem, QNX IFS layout */
#define S_IFMT   0170000
#define S_IFDIR  0040000
#define S_IFREG  0100000
#define S_IFLNK  0120000
#define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)
#define S_ISREG(m) (((m) & S_IFMT) == S_IFREG)
#define S_ISLNK(m) (((m) & S_IFMT) == S_IFLNK)
struct ifs_entry {
    const char    *path;            /* no leading '/', "" for the root */
    uint32_t       mode, ino, mtime;
    uint32_t       size;            /* file size, or link target length */
    const uint8_t *data;            /* files */
    const char    *target;          /* links */
};
int   ifs_init(void);
int   ifs_next(uint32_t *pos, struct ifs_entry *e);
int   ifs_lookup(const char *path, struct ifs_entry *e);
const char *ifs_mountpoint(void);
size_t ifs_size(void);

/* uart.c */
uint32_t uart_init(void);
void  uart_putc(char c);

/* gic.c */
void  gic_init(void);
void  gic_cpu_init(void);
void  gic_resched(unsigned targets);
void  gic_enable(int intid);
void  gic_set_edge(int intid, int edge);
void  gic_disable(int intid);
uint32_t gic_ack(void);
void  gic_eoi(uint32_t iar);
int   gic_num_irqs(void);

/* timer.c */
void  timer_init(void);
void  timer_cpu_init(void);
void  timer_rearm(void);
uint64_t timer_ns(void);
uint64_t timer_ticks(void);
uint64_t timer_freq(void);
uint64_t timer_count(void);                     /* the counter itself */

/* The event trace (trace.c, nsktrace.h). TRACE(event, thread, a, b, c) is
 * one test of a flag while tracing is off, and nothing at all in a kernel
 * built with TRACE=0. Only with the kernel lock held. */
#define NSK_KERNEL
#include "nsktrace.h"
struct thread;
long k_trace(struct thread *caller, long op, long a, long b, long c);
#ifdef NSK_TRACE
extern int trace_on;
void trace_log(unsigned event, const struct thread *t, uint32_t a, uint32_t b, uint32_t c);
#define TRACE(event, t, a, b, c) \
    do { if (trace_on) trace_log((event), (t), (uint32_t)(a), (uint32_t)(b), (uint32_t)(c)); } while (0)
#define TRACE_ON trace_on
void trace_proc_start(uint32_t parent, uint32_t pid);
void trace_proc_end(uint32_t pid);
#else
#define trace_proc_start(parent, pid) do { } while (0)
#define trace_proc_end(pid) do { } while (0)
#define TRACE(event, t, a, b, c) do { } while (0)
#define TRACE_ON 0
#endif

/* kprintf.c / lib.c */
int   kprintf(const char *fmt, ...);
int   kvprintf(const char *fmt, va_list ap);
int   ksnprintf(char *buf, size_t n, const char *fmt, ...);
int   kvsnprintf(char *buf, size_t n, const char *fmt, va_list ap);
void *memcpy(void *d, const void *s, size_t n);
void *memset(void *d, int c, size_t n);
int   memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
int   strcmp(const char *a, const char *b);
int   strncmp(const char *a, const char *b, size_t n);
long  strtol_simple(const char *s, const char **end);

#ifdef NSK_RV32
static inline uint64_t irq_save(void)
{
    unsigned prev;
    __asm__ volatile("csrrci %0, mstatus, 8" : "=r"(prev) :: "memory");
    return prev & 8;
}
static inline void irq_restore(uint64_t d)
{ __asm__ volatile("csrs mstatus, %0" :: "r"((unsigned)d) : "memory"); }
#else
static inline uint64_t irq_save(void)
{ uint64_t d; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(d) :: "memory"); return d; }
static inline void irq_restore(uint64_t d)
{ __asm__ volatile("msr daif, %0" :: "r"(d) : "memory"); }

#endif

/* device registers are given as physical addresses */
#define mmio_w32(a, v)  (*(volatile uint32_t *)((uintptr_t)(a) + kva_off) = (v))
#define mmio_r32(a)     (*(volatile uint32_t *)((uintptr_t)(a) + kva_off))

/* apps (run as threads) */
void *init_main(void *arg);
void *ifs_server(void *arg);
struct cpu_ident { uint64_t midr, pfr0, isar0, isar1; };     /* midr 0: this CPU never started */
extern struct cpu_ident cpu_idents[MAX_CPUS];
void  cpu_ident_note(int cpu);
uint64_t fp_work(unsigned seed, unsigned n);    /* apps/fptest.c, built with FP */
