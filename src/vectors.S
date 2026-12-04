/*
 * Exception vectors.
 *
 * Threads run in EL1t: at EL1, but on their own stack through SP_EL0.
 * The kernel runs in EL1h on SP_EL1. While a thread runs, SP_EL1 points
 * just past that thread's register frame (struct thread.frame), so an
 * exception saves the registers straight into the thread structure and
 * then moves to the kernel stack of the CPU that took the exception.
 *
 * Because the thread's stack is not touched on exception entry, a thread
 * that overflows into its guard page is caught cleanly.
 *
 * The same entry code will serve EL0 processes (the "lower EL" vectors).
 */
#include "smp.h"

#define FRAME_SIZE 272

.macro SAVE_FRAME
    sub     sp, sp, #FRAME_SIZE
    stp     x0,  x1,  [sp, #16 * 0]
    stp     x2,  x3,  [sp, #16 * 1]
    stp     x4,  x5,  [sp, #16 * 2]
    stp     x6,  x7,  [sp, #16 * 3]
    stp     x8,  x9,  [sp, #16 * 4]
    stp     x10, x11, [sp, #16 * 5]
    stp     x12, x13, [sp, #16 * 6]
    stp     x14, x15, [sp, #16 * 7]
    stp     x16, x17, [sp, #16 * 8]
    stp     x18, x19, [sp, #16 * 9]
    stp     x20, x21, [sp, #16 * 10]
    stp     x22, x23, [sp, #16 * 11]
    stp     x24, x25, [sp, #16 * 12]
    stp     x26, x27, [sp, #16 * 13]
    stp     x28, x29, [sp, #16 * 14]
    mrs     x0, sp_el0                  /* the thread's stack pointer */
    stp     x30, x0,  [sp, #16 * 15]
    mrs     x0, elr_el1
    mrs     x1, spsr_el1
    stp     x0,  x1,  [sp, #16 * 16]
    mov     x0, sp                      /* x0 = frame */
.endm

.macro KERNEL_STACK
    ldr     x1, =__stack_top
    mrs     x2, tpidr_el1
    add     x1, x1, x2, lsl #KSTACK_SHIFT
    mov     sp, x1
.endm

.macro VENTRY label
    .balign 0x80
    b       \label
.endm

    .section .text
    .balign 0x800
    .global vectors
vectors:
    /* Current EL with SP_EL0: kernel threads */
    VENTRY  thread_sync
    VENTRY  thread_irq
    VENTRY  thread_bad
    VENTRY  thread_bad
    /* Current EL with SP_ELx: the kernel itself -- always a kernel bug */
    VENTRY  kernel_fault
    VENTRY  kernel_fault
    VENTRY  kernel_fault
    VENTRY  kernel_fault
    /* Lower EL, AArch64: future user processes */
    VENTRY  thread_sync
    VENTRY  thread_irq
    VENTRY  thread_bad
    VENTRY  thread_bad
    /* Lower EL, AArch32 */
    VENTRY  thread_bad
    VENTRY  thread_bad
    VENTRY  thread_bad
    VENTRY  thread_bad

thread_sync:
    SAVE_FRAME
    KERNEL_STACK
    bl      exc_sync
    b       exc_return

thread_irq:
    SAVE_FRAME
    KERNEL_STACK
    bl      exc_irq
    b       exc_return

thread_bad:
    SAVE_FRAME
    KERNEL_STACK
    bl      exc_bad
    b       exc_return

kernel_fault:
    SAVE_FRAME
    bl      exc_kernel                  /* prints and halts */
1:  wfe
    b       1b

/* x0 = frame to resume (inside a struct thread). Leaves SP_EL1 just past
 * the frame, ready for that thread's next exception. */
    .global exc_return
exc_return:
    mov     sp, x0
    ldp     x0,  x1,  [sp, #16 * 16]
    msr     elr_el1, x0
    msr     spsr_el1, x1
    ldp     x30, x0,  [sp, #16 * 15]
    msr     sp_el0, x0
    ldp     x0,  x1,  [sp, #16 * 0]
    ldp     x2,  x3,  [sp, #16 * 1]
    ldp     x4,  x5,  [sp, #16 * 2]
    ldp     x6,  x7,  [sp, #16 * 3]
    ldp     x8,  x9,  [sp, #16 * 4]
    ldp     x10, x11, [sp, #16 * 5]
    ldp     x12, x13, [sp, #16 * 6]
    ldp     x14, x15, [sp, #16 * 7]
    ldp     x16, x17, [sp, #16 * 8]
    ldp     x18, x19, [sp, #16 * 9]
    ldp     x20, x21, [sp, #16 * 10]
    ldp     x22, x23, [sp, #16 * 11]
    ldp     x24, x25, [sp, #16 * 12]
    ldp     x26, x27, [sp, #16 * 13]
    ldp     x28, x29, [sp, #16 * 14]
    add     sp, sp, #FRAME_SIZE
    clrex                               /* no half-done exclusive survives a switch */
    eret
