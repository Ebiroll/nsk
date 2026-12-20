/* Espressif's Wi-Fi driver on NSK: the NSK side of os.h. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <nsk.h>
#include "neutrino.h"
#include "os.h"

#define IRQ_PRIO 30             /* above every thread of the driver */

static pthread_mutex_t lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;

void os_lock(void)   { pthread_mutex_lock(&lock); }
void os_unlock(void) { pthread_mutex_unlock(&lock); }

/* The next kernel call gives up at this time, if it waits. */
static void limit(unsigned state, uint64_t until)
{
    if (until != OS_FOREVER)
        TimerTimeout(CLOCK_MONOTONIC, state | TIMER_ABSTIME, 0, &until, 0);
}

int os_wait(struct os_sync *cond, uint64_t until)
{
    int depth = lock.__count;           /* the kernel gives up the lock however often it is held */
    lock.__count = (int)_NTO_SYNC_RECURSIVE;
    limit(_NTO_TIMEOUT_CONDVAR, until);
    int r = SyncCondvarWait((sync_t *)cond, &lock);
    lock.__count = depth;
    return r != -ETIMEDOUT;
}

void os_wake(struct os_sync *cond) { SyncCondvarSignal((sync_t *)cond, 1); }

void os_mutex_init(struct os_sync *mutex)
{
    *(pthread_mutex_t *)mutex = (pthread_mutex_t)PTHREAD_RECURSIVE_MUTEX_INITIALIZER;
}

int os_mutex_lock(struct os_sync *mutex, uint64_t until)
{
    pthread_mutex_t *m = (pthread_mutex_t *)mutex;
    if (!pthread_mutex_trylock(m))
        return 1;
    if (until <= os_now())
        return 0;
    limit(_NTO_TIMEOUT_MUTEX, until);
    return SyncMutexLock(m) == 0;
}

int os_mutex_unlock(struct os_sync *mutex) { return !pthread_mutex_unlock((pthread_mutex_t *)mutex); }

uint64_t os_now(void)           { return ClockTime(); }
void os_delay(uint64_t ns)      { nanosleep_ns(ns); }
int  os_self(void)              { return __tls()->__tid; }
void os_one_cpu(void)           { nsk_runmask(1); }
void os_print(const char *text) { fputs(text, stdout); }

struct start { void (*fn)(void *); void *arg; };

static void *run(void *arg)
{
    struct start s = *(struct start *)arg;
    free(arg);
    s.fn(s.arg);
    return 0;
}

int os_thread(void (*fn)(void *), void *arg, const char *name, unsigned stack, int prio)
{
    struct start *s = malloc(sizeof(*s));
    pthread_attr_t attr = { .__flags = PTHREAD_CREATE_DETACHED, .__stacksize = (stack + 4095) & ~4095u,
                            .__policy = SCHED_FIFO, .__param.sched_priority = prio };
    pthread_t id;
    if (!s)
        return -1;
    *s = (struct start){ fn, arg };
    if (pthread_create(&id, &attr, run, s)) {
        free(s);
        return -1;
    }
    pthread_setname_np(id, name);
    return id;
}

void os_thread_end(void) { pthread_exit(0); }

/* ---- interrupts ---- */

static struct irq {
    unsigned source;
    int      attached, enabled, waiting;    /* waiting: came while disabled, and is still masked */
    void   (*fn)(void *);
    void    *arg;
} irqs[32];
static int irq_coid;

static void irq_thread(void *arg)
{
    int chid = (int)(long)arg;
    for (;;) {
        struct _pulse p;
        if (MsgReceive(chid, &p, sizeof(p), 0) != 0)
            continue;
        struct irq *q = &irqs[p.value.sival_int];
        os_lock();
        int run = q->enabled && q->fn;
        q->waiting = !run;
        os_unlock();
        if (run) {
            q->fn(q->arg);
            InterruptUnmask((int)q->source + 32, (int)q->source + 32);
        }
    }
}

void os_irq_start(void)
{
    int chid = ChannelCreate(0);
    irq_coid = ConnectAttach(0, 0, chid, 0, 0);
    os_thread(irq_thread, (void *)(long)chid, "wifi-irq", 16384, IRQ_PRIO);
}

