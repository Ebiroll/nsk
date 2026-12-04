/*
 * NSK boot: entered from firmware or QEMU with x0 = device tree address,
 * MMU off, running at the physical load address. The kernel is linked to
 * run in the upper half of the address space (KERNEL_BASE + physical), so
 * everything here before the jump to kmain must be position independent:
 * adr/adrp only, no `ldr x, =symbol`.
 *
 * Works whether we are entered at EL3 (raspi5b,secure=on), EL2 (Pi firmware,
 * QEMU raspi4b/raspi5b) or EL1 (QEMU virt).
 */
#include "board.h"

#define SPSR_EL1H_MASKED   0x3c5        /* EL1h, DAIF all set */
#define HCR_RW             (1 << 31)    /* EL1 is AArch64 */
#define SCR_NS             (1 << 0)
#define SCR_RW             (1 << 10)
#define SCTLR_EL1_RES1     0x30d00800   /* MMU, caches, alignment checks off */

    .section .text.boot, "ax"
    .global _start
_start:
    /* arm64 Linux Image header, so QEMU and the Pi firmware can load the
     * raw image with the Linux boot protocol (DTB in x0, GIC set up for
     * the non-secure world). See linux/Documentation/arch/arm64/booting.rst */
    b       real_start                  /* code0 */
    .word   0                           /* code1 */
    .quad   TEXT_OFFSET                 /* text_offset: load at RAM base + this */
    .quad   __image_size                /* image_size, including BSS and heap */
    .quad   0x2                         /* flags: little endian, 4K pages */
    .quad   0, 0, 0                     /* res2-4 */
    .ascii  "ARM\x64"                   /* magic */
    .word   0                           /* res5 */

real_start:
    mov     x19, x0                     /* keep DTB pointer (physical) */

    /* Only one core runs the kernel for now. Cortex-A72 has the core number
     * in Aff0, Cortex-A76 (Pi 5) in Aff1 with the MT bit set. */
    mrs     x1, mpidr_el1
    and     x1, x1, #0xffff
    cbnz    x1, park

#ifdef SPIN_TABLE
    /* Pi 4: the firmware (and QEMU) keep cores 1-3 polling a spin table.
     * Release them into a WFI loop so they stop burning cycles -- under QEMU
     * their polling steals host CPU from core 0 and wrecks the timing. */
    adr     x2, park_wfi
    mov     x3, #SPIN_TABLE
    str     x2, [x3, #8]                /* core 1 */
    str     x2, [x3, #16]               /* core 2 */
    str     x2, [x3, #24]               /* core 3 */
    dsb     sy
    sev
#endif

    mrs     x1, CurrentEL
    lsr     x1, x1, #2
    cmp     x1, #3
    b.eq    from_el3
    cmp     x1, #2
    b.eq    from_el2
    b       el1_entry

from_el3:
    /* Put every interrupt in Group 1 (non-secure) so that EL1 owns the GIC
     * once we drop out of the secure world. Harmless without security ext. */
    ldr     x2, =GICD_BASE              /* a constant, not a symbol: fine */
    mov     w3, #0xffffffff
    mov     x4, #0
1:  add     x5, x2, #0x80               /* GICD_IGROUPRn */
    str     w3, [x5, x4, lsl #2]
    add     x4, x4, #1
    cmp     x4, #32
    b.lt    1b
    mov     w3, #3
    str     w3, [x2]                    /* GICD_CTLR: Grp0 | Grp1 */
    ldr     x2, =GICC_BASE
    str     w3, [x2]                    /* GICC_CTLR */
    mov     w3, #0xff
    str     w3, [x2, #4]                /* GICC_PMR */

    msr     cptr_el3, xzr               /* no FP/SIMD traps */
    mov     x2, #(SCR_RW | SCR_NS)
    orr     x2, x2, #(1 << 8)           /* HCE */
    msr     scr_el3, x2
    mov     x2, #HCR_RW
    msr     hcr_el2, x2
    mov     x2, #3
    msr     cnthctl_el2, x2
    msr     cntvoff_el2, xzr
    mov     x2, #SPSR_EL1H_MASKED
    msr     spsr_el3, x2
    adr     x2, el1_entry
    msr     elr_el3, x2
    eret

from_el2:
    mov     x2, #HCR_RW
    msr     hcr_el2, x2
    mov     x2, #3                      /* EL1PCTEN | EL1PCEN: EL1 may use CNTP */
    msr     cnthctl_el2, x2
    msr     cntvoff_el2, xzr
    msr     mdcr_el2, xzr               /* no debug register traps: EL1 owns single-step */
    mov     x2, #0x33ff                 /* CPTR_EL2: no FP/SIMD traps */
    msr     cptr_el2, x2
    msr     hstr_el2, xzr
    mov     x2, #SPSR_EL1H_MASKED
    msr     spsr_el2, x2
    adr     x2, el1_entry
    msr     elr_el2, x2
    eret

el1_entry:
    ldr     x2, =SCTLR_EL1_RES1
    msr     sctlr_el1, x2
    mov     x2, #(3 << 20)              /* CPACR_EL1.FPEN */
    msr     cpacr_el1, x2
    isb

    adrp    x1, __stack_top             /* physical address of the boot stack */
    add     x1, x1, :lo12:__stack_top
    mov     sp, x1

    adrp    x1, __bss_start
    add     x1, x1, :lo12:__bss_start
    adrp    x2, __bss_end
    add     x2, x2, :lo12:__bss_end
2:  cmp     x1, x2
    b.hs    3f
    str     xzr, [x1], #8
    b       2b
3:
    /* Build the page tables and turn the MMU on. Still at the physical
     * address, which stays mapped one-to-one until kmain removes it. */
    bl      mmu_init

    /* From here on the kernel runs at its link address. */
    ldr     x1, =__stack_top
    mov     sp, x1
    ldr     x1, =vectors
    msr     vbar_el1, x1
    isb
    mov     x0, x19
    ldr     x1, =kmain
    blr     x1

    /* Secondary cores: nothing is routed to them, so WFI sleeps for good.
     * (WFE would spin under QEMU and steal host time from core 0.) */
park:
park_wfi:
    msr     daifset, #0xf
1:  wfi
    b       1b

    .ltorg
