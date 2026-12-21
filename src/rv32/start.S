.section .entry,"ax"
.global _start
_start:
    csrci mstatus, 8
    csrr t0, mhartid
    bnez t0, park
    la sp, __trap_top
    la t0, __bss_start
    la t1, __bss_end
1:  bgeu t0, t1, 2f
    sw zero, 0(t0)
    addi t0, t0, 4
    j 1b
2:  csrw mscratch, zero
    la t0, trap
    ori t0, t0, 3           /* CLIC, non-vectored interrupts */
    csrw mtvec, t0
    call rv_boot
    j park

.global rv_secondary
rv_secondary:
    csrci mstatus, 8
    la sp, __trap_top1
    csrw mscratch, zero
    la t0, trap
    ori t0, t0, 3
    csrw mtvec, t0
    call rv_secondary_boot
park:
    wfi
    j park

/* mscratch points into the running thread, independent of its stack.
 * The C handler runs on a separate stack with interrupts masked. */
.macro context op
    .set offset, 0
    .irp reg,a0,a1,a2,a3,a4,a5,a6,a7,t0,t1,t2,t3,t4,t5,t6,s0,s1,s2,s3,s4,s5,s6,s7,s8,s9,s10,s11,gp,tp
        \op \reg, offset(sp)
        .set offset, offset+4
    .endr
    \op ra, 120(sp)
.endm

.balign 64
trap:
    csrrw sp, mscratch, sp
    beqz sp, kfault         /* fault during boot or in the trap handler */
    context sw
    csrr t0, mscratch
    sw t0, 124(sp)
    csrw mscratch, zero
    csrr t0, mepc
    sw t0, 128(sp)
    mv a0, sp
    csrr a1, mcause
    la sp, __trap_top
    csrr t0, mhartid
    beqz t0, 1f
    la sp, __trap_top1
1:  call rv_trap             /* returns the frame to go on with, and falls into exc_return */

.global exc_return
exc_return:
    mv sp, a0
    csrw mscratch, sp
    lw t0, 128(sp)
    csrw mepc, t0
    li t0, 0x1880           /* MPP=M, MPIE=1 */
    csrs mstatus, t0
    context lw
    lw sp, 124(sp)
    mret

/* The kernel itself has faulted: mscratch was 0, so there is no frame to
 * save into, and sp went into mscratch. Say where, then stop this hart.
 * The trap stack is started afresh: nothing returns from here. mscratch
 * goes back to 0, so a fault in the report comes here again, where
 * rv_kernel_fault() sees that it is the second time. */
kfault:
    csrrw a3, mscratch, zero    /* the sp at the fault */
    csrr a0, mcause
    csrr a1, mepc
    csrr a2, mtval
    la sp, __trap_top
    csrr t0, mhartid
    beqz t0, 1f
    la sp, __trap_top1
1:  call rv_kernel_fault
    j park
