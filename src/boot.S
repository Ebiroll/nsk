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
#include "smp.h"

#define SPSR_EL1H_MASKED   0x3c5        /* EL1h, DAIF all set */
#define HCR_RW             (1 << 31)    /* EL1 is AArch64 */
#define SCR_NS             (1 << 0)
#define SCR_RW             (1 << 10)
#define SCTLR_EL1_RES1     0x30d00800   /* MMU, caches, alignment checks off */
#ifndef IMAGE_FLAGS
#define IMAGE_FLAGS        0x2          /* little endian, 4K pages, at RAM base + TEXT_OFFSET */
#endif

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
    .quad   IMAGE_FLAGS                 /* flags: little endian, 4K pages */
    .quad   0, 0, 0                     /* res2-4 */
    .ascii  "ARM\x64"                   /* magic */
    .word   0                           /* res5 */

real_start:
    mov     x19, x0                     /* keep DTB pointer (physical) */

    mrs     x1, mpidr_el1
    and     x1, x1, #0xffff
    cbnz    x1, park
    mov     x20, #0
    b       setup_el

    .global secondary_entry
secondary_entry:
#ifdef SPIN_TABLE
    mrs     x20, mpidr_el1
    and     x20, x20, #0xff
#else
    mov     x20, x0                     /* PSCI context ID is the logical CPU */
#endif
    cbz     x20, park
    cmp     x20, #MAX_CPUS
    b.hs    park
setup_el:
    msr     daifset, #0xf
    mrs     x1, CurrentEL
    lsr     x1, x1, #2
    mov     x21, x1
    cmp     x1, #3
    b.eq    from_el3
    cmp     x1, #2
    b.eq    from_el2
    b       el1_entry

from_el3:
#ifdef GICR_BASE
    /* GICv3: the system-register interface for every level below. Interrupt
     * groups are left as they are: gic.c puts them in Group 1, which works
     * when the GIC has a single security state (GICD_CTLR.DS). */
    mrs     x2, S3_6_C12_C12_5          /* ICC_SRE_EL3 */
    orr     x2, x2, #0xf                /* SRE, DFB, DIB, Enable (lower levels) */
    msr     S3_6_C12_C12_5, x2
    isb
    mrs     x2, S3_4_C12_C9_5           /* ICC_SRE_EL2 */
    orr     x2, x2, #0xf
    msr     S3_4_C12_C9_5, x2
    isb
#else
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
#endif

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
#ifdef GICR_BASE
    /* GICv3: let EL1 use the GIC system registers, without traps, and keep
     * the virtual CPU interface out of the way. */
    mrs     x2, S3_4_C12_C9_5           /* ICC_SRE_EL2 */
    orr     x2, x2, #0xf                /* SRE, DFB, DIB, Enable (EL1 access) */
    msr     S3_4_C12_C9_5, x2
    isb
    msr     S3_4_C12_C11_0, xzr         /* ICH_HCR_EL2 */
#endif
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
    add     x1, x1, x20, lsl #KSTACK_SHIFT
    mov     sp, x1
    msr     tpidr_el1, x20
    cbnz    x20, tables_ready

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
tables_ready:
    bl      mmu_enable

    /* From here on the kernel runs at its link address. */
    ldr     x1, =__stack_top
    add     x1, x1, x20, lsl #KSTACK_SHIFT
    mov     sp, x1
    ldr     x1, =vectors
    msr     vbar_el1, x1
    isb
    cbnz    x20, secondary_high
    mov     x0, x19                     /* kmain(dtb, exception level we were entered at) */
    mov     x1, x21
    ldr     x2, =kmain
    blr     x2

secondary_high:
    ldr     x1, =secondary_main
    blr     x1
park:
    msr     daifset, #0xf
1:  wfi
    b       1b

    .ltorg

    .section .bss.stacks, "aw", %nobits
    .balign 64
    .skip 1 << KSTACK_SHIFT
    .global __stack_top
__stack_top:
    .skip (MAX_CPUS - 1) << KSTACK_SHIFT
