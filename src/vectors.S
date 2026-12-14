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

/*
 * Unwind information for a debugger (gdb over JTAG), in .debug_frame like
 * the C code's. After SAVE_FRAME, x19 holds the frame's address (x19 is
 * callee-saved, and exc_return restores the thread's own x19 from the
 * frame). The rules say where the interrupted code's state is: its stack
 * pointer (sp_el0, frame + 248) is the CFA, its pc (elr, frame + 256) is the
 * return address, and x19-x29 are in the frame at 8 * n. A backtrace from
 * exc_irq or exc_sync then continues into the code that was interrupted,
 * instead of repeating thread_irq. 0x83 is DW_OP_breg19; the offsets are
 * two-byte SLEB128 (all are 128-255 or 256).
 */
    .cfi_sections .debug_frame

.macro FRAME_CFI
    .cfi_signal_frame
    /* DW_CFA_def_cfa_expression: *(x19 + 248) */
    .cfi_escape 0x0f, 0x04, 0x83, (248 & 0x7f) | 0x80, 248 >> 7, 0x06
    /* DW_CFA_expression x30: at x19 + 256 (elr) */
    .cfi_escape 0x10, 30, 0x03, 0x83, (256 & 0x7f) | 0x80, 256 >> 7
    .irp n, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29
    .cfi_escape 0x10, \n, 0x03, 0x83, ((\n * 8) & 0x7f) | 0x80, (\n * 8) >> 7
    .endr
.endm

.macro THREAD_ENTRY handler
    .cfi_startproc
    SAVE_FRAME
    mov     x19, x0                     /* the frame, for the unwind rules */
    FRAME_CFI
    KERNEL_STACK
    bl      \handler
    b       exc_return
    .cfi_endproc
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
    THREAD_ENTRY exc_sync

thread_irq:
    THREAD_ENTRY exc_irq

thread_bad:
    THREAD_ENTRY exc_bad

kernel_fault:
    SAVE_FRAME
    bl      exc_kernel                  /* prints and halts */
1:  wfi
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
