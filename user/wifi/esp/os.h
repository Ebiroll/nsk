/* What freertos.c and wl_esp.c need from NSK. They are compiled with
 * Espressif's headers, which do not mix with NSK's, so this has plain
 * types only. os.c implements it. */
#pragma once
#include <stddef.h>
#include <stdint.h>

/* One recursive lock stands for "interrupts off": interrupt handlers are
 * threads here, and take it like everybody else. It also protects the
 * queues, event groups and timers in freertos.c. */
void os_lock(void);
void os_unlock(void);

struct os_sync { int words[2]; };       /* a mutex or condition variable; starts as zeros */
#define OS_FOREVER UINT64_MAX

/* Gives up the lock while it waits. 0 if the time (ns, as os_now()) came first. */
int  os_wait(struct os_sync *cond, uint64_t until);
void os_wake(struct os_sync *cond);     /* everyone who waits */

void os_mutex_init(struct os_sync *mutex);      /* recursive, with priority inheritance */
int  os_mutex_lock(struct os_sync *mutex, uint64_t until);      /* 0 if it could not */
int  os_mutex_unlock(struct os_sync *mutex);                    /* 0 if it is not ours */

uint64_t os_now(void);                  /* ns since boot */
void os_delay(uint64_t ns);
int  os_self(void);
int  os_thread(void (*fn)(void *), void *arg, const char *name, unsigned stack, int prio);     /* its id, or < 0 */
void os_thread_end(void);               /* the caller's end: one thread cannot end another */
void os_one_cpu(void);                  /* the caller, and the threads it makes, stay on CPU 0 */

/* Interrupt source `source` runs fn(arg) in the interrupt thread. */
void os_irq_start(void);
void os_irq_connect(unsigned id, unsigned source);
void os_irq_handler(unsigned id, void (*fn)(void *), void *arg);
void os_irq_enable(unsigned id, int on);

/* On-chip memory, uncached and reachable by the radio's DMA. malloc() gives
 * PSRAM; free() and realloc() take both. */
void *os_sram_alloc(size_t size);
size_t os_sram_size(const void *p);     /* 0: not from there */
size_t os_sram_free(void);

void os_print(const char *text);