void os_irq_connect(unsigned id, unsigned source) { irqs[id & 31].source = source; }

void os_irq_handler(unsigned id, void (*fn)(void *), void *arg)
{
    os_lock();
    irqs[id & 31].fn = fn;
    irqs[id & 31].arg = arg;
    os_unlock();
}

void os_irq_enable(unsigned id, int on)
{
    struct irq *q = &irqs[id & 31];
    int irq = (int)q->source + 32;
    os_lock();
    q->enabled = on;
    if (on && !q->attached) {
        struct sigevent ev;
        SIGEV_PULSE_INIT(&ev, irq_coid, IRQ_PRIO, 1, (int)(id & 31));
        q->attached = InterruptAttachEvent(irq, &ev, 0) >= 0;
        if (!q->attached)
            printf("wifi: cannot attach interrupt %d\n", irq);
    } else if (on && q->waiting) {
        q->waiting = 0;
        InterruptUnmask(irq, irq);
    }
    os_unlock();
}

/* ---- on-chip memory: what the kernel image leaves at both ends ---- */

struct block { uint32_t size; uint32_t used; };         /* size of what follows */
extern char __sram_heap_start[], __sram_heap_end[], __sram_heap2_start[], __sram_heap2_end[];
static struct { char *start, *end; } regions[2];

static struct block *next(struct block *b) { return (struct block *)((char *)(b + 1) + b->size); }

static void sram_init(void)
{
    regions[0].start = __sram_heap_start;
    regions[0].end = __sram_heap_end;
    regions[1].start = __sram_heap2_start;
    regions[1].end = __sram_heap2_end;
    for (int i = 0; i < 2; i++)
        *(struct block *)regions[i].start =
            (struct block){ (uint32_t)(regions[i].end - regions[i].start - sizeof(struct block)), 0 };
}

void *os_sram_alloc(size_t size)
{
    void *p = 0;
    if (size > 0x20000)
        return 0;
    size = size ? (size + 7) & ~(size_t)7 : 8;
    os_lock();
    if (!regions[0].start)
        sram_init();
    for (int i = 0; i < 2 && !p; i++)
        for (struct block *b = (void *)regions[i].start; (char *)b < regions[i].end; b = next(b)) {
            if (b->used)
                continue;
            while ((char *)next(b) < regions[i].end && !next(b)->used)
                b->size += sizeof(*b) + next(b)->size;
            if (b->size < size)
                continue;
            if (b->size >= size + sizeof(*b) + 16) {
                uint32_t rest = b->size - (uint32_t)size - sizeof(*b);
                b->size = (uint32_t)size;
                *next(b) = (struct block){ rest, 0 };
            }
            b->used = 1;
            p = b + 1;
            break;
        }
    os_unlock();
    return p;
}

size_t os_sram_size(const void *p)
{
    for (int i = 0; i < 2; i++)
        if ((const char *)p > regions[i].start && (const char *)p < regions[i].end)
            return ((const struct block *)p)[-1].size;
    return 0;
}

size_t os_sram_free(void)
{
    size_t n = 0;
    os_lock();
    for (int i = 0; i < 2; i++)
        for (struct block *b = (void *)regions[i].start; (char *)b < regions[i].end; b = next(b))
            if (!b->used)
                n += b->size;
    os_unlock();
    return n;
}

/* The linker sends free() and realloc() of the whole process here. */
void __real_free(void *p);
void *__real_realloc(void *p, size_t size);

void __wrap_free(void *p)
{
    if (!os_sram_size(p)) {
        __real_free(p);
        return;
    }
    os_lock();
    ((struct block *)p)[-1].used = 0;
    os_unlock();
}

void *__wrap_realloc(void *p, size_t size)
{
    size_t old = os_sram_size(p);
    if (!old)
        return __real_realloc(p, size);
    void *q = os_sram_alloc(size);
    if (q) {
        memcpy(q, p, old < size ? old : size);
        __wrap_free(p);
    }
    return q;
}
